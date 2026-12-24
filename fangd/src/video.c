/* From the sensor through the chip's hardware encoders, using the vendor's V4L2 driver.

   The register values, the extended buffer struct and the buffer order follow xiaofang-free by Eris
   Fernandes (MIT, see THIRD_PARTY.md). What else was measured on the camera in December 2026:

   - There is one encoder per device node, /dev/video1 and /dev/video2. Using a node twice
     deadlocks both.
   - The output must be the size of the sensor's picture, a half, or a quarter of it.
   - The memory reserved for the sensor holds two pictures.

   TAKE CARE: the driver does not check what it is given. A null pointer, or carrying on after a
   failed S_FMT, crashes the kernel, and only a reboot clears that. So every call here goes through
   checked_ioctl(), which ends the process on any failure. */
#include "fangd.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

/* ---- the vendor's version of V4L2 ---- */

struct snx_buffer { /* like v4l2_buffer, with 24 bytes more at the end */
  u32 index, type, bytesused, flags, field;
  u32 seconds, microseconds, timecode[4], sequence;
  u32 memory;
  unsigned long address; /* offset for mmap(), or a pointer for V4L2_MEMORY_USERPTR */
  u32 length, input, reserved, extra[6];
};

#define SNX_QUERYBUF 0xc05c5609u
#define SNX_QBUF     0xc05c560fu
#define SNX_DQBUF    0xc05c5611u

#define CONTROL_H264_SETUP_1 0x981900 /* taken from the vendor's tools, meaning unknown */
#define CONTROL_H264_SETUP_2 0x981901
#define CONTROL_SETUP_3      0x981902
#define CONTROL_KEY_FRAME_QP 0x990a5e
#define CONTROL_FRAME_QP     0x990a5f
#define CONTROL_KEY_INTERVAL 0x990a66
#define CONTROL_JPEG_QUALITY 0x9d0903 /* without it the JPEG encoder never delivers */

#define FLAG_MAKE_KEY_FRAME 0x8 /* on an empty output buffer */

/* An encoder is fed at its V4L2 "output" and gives the result at its "capture" side. */
#define TYPE_CAPTURE V4L2_BUF_TYPE_VIDEO_CAPTURE
#define TYPE_FEED    V4L2_BUF_TYPE_VIDEO_OUTPUT

#define FORMAT_RAW     v4l2_fourcc('S', '4', '2', '0')
#define SENSOR_WIDTH   1920
#define SENSOR_HEIGHT  1080
#define SENSOR_BUFFERS 2
#define SECOND         90000 /* in units of now_90k() */

static void checked_ioctl(int fd, unsigned long request, void *arg, const char *what) {
  int result;
  do
    result = ioctl(fd, request, arg);
  while (result < 0 && errno == EINTR);
  if (result < 0)
    fatal("video: %s: %s", what, strerror(errno));
}

static struct snx_buffer make_buffer(int type, int memory, int index) {
  struct snx_buffer b;
  memset(&b, 0, sizeof b);
  b.type = type;
  b.memory = memory;
  b.index = index;
  return b;
}

static void set_control(int fd, u32 id, int value) {
  struct v4l2_control control = { id, value };
  checked_ioctl(fd, VIDIOC_S_CTRL, &control, "S_CTRL");
}

static void set_30_fps(int fd, int type) {
  struct v4l2_streamparm p;
  memset(&p, 0, sizeof p);
  p.type = type;
  p.parm.capture.timeperframe.numerator = 1;
  p.parm.capture.timeperframe.denominator = 30;
  checked_ioctl(fd, VIDIOC_S_PARM, &p, "S_PARM");
}

static struct v4l2_format make_format(int type, int width, int height, u32 pixel_format) {
  struct v4l2_format f;
  memset(&f, 0, sizeof f);
  f.type = type;
  f.fmt.pix.width = width;
  f.fmt.pix.height = height;
  f.fmt.pix.pixelformat = pixel_format;
  return f;
}

static void request_buffers(int fd, int type, int memory, u32 count) {
  struct v4l2_requestbuffers r;
  memset(&r, 0, sizeof r);
  r.count = count;
  r.type = type;
  r.memory = memory;
  checked_ioctl(fd, VIDIOC_REQBUFS, &r, "REQBUFS");
  if (r.count != count) /* when memory is short, the call succeeds and says 0 */
    fatal("video: got %u of %u buffers", r.count, count);
}

struct mapping {
  void *data;
  u32 size;
};

