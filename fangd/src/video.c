/* Sensor -> hardware encoder pipeline over the vendor's V4L2 driver.
   Register values, the extended v4l2_buffer and the buffer order follow xiaofang-free by Eris Fernandes (MIT,
   see THIRD_PARTY.md). Measured here (2026-12): one encoder context per /dev/videoN, a second one on the same
   node deadlocks both; output size must be 1, 1/2 or 1/4 of the sensor; a CAPTURE buffer queued with flag 0x8
   comes back as a key frame; the ISP reserve fits two sensor buffers.
   The driver does not check what it is given: a null pointer or a skipped S_FMT error is a kernel oops that only
   a reboot clears. So every step here is checked, and any failure ends the process instead of carrying on. */
#include "fangd.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

struct sbuf { /* the vendor's v4l2_buffer is 24 bytes longer than the standard one */
  u32 index, type, bytesused, flags, field, sec, usec, timecode[4], sequence, memory;
  unsigned long m;
  u32 length, input, reserved, extra[6];
};
#define SNX_QUERYBUF 0xc05c5609u
#define SNX_QBUF 0xc05c560fu
#define SNX_DQBUF 0xc05c5611u
#define CID_I_QP 0x990a5e
#define CID_P_QP 0x990a5f
#define CID_GOP 0x990a66
#define CID_JPEG_Q 0x9d0903
#define CAP V4L2_BUF_TYPE_VIDEO_CAPTURE
#define OUT V4L2_BUF_TYPE_VIDEO_OUTPUT
#define RAW v4l2_fourcc('S', '4', '2', '0')
#define SENSOR_W 1920
#define SENSOR_H 1080
#define NBUF 2

struct params vparams[2];
volatile int vparams_ready[2], sensor_fps10, video_qp[2];
volatile u32 video_beat;

struct enc {
  int fd, stream, w, h, jpeg, quality;
  void *mem; u32 memlen;
  int qp, vb, avg, down_wait;   /* rate control */
  u32 last_ts, last_key, credit;
  int kbps, started;
};
static struct enc enc[2] = { { .fd = -1 }, { .fd = -1 } };
static int sensor = -1;
static void *smem[NBUF];
static u32 slen[NBUF];

static void xioctl(int fd, unsigned long req, void *arg, const char *what) {
  int r;
  do r = ioctl(fd, req, arg); while (r < 0 && errno == EINTR);
  if (r < 0) fatal("video: %s: %s", what, strerror(errno));
}
static struct sbuf mkbuf(int type, int mem, int idx) {
  struct sbuf b; memset(&b, 0, sizeof b);
  b.type = type; b.memory = mem; b.index = idx;
  return b;
}
static void ctrl(int fd, u32 id, int v) {
  struct v4l2_control c = { id, v };
  xioctl(fd, VIDIOC_S_CTRL, &c, "S_CTRL");
}
static void set_fps(int fd, int type) {
  struct v4l2_streamparm p; memset(&p, 0, sizeof p);
  p.type = type;
  p.parm.capture.timeperframe.numerator = 1;
  p.parm.capture.timeperframe.denominator = 30;
  xioctl(fd, VIDIOC_S_PARM, &p, "S_PARM");
}
static void set_fmt(int fd, int type, int w, int h, u32 pf, int field, int line, int size, int cs) {
  struct v4l2_format f; memset(&f, 0, sizeof f);
  f.type = type;
  f.fmt.pix.width = w; f.fmt.pix.height = h; f.fmt.pix.pixelformat = pf; f.fmt.pix.field = field;
  f.fmt.pix.bytesperline = line; f.fmt.pix.sizeimage = size; f.fmt.pix.colorspace = cs;
  xioctl(fd, VIDIOC_S_FMT, &f, "S_FMT");
}
static void reqbufs(int fd, int type, int mem, u32 n) {
  struct v4l2_requestbuffers r; memset(&r, 0, sizeof r);
  r.count = n; r.type = type; r.memory = mem;
  xioctl(fd, VIDIOC_REQBUFS, &r, "REQBUFS");
  if (r.count != n) fatal("video: got %u of %u buffers", r.count, n); /* it says "0" and succeeds when memory is short */
}
static void *map(int fd, struct sbuf *b) {
  xioctl(fd, SNX_QUERYBUF, b, "QUERYBUF");
  void *p = mmap(0, b->length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b->m);
  if (p == MAP_FAILED || !p || !b->length) fatal("video: mmap: %s", strerror(errno));
  return p;
}
static void stream_on(int fd, int type, int on) {
  xioctl(fd, on ? VIDIOC_STREAMON : VIDIOC_STREAMOFF, &type, on ? "STREAMON" : "STREAMOFF");
}

