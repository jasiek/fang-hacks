/* One poll() loop serves HTTP and RTSP. Frames are shared between clients by reference; each client has a short
   queue and its own packet position, and every socket is non-blocking, so a slow one only loses its own frames. */
#include "fangd.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define MAXCONN 24
#define QMAX 90
#define QBYTES (700 * 1024)
#define INBUF 6144
#define OUTMAX (64 * 1024) /* unread replies: take no more requests from this client */
#define MTU 1400          /* RTP payload */
#define BATCH 14          /* RTP packets per writev */
#define UDP_PORT 6970     /* RTP; RTCP is the next one */

enum { M_NONE, M_RTSP, M_MP4, M_MJPEG, M_AUDIO, M_SNAP };
struct track {
  int on, tcp, ch;
  struct sockaddr_in rtp, rtcp;
  u16 seq; u32 ssrc, packets, bytes;
  u64 next_sr;
};
struct conn {
  int fd, rtsp, closing, blocked, mode, vs; /* vs: which video stream */
  char ip[16];
  char in[INBUF + 1]; int nin;
  struct sb out; int ooff;
  u64 active;
  int wait_key;
  struct frame *q[QMAX]; int qh, qn, qbytes;
  struct frame *cur; int nal, off;           /* position inside the frame being sent */
  struct iovec iov[2 * BATCH + 4]; int iovn, iovi;
  u8 hdr[BATCH * 20 + 64]; u8 lens[MAXNAL][4];
  struct track t[2];                         /* video, audio */
  char session[17]; int playing;
  u32 seq, last_ts; u64 tfdt;                /* MP4 */
};
static struct conn *conns[MAXCONN];
static int http_fd = -1, rtsp_fd = -1, rtp_fd = -1, rtcp_fd = -1, http_port, udp_port;
static int restart_in, reboot_in; /* ms deadlines, set after the reply is queued */
static u64 restart_at, reboot_at;
static struct { u32 frames, bytes; int fps10, kbps; } stat_[NSTREAM];
static int cpu_percent = -1; /* whole camera, over the last 2 s; -1 until known */

/* ---------------------------------------------------------------- connections */

static void recount(void) { /* tell the capture threads which streams have viewers */
  int w[NSTREAM] = { 0 };
  for (int i = 0; i < MAXCONN; i++) {
    struct conn *c = conns[i];
    if (!c) continue;
    if (c->mode == M_RTSP && c->playing) { w[c->vs] += c->t[0].on; w[ST_AUDIO] += c->t[1].on; }
    else if (c->mode == M_MP4 || c->mode == M_MJPEG) w[c->vs]++;
    else if (c->mode == M_AUDIO) w[ST_AUDIO]++;
  }
  for (int i = 0; i < NSTREAM; i++) hub_want[i] = w[i];
}
static void q_flush(struct conn *c) {
  for (; c->qn; c->qn--, c->qh = (c->qh + 1) % QMAX) frame_unref(c->q[c->qh]);
  c->qbytes = 0;
}
static void conn_free(int i) {
  struct conn *c = conns[i];
  q_flush(c); frame_unref(c->cur);
  close(c->fd); free(c->out.p); free(c);
  conns[i] = 0;
  recount();
}
static void enqueue(struct conn *c, struct frame *f) {
  int video = f->stream < 2;
  if (c->mode == M_MJPEG && c->qn) return; /* pictures stand alone: skip instead of queueing */
  if (video && c->mode != M_MJPEG) {
    if (c->wait_key) { if (!f->key) return; c->wait_key = 0; }
    if (c->qn >= QMAX - 2 || c->qbytes + f->len > QBYTES) { /* too slow: start again at a key frame */
      q_flush(c);
      if (!f->key) { c->wait_key = 1; hub_key[f->stream] = 1; return; }
    }
  } else if (c->qn >= QMAX - 1) return;
  c->q[(c->qh + c->qn++) % QMAX] = f;
  c->qbytes += f->len; f->ref++;
}

/* ---------------------------------------------------------------- packets */

static void iov_add(struct conn *c, const void *p, int n) { c->iov[c->iovn].iov_base = (void *)p; c->iov[c->iovn++].iov_len = n; }
static void put16(u8 *p, u32 v) { p[0] = v >> 8; p[1] = v; }
static void put32(u8 *p, u32 v) { put16(p, v >> 16); put16(p + 2, v); }