static struct mapping map_buffer(int fd, int index) {
  struct snx_buffer b = make_buffer(TYPE_CAPTURE, V4L2_MEMORY_MMAP, index);
  checked_ioctl(fd, SNX_QUERYBUF, &b, "QUERYBUF");
  void *data = mmap(0, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.address);
  if (data == MAP_FAILED || !data || !b.length)
    fatal("video: mmap: %s", strerror(errno));
  return (struct mapping){ data, b.length };
}

static void stream_on(int fd, int type) {
  checked_ioctl(fd, VIDIOC_STREAMON, &type, "STREAMON");
}

static void stream_off(int fd, int type) {
  checked_ioctl(fd, VIDIOC_STREAMOFF, &type, "STREAMOFF");
}

/* ---- sensor ---- */

volatile int sensor_fps_x10;
volatile u32 video_heartbeat;

static int sensor_fd = -1;
static struct mapping sensor_pictures[SENSOR_BUFFERS];

static void sensor_give_back(int index) {
  struct snx_buffer b = make_buffer(TYPE_CAPTURE, V4L2_MEMORY_MMAP, index);
  checked_ioctl(sensor_fd, SNX_QBUF, &b, "QBUF sensor");
}

static int sensor_wait(void) { /* returns the index of the new picture */
  struct snx_buffer b = make_buffer(TYPE_CAPTURE, V4L2_MEMORY_MMAP, 0);
  checked_ioctl(sensor_fd, SNX_DQBUF, &b, "DQBUF sensor"); /* net.c notices if this never returns */
  if (b.index >= SENSOR_BUFFERS)
    fatal("video: bad sensor buffer %u", b.index);
  return b.index;
}

static void sensor_open(void) {
  sensor_fd = open("/dev/video0", O_RDWR | O_CLOEXEC);
  if (sensor_fd < 0)
    fatal("video: /dev/video0: %s", strerror(errno));
  struct v4l2_crop crop;
  memset(&crop, 0, sizeof crop);
  crop.type = TYPE_CAPTURE;
  crop.c.width = SENSOR_WIDTH;
  crop.c.height = SENSOR_HEIGHT;
  checked_ioctl(sensor_fd, VIDIOC_S_CROP, &crop, "S_CROP");
  set_30_fps(sensor_fd, TYPE_CAPTURE);
  struct v4l2_format format = make_format(TYPE_CAPTURE, SENSOR_WIDTH, SENSOR_HEIGHT, FORMAT_RAW);
  format.fmt.pix.field = V4L2_FIELD_INTERLACED;
  checked_ioctl(sensor_fd, VIDIOC_S_FMT, &format, "S_FMT");
  request_buffers(sensor_fd, TYPE_CAPTURE, V4L2_MEMORY_MMAP, SENSOR_BUFFERS);
  for (int i = 0; i < SENSOR_BUFFERS; i++)
    sensor_pictures[i] = map_buffer(sensor_fd, i);
}

static void sensor_start(void) {
  for (int i = 0; i < SENSOR_BUFFERS; i++)
    sensor_give_back(i);
  stream_on(sensor_fd, TYPE_CAPTURE);
}

static void beat(void) {
  video_heartbeat = (u32)now_ms() | 1; /* 0 would mean "not started" */
}

static void measure_sensor_fps(u32 now) {
  static u32 since, pictures;
  if (!since)
    since = now;
  pictures++;
  u32 elapsed = now - since;
  if (elapsed < 2 * SECOND)
    return;
  sensor_fps_x10 = (int)(pictures * 10LL * SECOND / elapsed);
  pictures = 0;
  since = now;
}

/* ---- encoders ---- */

struct encoder {
  int fd;
  int stream; /* STREAM_MAIN or STREAM_SUB */
  int width, height;
  int is_jpeg, jpeg_quality;
  struct mapping output; /* the finished frame */

  int started; /* has made a frame since it was opened */
  u32 last_timestamp, last_key_timestamp;
  u32 frame_credit; /* see is_due() */

  /* rate control, see adjust_quality() */
  int qp; /* quantizer: 22 is fine and big, 48 coarse and small */
  int overspent_bits, average_bits, wait_before_finer;
};

struct h264_params video_params[NUM_VIDEO_STREAMS];
volatile int video_params_ready[NUM_VIDEO_STREAMS], video_qp[NUM_VIDEO_STREAMS];

static struct encoder encoders[NUM_VIDEO_STREAMS] = { { .fd = -1 }, { .fd = -1 } };