static void sensor_open(void) {
  sensor = open("/dev/video0", O_RDWR | O_CLOEXEC);
  if (sensor < 0) fatal("video: /dev/video0: %s", strerror(errno));
  struct v4l2_crop cr; memset(&cr, 0, sizeof cr);
  cr.type = CAP; cr.c.width = SENSOR_W; cr.c.height = SENSOR_H;
  xioctl(sensor, VIDIOC_S_CROP, &cr, "S_CROP");
  set_fps(sensor, CAP);
  set_fmt(sensor, CAP, SENSOR_W, SENSOR_H, RAW, V4L2_FIELD_INTERLACED, 0, 0, 0);
  reqbufs(sensor, CAP, V4L2_MEMORY_MMAP, NBUF);
  for (int i = 0; i < NBUF; i++) {
    struct sbuf b = mkbuf(CAP, V4L2_MEMORY_MMAP, i);
    smem[i] = map(sensor, &b); slen[i] = b.length;
  }
}

static void enc_open(struct enc *e, int idx, int w, int h, int jpeg, int quality) {
  const char *dev = idx ? "/dev/video2" : "/dev/video1";
  e->fd = open(dev, O_RDWR | O_CLOEXEC);
  if (e->fd < 0) fatal("video: %s: %s", dev, strerror(errno));
  e->stream = idx; e->w = w; e->h = h; e->jpeg = jpeg; e->started = 0;
  if (!jpeg) { ctrl(e->fd, 0x981900, 1); ctrl(e->fd, 0x981901, 1); }
  ctrl(e->fd, 0x981902, 0x80);
  set_fps(e->fd, OUT); set_fps(e->fd, CAP);
  set_fmt(e->fd, OUT, SENSOR_W, SENSOR_H, RAW, 0, 0, 0, 0);
  set_fmt(e->fd, CAP, w, h, jpeg ? V4L2_PIX_FMT_MJPEG : V4L2_PIX_FMT_H264, 0, w * 3 / 2, w * h * 3 / 2, 3);
  reqbufs(e->fd, OUT, V4L2_MEMORY_USERPTR, NBUF);
  reqbufs(e->fd, CAP, V4L2_MEMORY_MMAP, 1);
  struct sbuf b = mkbuf(CAP, V4L2_MEMORY_MMAP, 0);
  e->mem = map(e->fd, &b); e->memlen = b.length;
  if (jpeg) { ctrl(e->fd, CID_JPEG_Q, quality); e->quality = quality; }
  else {
    if (!e->qp) e->qp = 34;
    ctrl(e->fd, CID_GOP, 300); /* a fallback; key frames are timed below, since the sensor slows down in the dark */
    ctrl(e->fd, CID_I_QP, e->qp); ctrl(e->fd, CID_P_QP, e->qp);
  }
  stream_on(e->fd, OUT, 1); stream_on(e->fd, CAP, 1);
}
static void enc_close(struct enc *e) {
  stream_on(e->fd, OUT, 0); stream_on(e->fd, CAP, 0);
  munmap(e->mem, e->memlen);
  close(e->fd);
  e->fd = -1;
}