/* Next RTP packet of the current frame: header into h (returns its size), payload by reference. 0 at the end. */
static int rtp_next(struct conn *c, u8 *h, const u8 **pay, int *n) {
  struct frame *f = c->cur;
  int video = f->stream < 2, hn = 12, marker = 1;
  struct track *t = &c->t[!video];
  if (!video) {
    if (c->nal) return 0;
    c->nal = 1; *pay = f->data; *n = f->len; marker = 0;
  } else {
    /* a key frame is preceded by the parameter sets: nal -2 is the SPS, -1 the PPS */
    struct params *p = &vparams[f->stream];
    if (c->nal >= f->nnal) return 0;
    if (c->nal < 0) {
      *pay = c->nal == -2 ? p->sps : p->pps; *n = c->nal == -2 ? p->nsps : p->npps;
      marker = 0; c->nal++;
    } else {
      const u8 *d = f->data + f->nal[c->nal].off; int len = f->nal[c->nal].len;
      if (len <= MTU) { *pay = d; *n = len; c->nal++; marker = c->nal == f->nnal; }
      else { /* FU-A */
        int at = c->off ? c->off : 1, m = len - at > MTU - 2 ? MTU - 2 : len - at, last = at + m == len;
        h[12] = (d[0] & 0xe0) | 28;
        h[13] = (d[0] & 0x1f) | (c->off ? 0 : 0x80) | (last ? 0x40 : 0);
        hn = 14; *pay = d + at; *n = m;
        c->off = at + m;
        if (last) { c->off = 0; c->nal++; }
        marker = last && c->nal == f->nnal;
      }
    }
  }
  h[0] = 0x80; h[1] = (video ? 96 : 8) | (marker ? 0x80 : 0);
  put16(h + 2, t->seq++); put32(h + 4, f->ts); put32(h + 8, t->ssrc);
  t->packets++; t->bytes += hn - 12 + *n;
  return hn;
}
/* Sender report plus CNAME: ties both RTP clocks to wall time, which is what keeps sound and picture together. */
static int sender_report(struct track *t, int audio, u8 *p) {
  struct timespec w, m;
  clock_gettime(CLOCK_REALTIME, &w); clock_gettime(CLOCK_MONOTONIC, &m);
  put32(p, 0x80c80006); put32(p + 4, t->ssrc);
  put32(p + 8, (u32)w.tv_sec + 2208988800u); put32(p + 12, (u32)(((u64)w.tv_nsec << 32) / 1000000000));
  put32(p + 16, audio ? (u32)m.tv_sec * 8000u + (u32)(m.tv_nsec / 125000) : (u32)m.tv_sec * 90000u + (u32)(m.tv_nsec / 1000) * 9 / 100);
  put32(p + 20, t->packets); put32(p + 24, t->bytes);
  put32(p + 28, 0x81ca0003); put32(p + 32, t->ssrc); memcpy(p + 36, "\1\5fangd\0", 8);
  return 44;
}
static int next_frame(struct conn *c) {
  frame_unref(c->cur); c->cur = 0;
  if (!c->qn) return 0;
  c->cur = c->q[c->qh]; c->qh = (c->qh + 1) % QMAX; c->qn--; c->qbytes -= c->cur->len;
  c->off = 0; c->nal = c->cur->stream < 2 && c->cur->key ? -2 : 0;
  return 1;
}

/* Fills iov with the next piece to write. 0: nothing to send. */
static int build_rtsp(struct conn *c) {
  int hn = 0; u8 *h = c->hdr;
  for (int k = 0; k < BATCH; ) {
    if (!c->cur && !next_frame(c)) break;
    int a = c->cur->stream == ST_AUDIO;
    struct track *t = &c->t[a];
    if (!t->tcp) break; /* handled by send_udp */
    u64 now = now_ms();
    if (now >= t->next_sr) {
      if (hn) break; /* a report goes first in a batch, and hdr has room for one */
      t->next_sr = now + 5000;
      int n = sender_report(t, a, h + 4);
      h[0] = '$'; h[1] = t->ch + 1; put16(h + 2, n);
      iov_add(c, h, n + 4); h += n + 4; hn += n + 4;
    }
    const u8 *pay; int n, m = rtp_next(c, h + 4, &pay, &n);
    if (!m) { if (k) break; frame_unref(c->cur); c->cur = 0; continue; } /* iov still points into it: release it next time */
    h[0] = '$'; h[1] = t->ch; put16(h + 2, m + n);
    iov_add(c, h, m + 4); iov_add(c, pay, n);
    h += m + 4; hn += m + 4; k++;
  }
  return hn;
}
static int build_mp4(struct conn *c) {
  if (!next_frame(c)) return 0;
  struct frame *f = c->cur;
  int size = 0, init = 0;
  u8 *h = c->hdr;
  if (!c->seq) { /* first key frame: the header goes out with it */
    u8 seg[1024]; init = mp4_init_segment(seg, sizeof seg, &vparams[f->stream]);
    if (init < 0) { c->closing = 1; return 0; }
    sb_add(&c->out, seg, init);
    c->last_ts = f->ts - 3000;
  }
  /* A frame's true duration is known only when the next one comes. Giving each frame the time since the previous
     one instead keeps the timeline gapless without holding anything back. */
  u32 dur = f->ts - c->last_ts;
  if (!dur) dur = 1;
  for (int i = 0; i < f->nnal; i++) size += 4 + f->nal[i].len;
  mp4_fragment(h, ++c->seq, c->tfdt, dur, size, f->key);
  c->tfdt += dur; c->last_ts = f->ts;
  iov_add(c, h, MP4_FRAG_HDR);
  for (int i = 0; i < f->nnal; i++) {
    put32(c->lens[i], f->nal[i].len);
    iov_add(c, c->lens[i], 4); iov_add(c, f->data + f->nal[i].off, f->nal[i].len);
  }
  return 1;
}
static int build_mjpeg(struct conn *c) {
  if (!next_frame(c)) return 0;
  int n = snprintf((char *)c->hdr, sizeof c->hdr, "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %d\r\n\r\n", c->cur->len);
  iov_add(c, c->hdr, n); iov_add(c, c->cur->data, c->cur->len); iov_add(c, "\r\n", 2);
  return 1;
}
static int build_audio(struct conn *c) {
  if (!next_frame(c)) return 0;
  iov_add(c, c->cur->data, c->cur->len);
  return 1;
}