static int target_fps(int stream) {
  return stream == STREAM_MAIN ? cfg.main_fps : cfg.sub_fps;
}

static int target_kbps(int stream) {
  return stream == STREAM_MAIN ? cfg.main_kbps : cfg.sub_kbps;
}

static void encoder_open(struct encoder *e, int stream, int divide_size_by, int is_jpeg,
                         int jpeg_quality) {
  const char *device = stream == STREAM_MAIN ? "/dev/video1" : "/dev/video2";
  int fd = open(device, O_RDWR | O_CLOEXEC);
  if (fd < 0)
    fatal("video: %s: %s", device, strerror(errno));
  e->fd = fd;
  e->stream = stream;
  e->width = SENSOR_WIDTH / divide_size_by;
  e->height = SENSOR_HEIGHT / divide_size_by;
  e->is_jpeg = is_jpeg;
  e->started = 0;

  if (!is_jpeg) {
    set_control(fd, CONTROL_H264_SETUP_1, 1);
    set_control(fd, CONTROL_H264_SETUP_2, 1);
  }
  set_control(fd, CONTROL_SETUP_3, 0x80);
  set_30_fps(fd, TYPE_FEED);
  set_30_fps(fd, TYPE_CAPTURE);

  struct v4l2_format in = make_format(TYPE_FEED, SENSOR_WIDTH, SENSOR_HEIGHT, FORMAT_RAW);
  checked_ioctl(fd, VIDIOC_S_FMT, &in, "S_FMT in");
  struct v4l2_format out = make_format(TYPE_CAPTURE, e->width, e->height,
                                       is_jpeg ? V4L2_PIX_FMT_MJPEG : V4L2_PIX_FMT_H264);
  out.fmt.pix.bytesperline = e->width * 3 / 2;
  out.fmt.pix.sizeimage = e->width * e->height * 3 / 2;
  out.fmt.pix.colorspace = V4L2_COLORSPACE_REC709;
  checked_ioctl(fd, VIDIOC_S_FMT, &out, "S_FMT out");

  request_buffers(fd, TYPE_FEED, V4L2_MEMORY_USERPTR, SENSOR_BUFFERS);
  request_buffers(fd, TYPE_CAPTURE, V4L2_MEMORY_MMAP, 1);
  e->output = map_buffer(fd, 0);

  if (is_jpeg) {
    set_control(fd, CONTROL_JPEG_QUALITY, jpeg_quality);
    e->jpeg_quality = jpeg_quality;
  } else {
    if (!e->qp)
      e->qp = 34;
    /* Only a fallback. Key frames are timed by start_encoding(), because in the dark
       the sensor slows down. */
    set_control(fd, CONTROL_KEY_INTERVAL, 300);
    set_control(fd, CONTROL_KEY_FRAME_QP, e->qp);
    set_control(fd, CONTROL_FRAME_QP, e->qp);
  }
  stream_on(fd, TYPE_FEED);
  stream_on(fd, TYPE_CAPTURE);
}

static void encoder_close(struct encoder *e) {
  stream_off(e->fd, TYPE_FEED);
  stream_off(e->fd, TYPE_CAPTURE);
  munmap(e->output.data, e->output.size);
  close(e->fd);
  e->fd = -1;
}

static void open_main_encoder(void) {
  encoder_open(&encoders[STREAM_MAIN], STREAM_MAIN, 1 << cfg.main_size, 0, 0);
}

static void open_sub_encoder(void) {
  encoder_open(&encoders[STREAM_SUB], STREAM_SUB, 2 << cfg.sub_size, cfg.sub_codec == SUB_MJPEG,
               cfg.sub_jpeg_quality);
}

/* The empty output buffer goes in first, and only when a frame is wanted: its flag then
   counts for this frame. */
static void encoder_feed(struct encoder *e, int picture, int make_key_frame) {
  struct snx_buffer out = make_buffer(TYPE_CAPTURE, V4L2_MEMORY_MMAP, 0);
  if (make_key_frame)
    out.flags = FLAG_MAKE_KEY_FRAME;
  checked_ioctl(e->fd, SNX_QBUF, &out, "QBUF out");
  struct snx_buffer in = make_buffer(TYPE_FEED, V4L2_MEMORY_USERPTR, picture);
  in.address = (unsigned long)sensor_pictures[picture].data;
  in.length = sensor_pictures[picture].size;
  checked_ioctl(e->fd, SNX_QBUF, &in, "QBUF in");
}