/* Output first, then input, only when a frame is due: the flags decide this very frame, not the next one. */
static void enc_submit(struct enc *e, int idx, int key) {
  struct sbuf c = mkbuf(CAP, V4L2_MEMORY_MMAP, 0);
  if (key && !e->jpeg) c.flags = 0x8;
  xioctl(e->fd, SNX_QBUF, &c, "QBUF out");
  struct sbuf o = mkbuf(OUT, V4L2_MEMORY_USERPTR, idx);
  o.m = (unsigned long)smem[idx]; o.length = slen[idx];
  xioctl(e->fd, SNX_QBUF, &o, "QBUF in");
}
static int enc_wait(struct enc *e) {
  struct sbuf c = mkbuf(CAP, V4L2_MEMORY_MMAP, 0), o = mkbuf(OUT, V4L2_MEMORY_USERPTR, 0);
  xioctl(e->fd, SNX_DQBUF, &c, "DQBUF out");
  xioctl(e->fd, SNX_DQBUF, &o, "DQBUF in");
  return c.bytesused <= e->memlen ? (int)c.bytesused : 0;
}

/* Rate control. vb is a leaky bucket: bits sent beyond the target, clamped to one second either way. P-frame size
   is steered to the per-frame budget, corrected by the bucket; key frames follow a little finer. */
static void rate(struct enc *e, int bytes, int key, u32 dt, int kbps) {
  int bps = kbps * 1000, bits = bytes * 8;
  if (dt > 45000) dt = 45000;
  int budget = (int)((long long)bps * dt / 90000);
  if (budget < 1) budget = 1;
  e->vb += bits - budget;
  if (e->vb > bps) e->vb = bps;
  if (e->vb < -bps / 2) e->vb = -bps / 2;
  if (key) return;
  e->avg = e->avg ? (e->avg * 3 + bits) / 4 : bits;
  int want = budget * 85 / 100;                              /* leave room for key frames */
  want -= (int)((long long)want * e->vb / bps * 3 / 4);
  if (want < budget / 8) want = budget / 8;
  int qp = e->qp;
  if (e->avg > want * 4) qp += 4;
  else if (e->avg > want * 2) qp += 2;
  else if (e->avg > want * 115 / 100) qp += 1;
  else if (e->avg < want * 80 / 100 && --e->down_wait <= 0) { qp -= 1; e->down_wait = 3; }
  if (qp < 22) qp = 22;
  if (qp > 48) qp = 48;
  if (qp != e->qp) {
    e->qp = qp;
    ctrl(e->fd, CID_P_QP, qp);
    ctrl(e->fd, CID_I_QP, qp > 26 ? qp - 2 : qp);
  }
  video_qp[e->stream] = qp;
}

static void emit(struct enc *e, int stream, int n, u32 ts, u32 dt, int kbps) {
  if (n <= 0) return;
  struct frame *f = frame_new(n);
  if (!f) { hub_key[stream & 1] = 1; return; }
  memcpy(f->data, e->mem, n);
  f->len = n; f->ts = ts; f->stream = stream;
  if (e->jpeg) f->key = 1;
  else {
    int changed = 0, i = e->stream;
    if (!h264_split(f, &vparams[i], &changed)) { free(f); return; }
    vparams[i].w = e->w; vparams[i].h = e->h;
    if (vparams[i].nsps && vparams[i].npps) { __sync_synchronize(); vparams_ready[i] = 1; }
    if (f->key) e->last_key = ts;
    rate(e, n, f->key, dt, kbps);
  }
  hub_push(f);
}

/* Is this stream due for a frame at its configured rate? Credit in 1/90000 s, so any ratio comes out even. */
static int due(struct enc *e, u32 ts, int fps) {
  u32 dt = e->started ? ts - e->last_ts : 90000, step = 90000 / fps;
  if (fps >= 30) return 1;
  if (dt + e->credit + 1500 < step) return 0; /* half a sensor frame of tolerance */
  u32 over = dt + e->credit > step ? dt + e->credit - step : 0;
  e->credit = over < step ? over : 0;
  return 1;
}

static void sub_open(void) {
  int div = cfg.sub_size == 0 ? 2 : 4;
  enc_open(&enc[1], 1, SENSOR_W / div, SENSOR_H / div, cfg.sub_codec == SUB_MJPEG, cfg.sub_quality);
}