static int udp_out(int fd, const struct sockaddr_in *to, const void *h, int hn, const void *d, int n) {
  struct iovec v[2] = { { (void *)h, hn }, { (void *)d, n } };
  struct msghdr m = { .msg_name = (void *)to, .msg_namelen = sizeof *to, .msg_iov = v, .msg_iovlen = n ? 2 : 1 };
  return sendmsg(fd, &m, MSG_DONTWAIT | MSG_NOSIGNAL) < 0 && (errno == EAGAIN || errno == ENOBUFS) ? -1 : 0;
}
static int udp_blocked;
static int send_udp(struct conn *c) { /* 1 when it sent all it had */
  for (int budget = 96; budget > 0; budget--) {
    if (!c->cur && !next_frame(c)) return 1;
    int a = c->cur->stream == ST_AUDIO;
    struct track *t = &c->t[a];
    u8 h[64]; const u8 *pay; int n;
    if (now_ms() >= t->next_sr) { t->next_sr = now_ms() + 5000; n = sender_report(t, a, h); udp_out(rtcp_fd, &t->rtcp, h, n, 0, 0); }
    struct track t0 = *t; int nal0 = c->nal, off0 = c->off;
    int m = rtp_next(c, h, &pay, &n);
    if (!m) { frame_unref(c->cur); c->cur = 0; continue; }
    if (udp_out(rtp_fd, &t->rtp, h, m, pay, n)) { *t = t0; c->nal = nal0; c->off = off0; udp_blocked = 1; return 0; }
  }
  udp_blocked = 1; /* give others a turn; POLLOUT brings us back */
  return 0;
}

/* Writes as much as the socket takes. -1: the connection is gone. */
static int pump(struct conn *c) {
  for (;;) {
    c->blocked = 0;
    ssize_t r;
    /* order: a started packet, then replies, then new packets */
    if (c->iovi < c->iovn && !(c->mode == M_MP4 && c->out.len > c->ooff)) {
      struct msghdr m = { .msg_iov = c->iov + c->iovi, .msg_iovlen = c->iovn - c->iovi };
      r = sendmsg(c->fd, &m, MSG_DONTWAIT | MSG_NOSIGNAL);
      if (r > 0) {
        c->active = now_ms();
        while (r > 0) {
          struct iovec *v = &c->iov[c->iovi];
          if ((size_t)r >= v->iov_len) { r -= v->iov_len; c->iovi++; }
          else { v->iov_base = (char *)v->iov_base + r; v->iov_len -= r; r = 0; }
        }
        continue;
      }
    } else if (c->out.len > c->ooff) {
      r = send(c->fd, c->out.p + c->ooff, c->out.len - c->ooff, MSG_DONTWAIT | MSG_NOSIGNAL);
      if (r > 0) {
        c->active = now_ms(); c->ooff += r;
        if (c->ooff == c->out.len) c->ooff = c->out.len = 0;
        continue;
      }
    } else {
      if (c->closing && c->mode == M_NONE) return -1; /* "Connection: close" still gets its picture or stream */
      c->iovi = c->iovn = 0;
      int more = 0;
      if (c->mode == M_RTSP && c->playing) {
        if ((c->t[0].on && !c->t[0].tcp) || (c->t[1].on && !c->t[1].tcp)) { send_udp(c); return 0; }
        more = build_rtsp(c);
      } else if (c->mode == M_MP4) more = build_mp4(c);
      else if (c->mode == M_MJPEG) more = build_mjpeg(c);
      else if (c->mode == M_AUDIO) more = build_audio(c);
      if (!more) return 0;
      continue;
    }
    if (r < 0 && errno == EINTR) continue;
    if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) { c->blocked = 1; return 0; }
    return -1;
  }
}

/* ---------------------------------------------------------------- requests */