static int
encoder_wait(struct encoder *e) { /* returns the size of the frame in e->output, 0 if none */
  struct snx_buffer out = make_buffer(TYPE_CAPTURE, V4L2_MEMORY_MMAP, 0);
  struct snx_buffer in = make_buffer(TYPE_FEED, V4L2_MEMORY_USERPTR, 0);
  checked_ioctl(e->fd, SNX_DQBUF, &out, "DQBUF out");
  checked_ioctl(e->fd, SNX_DQBUF, &in, "DQBUF in");
  return out.bytesused <= e->output.size ? (int)out.bytesused : 0;
}

/* ---- rate control ---- */

static int clamp(int value, int min, int max) {
  return value < min ? min : value > max ? max : value;
}

/* Steers the size of the frames towards the wanted bit rate, one frame at a time. overspent_bits is
   the running total above (or below) target. A frame's budget shrinks while it is positive. Getting
   coarser happens at once, getting finer in small steps, or the picture would pulsate. */
static void adjust_quality(struct encoder *e, int frame_bytes, int is_key, u32 elapsed) {
  int bits = frame_bytes * 8, bits_per_second = target_kbps(e->stream) * 1000;
  if (elapsed > SECOND / 2)
    elapsed = SECOND / 2;
  int budget = (int)((long long)bits_per_second * elapsed / SECOND);
  if (budget < 1)
    budget = 1;
  e->overspent_bits =
      clamp(e->overspent_bits + bits - budget, -bits_per_second / 2, bits_per_second);
  if (is_key)
    return; /* always big; only the frames between them are steered */

  e->average_bits = e->average_bits ? (e->average_bits * 3 + bits) / 4 : bits;
  int wanted = budget * 85 / 100; /* leaves room for key frames */
  wanted -= (int)((long long)wanted * e->overspent_bits / bits_per_second * 3 / 4);
  if (wanted < budget / 8)
    wanted = budget / 8;

  int qp = e->qp;
  if (e->average_bits > wanted * 4) {
    qp += 4;
  } else if (e->average_bits > wanted * 2) {
    qp += 2;
  } else if (e->average_bits > wanted * 115 / 100) {
    qp += 1;
  } else if (e->average_bits < wanted * 80 / 100 && --e->wait_before_finer <= 0) {
    qp -= 1;
    e->wait_before_finer = 3;
  }
  qp = clamp(qp, 22, 48);
  if (qp != e->qp) {
    e->qp = qp;
    set_control(e->fd, CONTROL_FRAME_QP, qp);
    set_control(e->fd, CONTROL_KEY_FRAME_QP, qp > 26 ? qp - 2 : qp);
  }
  video_qp[e->stream] = qp;
}

/* ---- one picture through the encoders ---- */

struct job { /* what an encoder does with the current picture */
  int running;
  u32 elapsed; /* since its previous frame */
  int size;    /* of the finished frame, 0 if it failed */
};

/* Lets through as many pictures as the wanted frame rate asks for. What a frame comes too late is
   credited to the next one, so any rate comes out right on average. */
static int is_due(struct encoder *e, u32 now) {
  int fps = target_fps(e->stream);
  if (fps >= 30)
    return 1;
  u32 interval = SECOND / fps, tolerance = SECOND / 60; /* half a picture */
  u32 waited = (e->started ? now - e->last_timestamp : SECOND) + e->frame_credit;
  if (waited + tolerance < interval)
    return 0;
  u32 late = waited > interval ? waited - interval : 0;
  e->frame_credit = late < interval ? late : 0;
  return 1;
}

static int is_wanted(const struct encoder *e) {
  if (hub_viewers[e->stream])
    return 1;
  return e->is_jpeg ? hub_need_snapshot : !video_params_ready[e->stream];
}

static int is_urgent(const struct encoder *e) {
  return e->is_jpeg ? hub_need_snapshot : hub_need_key[e->stream];
}

static int needs_key_frame(const struct encoder *e, u32 now) {
  if (e->is_jpeg)
    return 0;
  u32 interval = cfg.main_key_interval * SECOND - SECOND / 60;
  return hub_need_key[e->stream] || !e->started || now - e->last_key_timestamp >= interval;
}