static void *video_main(void *arg) {
  (void)arg;
  sensor_open();
  int div = 1 << cfg.main_size;
  enc_open(&enc[0], 0, SENSOR_W / div, SENSOR_H / div, 0, 0);
  sub_open();
  for (int i = 0; i < NBUF; i++) { struct sbuf b = mkbuf(CAP, V4L2_MEMORY_MMAP, i); xioctl(sensor, SNX_QBUF, &b, "QBUF sensor"); }
  stream_on(sensor, CAP, 1);
  video_beat = (u32)now_ms() | 1; /* never 0 */
  u32 fps_t = now_90k(); int fps_n = 0;
  for (;;) {
    struct sbuf s = mkbuf(CAP, V4L2_MEMORY_MMAP, 0);
    xioctl(sensor, SNX_DQBUF, &s, "DQBUF sensor"); /* net.c watches video_beat in case this never returns */
    if (s.index >= NBUF) fatal("video: bad sensor buffer %u", s.index);
    u32 ts = now_90k();
    video_beat = (u32)now_ms() | 1; /* never 0 */
    if (++fps_n, ts - fps_t >= 180000) { sensor_fps10 = (int)(fps_n * 900000LL / (ts - fps_t)); fps_n = 0; fps_t = ts; }

    int run[2], n[2] = { 0 }; u32 dt[2] = { 0 };
    for (int i = 0; i < 2; i++) {
      struct enc *e = &enc[i];
      int jpeg = e->jpeg, viewers = hub_want[i] || (jpeg && hub_snap) || (!jpeg && !vparams_ready[i]);
      int asap = jpeg ? hub_snap : hub_key[i];
      run[i] = viewers && (asap || due(e, ts, i ? cfg.sub_fps : cfg.main_fps));
      if (!run[i]) continue;
      dt[i] = e->started ? ts - e->last_ts : 3000;
      e->last_ts = ts;
      if (jpeg && e->quality != cfg.sub_quality) ctrl(e->fd, CID_JPEG_Q, e->quality = cfg.sub_quality);
      int key = !jpeg && (hub_key[i] || !e->started || ts - e->last_key >= (u32)cfg.main_gop * 90000 - 1500);
      if (key) hub_key[i] = 0;
      e->started = 1;
      enc_submit(e, s.index, key);
    }
    for (int i = 0; i < 2; i++) if (run[i]) n[i] = enc_wait(&enc[i]);

    /* A snapshot borrows the substream's encoder for one frame, since a third context is not possible. */
    int sn = 0, borrowed = hub_snap && !enc[1].jpeg;
    if (borrowed) {
      if (run[1]) emit(&enc[1], ST_SUB, n[1], ts, dt[1], cfg.sub_kbps);
      run[1] = 0;
      enc_close(&enc[1]);
      enc_open(&enc[1], 1, SENSOR_W / 2, SENSOR_H / 2, 1, 80);
      enc_submit(&enc[1], s.index, 0);
      sn = enc_wait(&enc[1]);
    }
    struct sbuf r = mkbuf(CAP, V4L2_MEMORY_MMAP, s.index);
    xioctl(sensor, SNX_QBUF, &r, "QBUF sensor");

    if (run[0]) emit(&enc[0], ST_MAIN, n[0], ts, dt[0], cfg.main_kbps);
    if (run[1]) {
      emit(&enc[1], ST_SUB, n[1], ts, dt[1], cfg.sub_kbps);
      if (enc[1].jpeg && hub_snap) { hub_snap = 0; emit(&enc[1], ST_JPEG, n[1], ts, 0, 0); }
    }
    if (borrowed) {
      if (sn) { hub_snap = 0; emit(&enc[1], ST_JPEG, sn, ts, 0, 0); } /* no picture: the next frame tries again */
      enc_close(&enc[1]);
      sub_open();
    }
  }
  return 0;
}

void video_start(void) {
  pthread_t t; pthread_attr_t a;
  pthread_attr_init(&a);
  pthread_attr_setstacksize(&a, 64 * 1024);
  if (pthread_create(&t, &a, video_main, 0)) fatal("video thread");
}