static const char *header(const char *req, const char *name, char *val, int cap) {
  int n = strlen(name);
  for (const char *p = strstr(req, "\r\n"); p; p = strstr(p, "\r\n")) {
    p += 2;
    if (strncasecmp(p, name, n) || p[n] != ':') continue;
    p += n + 1;
    while (*p == ' ' || *p == '\t') p++;
    int i = 0;
    while (p[i] && p[i] != '\r' && i < cap - 1) { val[i] = p[i]; i++; }
    val[i] = 0;
    return val;
  }
  return 0;
}
static void http_reply(struct conn *c, int code, const char *type, const char *extra, const void *body, int n) {
  const char *msg = code == 200 ? "OK" : code == 304 ? "Not Modified" : code == 400 ? "Bad Request" : code == 401 ? "Unauthorized" :
                    code == 403 ? "Forbidden" : code == 404 ? "Not Found" : code == 409 ? "Conflict" : code == 503 ? "Service Unavailable" : "Error";
  sb_fmt(&c->out, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %d\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n%s\r\n", code, msg, type, n, extra ? extra : "");
  sb_add(&c->out, body, n);
}
static void http_text(struct conn *c, int code, const char *s) { http_reply(c, code, "text/plain; charset=utf-8", 0, s, strlen(s)); }
static void http_sb(struct conn *c, struct sb *b) { http_reply(c, 200, "application/json", 0, b->p, b->len); free(b->p); }

static long meminfo(const char *txt, const char *key) { const char *p = strstr(txt, key); return p ? atol(p + strlen(key)) : 0; }
static void status_json(struct sb *b) {
  char t[2048]; time_t now = time(0); struct tm tm; localtime_r(&now, &tm);
  char when[32]; strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", &tm);
  sb_fmt(b, "{\"version\":\"%s\",\"name\":", VERSION); sb_json(b, cfg.name);
  sb_fmt(b, ",\"time\":\"%s\",\"uptime\":%llu,\"auth\":%d,\"user\":", when, (unsigned long long)(now_ms() / 1000), config_auth_on()); sb_json(b, cfg.user);
  if (read_file("/proc/loadavg", t, sizeof t) > 0) sb_fmt(b, ",\"load\":%.2f", atof(t));
  sb_fmt(b, ",\"cpu\":%d", cpu_percent);
  if (read_file("/proc/meminfo", t, sizeof t) > 0)
    sb_fmt(b, ",\"mem_total\":%ld,\"mem_free\":%ld", meminfo(t, "MemTotal:"), meminfo(t, "MemFree:") + meminfo(t, "Buffers:") + meminfo(t, "\nCached:"));
  int sig = -1;
  if (read_file("/proc/net/wireless", t, sizeof t) > 0) { char *p = strstr(t, "wlan0:"); if (p) sscanf(p, "wlan0: %*s %d", &sig); }
  sb_fmt(b, ",\"wifi_quality\":%d,\"night\":%d,\"audio\":%d,\"sensor_fps\":%.1f,\"streams\":[", sig, isp_is_night(), audio_ok, sensor_fps10 / 10.0);
  for (int i = 0; i < 2; i++)
    sb_fmt(b, "%s{\"codec\":\"%s\",\"width\":%d,\"height\":%d,\"fps\":%.1f,\"kbps\":%d,\"qp\":%d,\"viewers\":%d}", i ? "," : "",
           i && cfg.sub_codec == SUB_MJPEG ? "mjpeg" : "h264", 1920 >> (i ? cfg.sub_size + 1 : cfg.main_size), 1080 >> (i ? cfg.sub_size + 1 : cfg.main_size),
           stat_[i].fps10 / 10.0, stat_[i].kbps, video_qp[i], hub_want[i]);
  sb_fmt(b, "],\"clients\":[");
  int first = 1;
  for (int i = 0; i < MAXCONN; i++) {
    struct conn *c = conns[i];
    if (!c || c->mode == M_NONE || c->mode == M_SNAP || (c->mode == M_RTSP && !c->playing)) continue;
    sb_fmt(b, "%s{\"ip\":\"%s\",\"what\":\"%s\",\"stream\":\"%s\"}", first ? "" : ",", c->ip,
           c->mode == M_RTSP ? (c->t[0].tcp || c->t[1].tcp ? "RTSP/TCP" : "RTSP/UDP") : c->mode == M_AUDIO ? "Web audio" : "Web",
           c->mode == M_AUDIO ? "audio" : c->vs ? "sub" : "main");
    first = 0;
  }
  sb_fmt(b, "]}");
}

static void stream_mode(struct conn *c, int mode, int vs, const char *type) {
  sb_fmt(&c->out, "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nCache-Control: no-store\r\nConnection: close\r\nX-Accel-Buffering: no\r\n\r\n", type);
  c->mode = mode; c->vs = vs; c->wait_key = 1; c->closing = 0;
  if (vs < 2) hub_key[vs] = 1;
  recount();
}
static void config_post(struct conn *c, char *body) {
  if (restart_in || restart_at) { http_text(c, 409, "restarting, try again in a moment"); return; }
  struct config next = cfg;
  int restart = 0; char *save;
  for (char *kv = strtok_r(body, "&", &save); kv; kv = strtok_r(0, "&", &save)) {
    char *v = strchr(kv, '=');
    if (!v) { http_text(c, 400, "bad form"); return; }
    *v++ = 0;
    if (url_decode(kv) || url_decode(v)) { http_text(c, 400, "bad encoding"); return; }
    int r = strncmp(kv, "auth.", 5) ? config_set(&next, kv, v) : -1;
    if (r < 0) {
      char msg[160]; snprintf(msg, sizeof msg, r == -1 ? "unknown setting: %.60s" : "value not accepted for %.60s", kv);
      http_text(c, 400, msg); return;
    }
    restart |= r;
  }
  if (next.http_port == next.rtsp_port) { http_text(c, 400, "the two ports must differ"); return; }
  if (config_save(&next)) { http_text(c, 500, "could not write the settings to the card"); return; }
  if (!restart) { cfg = next; isp_apply(); } /* otherwise the restarted process reads them: the running streams keep their format */
  http_reply(c, 200, "application/json", 0, restart ? "{\"restart\":1}" : "{\"restart\":0}", 13);
  if (restart) restart_in = 700;
}
static char *form(char *body, const char *key) { /* decoded value or null; call once per key, on a copy */
  int n = strlen(key);
  for (char *p = body; p && *p; ) {
    char *e = strchr(p, '&');
    if (!strncmp(p, key, n) && p[n] == '=') { if (e) *e = 0; return url_decode(p + n + 1) ? 0 : p + n + 1; }
    p = e ? e + 1 : 0;
  }
  return 0;
}
static void password_post(struct conn *c, char *body) {
  char b1[INBUF], b2[INBUF];
  strcpy(b1, body); strcpy(b2, body);
  char *u = form(b1, "user"), *p = form(b2, "password");
  if (!u || !p || !*u || strlen(u) > 31 || strpbrk(u, ":\"\\")) { http_text(c, 400, "user name: 1 to 31 characters, without : \" or \\"); return; }
  if (strlen(p) < 8 || strlen(p) > 63) { http_text(c, 400, "password: 8 to 63 characters"); return; }
  if (restart_in || restart_at) { http_text(c, 409, "restarting, try again in a moment"); return; }
  struct config next = cfg;
  strcpy(next.user, u);
  md5_hexf(next.ha1, "%s:%s:%s", u, REALM, p);
  if (config_save(&next)) { http_text(c, 500, "could not write the settings to the card"); return; }
  cfg = next;
  logf_("password changed from %s", c->ip);
  http_text(c, 200, "ok");
}
static void wifi_post(struct conn *c, char *body) {
  char b1[INBUF], b2[INBUF];
  strcpy(b1, body); strcpy(b2, body);
  char *s = form(b1, "ssid"), *p = form(b2, "password");
  int r = s ? wifi_start_join(s, p ? p : "") : -2;
  memset(b2, 0, sizeof b2);
  if (r == -2) http_text(c, 400, "network name: 1 to 32 characters; password: 8 to 63, or empty for an open network");
  else if (r) http_text(c, 409, "still busy with the last request");
  else http_text(c, 200, "connecting");
}

static void http_request(struct conn *c, char *req, char *body) {
  char method[8] = "", target[256] = "", path[256], val[600];
  if (sscanf(req, "%7s %255s", method, target) != 2 || target[0] != '/') { http_text(c, 400, "bad request"); c->closing = 1; return; }
  strcpy(path, target); path[strcspn(path, "?")] = 0;
  int post = !strcmp(method, "POST");
  if (!post && strcmp(method, "GET")) { http_text(c, 400, "method not supported"); c->closing = 1; return; }
  if (header(req, "Connection", val, sizeof val) && !strcasecmp(val, "close")) c->closing = 1;
  if (!auth_ok(header(req, "Authorization", val, sizeof val), method, target)) {
    struct sb h = { 0 }; auth_challenge(&h, ", qop=\"auth\"");
    http_reply(c, 401, "text/plain", h.p, "password required\n", 18);
    free(h.p); return;
  }
  if (post) {
    /* A page on another site can make a browser POST here, but not with this header. */
    if (!header(req, "X-Fangd", val, sizeof val)) { http_text(c, 403, "missing X-Fangd header"); return; }
    if (!strcmp(path, "/api/config")) config_post(c, body);
    else if (!strcmp(path, "/api/password")) password_post(c, body);
    else if (!strcmp(path, "/api/wifi")) wifi_post(c, body);
    else if (!strcmp(path, "/api/wifi/scan")) { if (wifi_start_scan()) http_text(c, 409, "still busy with the last request"); else http_text(c, 200, "scanning"); }
    else if (!strcmp(path, "/api/restart")) { http_text(c, 200, "restarting"); restart_in = 700; }
    else if (!strcmp(path, "/api/reboot")) { http_text(c, 200, "rebooting"); reboot_in = 700; }
    else http_text(c, 404, "not found");
    return;
  }
  struct sb b = { 0 };
  int mj = cfg.sub_codec == SUB_MJPEG;
  if (!strcmp(path, "/")) http_reply(c, 200, "text/html; charset=utf-8",
      "Content-Encoding: gzip\r\nX-Frame-Options: DENY\r\nContent-Security-Policy: default-src 'self'; connect-src 'self' data:; script-src 'unsafe-inline'; style-src 'unsafe-inline'; img-src 'self' data: blob:; media-src blob:\r\n",
      web_index_gz, web_index_gz_len);
  else if (!strcmp(path, "/api/status")) { status_json(&b); http_sb(c, &b); }
  else if (!strcmp(path, "/api/config")) { config_json(&b); http_sb(c, &b); }
  else if (!strcmp(path, "/api/wifi")) { wifi_json(&b); http_sb(c, &b); }
  else if (!strcmp(path, "/api/log")) {
    char *t = malloc(16384); struct sb s = { 0 };
    if (t && log_path && read_tail(log_path, t, 16384) > 0) sb_add(&s, t, strlen(t));
    http_reply(c, 200, "text/plain; charset=utf-8", 0, s.p ? s.p : "", s.len);
    free(t); free(s.p);
  }
  else if (!strcmp(path, "/snapshot.jpg")) { c->mode = M_SNAP; hub_snap = 1; c->active = now_ms(); }
  else if (!strcmp(path, "/stream/main.mp4")) stream_mode(c, M_MP4, ST_MAIN, "video/mp4");
  else if (!strcmp(path, "/stream/sub.mp4") && !mj) stream_mode(c, M_MP4, ST_SUB, "video/mp4");
  else if (!strcmp(path, "/stream/sub.mjpg") && mj) stream_mode(c, M_MJPEG, ST_SUB, "multipart/x-mixed-replace; boundary=frame");
  else if (!strcmp(path, "/stream/audio.alaw") && audio_ok) stream_mode(c, M_AUDIO, ST_AUDIO, "audio/x-alaw-basic");
  else http_text(c, 404, "not found");
}

/* ---------------------------------------------------------------- RTSP */

static void rtsp_reply(struct conn *c, int code, const char *msg, const char *cseq, const char *extra, const char *body) {
  sb_fmt(&c->out, "RTSP/1.0 %d %s\r\nCSeq: %s\r\n%s", code, msg, cseq, extra ? extra : "");
  if (body) sb_fmt(&c->out, "Content-Type: application/sdp\r\nContent-Length: %d\r\n\r\n%s", (int)strlen(body), body);
  else sb_fmt(&c->out, "\r\n");
}
/* /main, /sub, or /unicast as in the old server; then optionally /track0 (video) or /track1 (audio) */
static int rtsp_path(const char *url, int *track) {
  char p[128];
  const char *s = strstr(url, "://");
  s = s ? strchr(s + 3, '/') : url;
  snprintf(p, sizeof p, "%.127s", s ? s : "/");
  p[strcspn(p, "?")] = 0;
  *track = -1;
  char *t = strstr(p, "/track");
  if (t) { *track = atoi(t + 6); *t = 0; }
  int n = strlen(p);
  while (n && p[n - 1] == '/') p[--n] = 0;
  if (!n || !strcmp(p, "/main") || !strcmp(p, "/unicast")) return ST_MAIN;
  if (!strcmp(p, "/sub") && cfg.sub_codec == SUB_H264) return ST_SUB;
  return -1;
}
static void rtsp_request(struct conn *c, char *req) {
  char method[20] = "", url[400] = "", cseq[24] = "0", v[600], extra[500];
  if (sscanf(req, "%19s %399s", method, url) != 2) { c->closing = 1; return; }
  header(req, "CSeq", cseq, sizeof cseq);
  if (!strcmp(method, "OPTIONS")) { rtsp_reply(c, 200, "OK", cseq, "Public: OPTIONS, DESCRIBE, SETUP, PLAY, PAUSE, TEARDOWN, GET_PARAMETER, SET_PARAMETER\r\n", 0); return; }
  if (!auth_ok(header(req, "Authorization", v, sizeof v), method, 0)) {
    struct sb h = { 0 }; auth_challenge(&h, "");
    rtsp_reply(c, 401, "Unauthorized", cseq, h.p, 0); free(h.p); return;
  }
  int track, vs = rtsp_path(url, &track);
  snprintf(extra, sizeof extra, "Session: %s;timeout=60\r\n", c->session);
  if (!strcmp(method, "GET_PARAMETER") || !strcmp(method, "SET_PARAMETER")) { rtsp_reply(c, 200, "OK", cseq, c->session[0] ? extra : 0, 0); return; }
  if (!strcmp(method, "TEARDOWN")) { c->playing = 0; q_flush(c); recount(); rtsp_reply(c, 200, "OK", cseq, 0, 0); c->closing = 1; return; }
  if (vs < 0) { rtsp_reply(c, 404, "Not Found", cseq, 0, 0); return; }
  if (!strcmp(method, "DESCRIBE")) {
    if (!vparams_ready[vs]) { rtsp_reply(c, 503, "Service Unavailable", cseq, "Retry-After: 1\r\n", 0); return; }
    const struct params *p = &vparams[vs];
    char s64[120], p64[100], sdp[900];
    base64(p->sps, p->nsps, s64); base64(p->pps, p->npps, p64);
    snprintf(sdp, sizeof sdp, "v=0\r\no=- 1 1 IN IP4 0.0.0.0\r\ns=%s\r\nc=IN IP4 0.0.0.0\r\nt=0 0\r\na=range:npt=now-\r\n"
      "m=video 0 RTP/AVP 96\r\nb=AS:%d\r\na=rtpmap:96 H264/90000\r\na=fmtp:96 packetization-mode=1;profile-level-id=%02X%02X%02X;sprop-parameter-sets=%s,%s\r\na=control:track0\r\n%s",
      cfg.name, vs ? cfg.sub_kbps : cfg.main_kbps, p->sps[1], p->sps[2], p->sps[3], s64, p64,
      audio_ok ? "m=audio 0 RTP/AVP 8\r\na=rtpmap:8 PCMA/8000/1\r\na=control:track1\r\n" : "");
    snprintf(extra, sizeof extra, "Content-Base: %s%s\r\n", url, url[strlen(url) - 1] == '/' ? "" : "/");
    rtsp_reply(c, 200, "OK", cseq, extra, sdp); return;
  }
  if (!strcmp(method, "SETUP")) {
    if (track < 0) track = 0;
    if (track > 1 || (track == 1 && !audio_ok)) { rtsp_reply(c, 404, "Not Found", cseq, 0, 0); return; }
    if (c->playing) { rtsp_reply(c, 455, "Method Not Valid in This State", cseq, 0, 0); return; }
    if (!header(req, "Transport", v, sizeof v)) { rtsp_reply(c, 400, "Bad Request", cseq, 0, 0); return; }
    struct track *t = &c->t[track], *other = &c->t[!track];
    char *tcp = strstr(v, "RTP/AVP/TCP"), *cp = strstr(v, "client_port=");
    int a = 0, b = 0;
    struct track n = { .on = 1 };
    if (tcp) { /* one transport for the whole session keeps the sender simple; clients never mix */
      n.tcp = 1; n.ch = track * 2;
      char *il = strstr(tcp, "interleaved=");
      if (il) n.ch = atoi(il + 12);
      if (n.ch < 0 || n.ch > 254) n.ch = track * 2;
    } else if (cp && !strstr(v, "multicast") && sscanf(cp, "client_port=%d-%d", &a, &b) >= 1 && a > 1023 && a < 65535 && rtp_fd >= 0) {
      if (b < 1024 || b > 65535) b = a + 1;
      socklen_t l = sizeof n.rtp;
      getpeername(c->fd, (void *)&n.rtp, &l); /* only ever back to the peer itself */
      n.rtcp = n.rtp; n.rtp.sin_port = htons(a); n.rtcp.sin_port = htons(b);
    } else { rtsp_reply(c, 461, "Unsupported Transport", cseq, 0, 0); return; }
    if (other->on && other->tcp != n.tcp) { rtsp_reply(c, 461, "Unsupported Transport", cseq, 0, 0); return; }
    random_bytes(&n.ssrc, 4); random_bytes(&n.seq, 2);
    *t = n;
    if (!track) c->vs = vs;
    if (!c->session[0]) { u32 r[2]; random_bytes(r, 8); snprintf(c->session, sizeof c->session, "%08x%08x", r[0], r[1]); }
    if (n.tcp) snprintf(extra, sizeof extra, "Transport: RTP/AVP/TCP;unicast;interleaved=%d-%d;ssrc=%08X\r\nSession: %s;timeout=60\r\n", n.ch, n.ch + 1, n.ssrc, c->session);
    else snprintf(extra, sizeof extra, "Transport: RTP/AVP;unicast;client_port=%d-%d;server_port=%d-%d;ssrc=%08X\r\nSession: %s;timeout=60\r\n", a, b, udp_port, udp_port + 1, n.ssrc, c->session);
    rtsp_reply(c, 200, "OK", cseq, extra, 0); return;
  }
  if (!strcmp(method, "PLAY")) {
    if (!c->t[0].on && !c->t[1].on) { rtsp_reply(c, 455, "Method Not Valid in This State", cseq, 0, 0); return; }
    snprintf(extra, sizeof extra, "Session: %s;timeout=60\r\nRange: npt=now-\r\n", c->session);
    rtsp_reply(c, 200, "OK", cseq, extra, 0);
    c->mode = M_RTSP; c->playing = 1; c->wait_key = 1; hub_key[c->vs] = 1; recount(); return;
  }
  if (!strcmp(method, "PAUSE")) { c->playing = 0; q_flush(c); recount(); rtsp_reply(c, 200, "OK", cseq, extra, 0); return; }
  rtsp_reply(c, 501, "Not Implemented", cseq, 0, 0);
}

/* ---------------------------------------------------------------- loop */

static int conn_read(struct conn *c) { /* -1: gone */
  int r = recv(c->fd, c->in + c->nin, INBUF - c->nin, MSG_DONTWAIT);
  if (r == 0) return -1;
  if (r < 0) return errno == EAGAIN || errno == EINTR ? 0 : -1;
  c->active = now_ms();
  if (!c->rtsp && c->mode != M_NONE) { c->nin = 0; return 0; } /* streaming: nothing more to hear */
  c->nin += r;
  for (;;) {
    int used;
    if (c->rtsp && c->nin >= 1 && c->in[0] == '$') { /* the client's RTCP */
      if (c->nin < 4) break;
      used = 4 + ((u8)c->in[2] << 8 | (u8)c->in[3]);
      if (used > INBUF) return -1;
      if (c->nin < used) break;
    } else {
      c->in[c->nin] = 0;
      char *e = strstr(c->in, "\r\n\r\n"), v[24];
      if (!e) { if (c->nin >= INBUF || strlen(c->in) < (size_t)c->nin) return -1; break; }
      e[2] = 0; /* header() must not look into the body */
      int body = header(c->in, "Content-Length", v, sizeof v) ? atoi(v) : 0;
      if (body < 0 || body > INBUF) return -1; /* before adding: the sum of a huge one would wrap around */
      used = e + 4 - c->in + body;
      if (used > INBUF) return -1;
      if (c->nin < used) { e[2] = '\r'; break; }
      char save = c->in[used]; c->in[used] = 0;
      if (c->rtsp) rtsp_request(c, c->in); else http_request(c, c->in, e + 4);
      c->in[used] = save;
    }
    memmove(c->in, c->in + used, c->nin - used); c->nin -= used;
    if (c->closing || (!c->rtsp && c->mode != M_NONE)) break;
    if (!c->nin) break;
  }
  return 0;
}

static int listen_on(int port, int type) {
  int fd = socket(AF_INET, type, 0), one = 1;
  if (fd < 0) return -1;
  fcntl(fd, F_SETFD, FD_CLOEXEC); fcntl(fd, F_SETFL, O_NONBLOCK);
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
  if (bind(fd, (void *)&a, sizeof a) || (type == SOCK_STREAM && listen(fd, 8))) { close(fd); return -1; }
  return fd;
}
static void conn_accept(int lfd, int rtsp) {
  struct sockaddr_in a; socklen_t l = sizeof a;
  int fd = accept(lfd, (void *)&a, &l), one = 1, i = 0;
  if (fd < 0) return;
  while (i < MAXCONN && conns[i]) i++;
  struct conn *c = i < MAXCONN ? calloc(1, sizeof *c) : 0;
  if (!c) { close(fd); return; }
  fcntl(fd, F_SETFD, FD_CLOEXEC); fcntl(fd, F_SETFL, O_NONBLOCK);
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
  c->fd = fd; c->rtsp = rtsp; c->active = now_ms();
  snprintf(c->ip, sizeof c->ip, "%s", inet_ntoa(a.sin_addr));
  conns[i] = c;
}

static void deliver(struct frame *list) {
  while (list) {
    struct frame *f = list; list = f->next;
    if (f->stream < NSTREAM) { stat_[f->stream].frames++; stat_[f->stream].bytes += f->len; }
    for (int i = 0; i < MAXCONN; i++) {
      struct conn *c = conns[i];
      if (!c || (c->closing && c->mode == M_NONE)) continue;
      if (f->stream == ST_JPEG) {
        if (c->mode != M_SNAP) continue;
        c->mode = M_NONE;
        http_reply(c, 200, "image/jpeg", 0, f->data, f->len);
      } else if (f->stream == ST_AUDIO) {
        if (c->mode == M_AUDIO || (c->mode == M_RTSP && c->playing && c->t[1].on)) enqueue(c, f);
      } else if (c->vs == f->stream && (c->mode == M_MP4 || c->mode == M_MJPEG || (c->mode == M_RTSP && c->playing && c->t[0].on))) enqueue(c, f);
    }
    frame_unref(f);
  }
}

static void cpu_sample(void) { /* /proc/stat counts ticks since boot: usage is the difference of two readings */
  static u32 last_all, last_idle;
  char t[256]; u32 v[8] = { 0 }, all = 0;
  if (read_file("/proc/stat", t, sizeof t) <= 0 ||
      sscanf(t, "cpu %u %u %u %u %u %u %u %u", v, v + 1, v + 2, v + 3, v + 4, v + 5, v + 6, v + 7) < 4) return;
  for (int i = 0; i < 8; i++) all += v[i];
  u32 idle = v[3] + v[4], da = all - last_all, di = idle - last_idle; /* waiting for the card is not CPU work */
  if (last_all && da) cpu_percent = di >= da ? 0 : (int)((da - di) * 100 / da);
  last_all = all; last_idle = idle;
}

static void every_second(u64 now) {
  static u64 t_stat; static int minute;
  isp_tick();
  if (++minute % 60 == 0) tz_apply(); /* daylight saving */
  if (now - t_stat >= 2000) {
    u32 ms = now - t_stat;
    for (int i = 0; i < NSTREAM; i++) {
      stat_[i].fps10 = stat_[i].frames * 10000 / ms; stat_[i].kbps = (u64)stat_[i].bytes * 8 / ms;
      stat_[i].frames = stat_[i].bytes = 0;
    }
    t_stat = now;
    cpu_sample();
  }
  u32 beat = video_beat;
  if (beat && (int)((u32)now - beat) > 10000) fatal("video: no frame from the sensor for 10 s");
  for (int i = 0; i < MAXCONN; i++) {
    struct conn *c = conns[i];
    if (!c) continue;
    int idle = now > c->active ? (int)(now - c->active) : 0;
    int udp = c->mode == M_RTSP && c->playing && !c->t[0].tcp && !c->t[1].tcp;
    if (c->mode == M_SNAP && idle > 5000) { c->mode = M_NONE; http_text(c, 503, "no picture"); if (pump(c)) conn_free(i); }
    else if (!udp && idle > (c->mode == M_NONE ? 30000 : 15000)) conn_free(i); /* a UDP viewer ends with its TCP keepalive */
  }
}

void net_run(void) {
  int wake = hub_init();
  http_port = cfg.http_port;
  if ((http_fd = listen_on(http_port, SOCK_STREAM)) < 0) {
    logf_("http: port %d: %s, using 8080", http_port, strerror(errno));
    if ((http_fd = listen_on(http_port = 8080, SOCK_STREAM)) < 0) fatal("http: port 8080: %s", strerror(errno));
  }
  if ((rtsp_fd = listen_on(cfg.rtsp_port, SOCK_STREAM)) < 0) fatal("rtsp: port %d: %s", cfg.rtsp_port, strerror(errno));
  for (udp_port = UDP_PORT; udp_port < UDP_PORT + 20; udp_port += 2) {
    rtp_fd = listen_on(udp_port, SOCK_DGRAM); rtcp_fd = listen_on(udp_port + 1, SOCK_DGRAM);
    if (rtp_fd >= 0 && rtcp_fd >= 0) break;
    if (rtp_fd >= 0) close(rtp_fd);
    if (rtcp_fd >= 0) close(rtcp_fd);
    rtp_fd = rtcp_fd = -1;
  }
  video_start(); audio_start();
  logf_("fangd %s: web on port %d, rtsp on port %d%s", VERSION, http_port, cfg.rtsp_port, config_auth_on() ? "" : ", NO password set");
  u64 tick = 0;
  for (;;) {
    struct pollfd p[5 + MAXCONN]; int who[MAXCONN], n = 5;
    p[0] = (struct pollfd){ wake, POLLIN, 0 };
    p[1] = (struct pollfd){ http_fd, POLLIN, 0 };
    p[2] = (struct pollfd){ rtsp_fd, POLLIN, 0 };
    p[3] = (struct pollfd){ rtp_fd, POLLIN | (udp_blocked ? POLLOUT : 0), 0 };
    p[4] = (struct pollfd){ rtcp_fd, POLLIN, 0 };
    for (int i = 0; i < MAXCONN; i++) if (conns[i]) { who[n - 5] = i; p[n++] = (struct pollfd){ conns[i]->fd, (conns[i]->out.len < OUTMAX ? POLLIN : 0) | (conns[i]->blocked ? POLLOUT : 0), 0 }; }
    if (poll(p, n, 500) < 0 && errno != EINTR) fatal("poll: %s", strerror(errno));
    u64 now = now_ms();
    *net_beat = (u32)now;
    char junk[1500];
    if (p[3].revents & POLLIN) while (recv(rtp_fd, junk, sizeof junk, MSG_DONTWAIT) > 0) {}
    if (p[4].revents & POLLIN) while (recv(rtcp_fd, junk, sizeof junk, MSG_DONTWAIT) > 0) {}
    udp_blocked = 0;
    for (int k = 5; k < n; k++) if (p[k].revents & (POLLIN | POLLERR | POLLHUP) && conn_read(conns[who[k - 5]])) conn_free(who[k - 5]);
    if (p[0].revents) deliver(hub_take());
    if (p[1].revents) conn_accept(http_fd, 0);
    if (p[2].revents) conn_accept(rtsp_fd, 1);
    for (int i = 0; i < MAXCONN; i++) if (conns[i] && pump(conns[i])) conn_free(i);
    if (now - tick >= 1000) { tick = now; every_second(now); }
    if (restart_in) { restart_at = now + restart_in; restart_in = 0; }
    if (reboot_in) { reboot_at = now + reboot_in; reboot_in = 0; }
    if (restart_at && now >= restart_at) { logf_("restarting to apply settings"); _exit(EXIT_RESTART); }
    if (reboot_at && now >= reboot_at) { logf_("rebooting"); sync(); reboot(RB_AUTOBOOT); _exit(EXIT_RESTART); }
  }
}