static struct job start_encoding(struct encoder *e, int picture, u32 now) {
  struct job job = { 0 };
  if (!is_wanted(e) || !(is_urgent(e) || is_due(e, now)))
    return job;
  job.running = 1;
  job.elapsed = e->started ? now - e->last_timestamp : SECOND / 30;
  e->last_timestamp = now;
  if (e->is_jpeg && e->jpeg_quality != cfg.sub_jpeg_quality) {
    e->jpeg_quality = cfg.sub_jpeg_quality;
    set_control(e->fd, CONTROL_JPEG_QUALITY, e->jpeg_quality);
  }
  int make_key_frame = needs_key_frame(e, now);
  if (make_key_frame)
    hub_need_key[e->stream] = 0;
  e->started = 1;
  encoder_feed(e, picture, make_key_frame);
  return job;
}

static int prepare_h264(struct encoder *e, struct frame *f, u32 elapsed) {
  struct h264_params *params = &video_params[e->stream];
  int changed = 0;
  if (!h264_split(f, params, &changed))
    return 0;
  params->width = e->width;
  params->height = e->height;
  if (params->sps_len && params->pps_len) {
    __sync_synchronize(); /* the network thread must see the parameters before the flag */
    video_params_ready[e->stream] = 1;
  }
  if (f->is_key)
    e->last_key_timestamp = f->timestamp;
  adjust_quality(e, f->len, f->is_key, elapsed);
  return 1;
}

/* Copies the finished frame out of the driver's buffer and passes it on as part of `stream`. */
static void publish(struct encoder *e, int stream, int size, u32 timestamp, u32 elapsed) {
  if (size <= 0)
    return;
  struct frame *f = frame_new(size);
  if (!f) {
    hub_need_key[e->stream] = 1;
    return;
  }
  memcpy(f->data, e->output.data, size);
  f->len = size;
  f->timestamp = timestamp;
  f->stream = stream;
  if (e->is_jpeg) {
    f->is_key = 1;
  } else if (!prepare_h264(e, f, elapsed)) {
    free(f);
    return;
  }
  hub_push(f);
}

static void publish_snapshot(struct encoder *e, int size, u32 timestamp) {
  if (!size)
    return; /* the request stays, so the next picture tries again */
  hub_need_snapshot = 0;
  publish(e, STREAM_SNAPSHOT, size, timestamp, 0);
}

static void process_picture(int picture, u32 now) {
  struct encoder *main_encoder = &encoders[STREAM_MAIN], *sub_encoder = &encoders[STREAM_SUB];

  /* both work at the same time */
  struct job main_job = start_encoding(main_encoder, picture, now);
  struct job sub_job = start_encoding(sub_encoder, picture, now);
  if (main_job.running)
    main_job.size = encoder_wait(main_encoder);
  if (sub_job.running)
    sub_job.size = encoder_wait(sub_encoder);

  /* A snapshot borrows the substream's encoder for one picture, since the chip has no third one. */
  int borrow = hub_need_snapshot && !sub_encoder->is_jpeg, snapshot_size = 0;
  if (borrow) {
    if (sub_job.running)
      publish(sub_encoder, STREAM_SUB, sub_job.size, now, sub_job.elapsed);
    encoder_close(sub_encoder);
    encoder_open(sub_encoder, STREAM_SUB, 2, 1, 80);
    encoder_feed(sub_encoder, picture, 0);
    snapshot_size = encoder_wait(sub_encoder);
  }

  sensor_give_back(picture); /* as early as possible: the sensor only has two buffers */

  if (main_job.running)
    publish(main_encoder, STREAM_MAIN, main_job.size, now, main_job.elapsed);
  if (borrow) {
    publish_snapshot(sub_encoder, snapshot_size, now);
    encoder_close(sub_encoder);
    open_sub_encoder();
  } else if (sub_job.running) {
    publish(sub_encoder, STREAM_SUB, sub_job.size, now, sub_job.elapsed);
    if (sub_encoder->is_jpeg && hub_need_snapshot)
      publish_snapshot(sub_encoder, sub_job.size, now);
  }
}

static void *video_thread(void *unused) {
  (void)unused;
  sensor_open();
  open_main_encoder();
  open_sub_encoder();
  sensor_start();
  beat();
  for (;;) {
    int picture = sensor_wait();
    u32 now = now_90k();
    beat();
    measure_sensor_fps(now);
    process_picture(picture, now);
  }
  return 0;
}

void video_start(void) {
  pthread_t thread;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 64 * 1024);
  if (pthread_create(&thread, &attr, video_thread, 0))
    fatal("video: could not start the thread");
}
