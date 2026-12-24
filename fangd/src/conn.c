/* Connections: accepting, reading requests, and the queue of frames for each viewer. */
#include "conn.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

struct conn *connections[MAX_CONNECTIONS];

/* ---- opening and closing ---- */

static int find_free_slot(void) {
  for (int i = 0; i < MAX_CONNECTIONS; i++)
    if (!connections[i])
      return i;
  return -1;
}

void conn_accept(int listen_fd, int is_rtsp) {
  struct sockaddr_in address;
  socklen_t address_len = sizeof address;
  int fd = accept(listen_fd, (struct sockaddr *)&address, &address_len);
  if (fd < 0)
    return;
  int slot = find_free_slot();
  struct conn *c = slot >= 0 ? calloc(1, sizeof *c) : 0;
  if (!c) {
    close(fd);
    return;
  }
  int on = 1;
  fcntl(fd, F_SETFD, FD_CLOEXEC);
  fcntl(fd, F_SETFL, O_NONBLOCK);
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
  setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof on);
  c->fd = fd;
  c->is_rtsp = is_rtsp;
  c->last_active = now_ms();
  snprintf(c->ip, sizeof c->ip, "%s", inet_ntoa(address.sin_addr));
  connections[slot] = c;
}

void conn_close(int index) {
  struct conn *c = connections[index];
  conn_clear_queue(c);
  frame_unref(c->frame);
  close(c->fd);
  free(c->out.data);
  free(c);
  connections[index] = 0;
  conn_count_viewers();
}

/* Tells the capture threads which streams somebody wants. */
void conn_count_viewers(void) {
  int viewers[NUM_STREAMS] = { 0 };
  for (int i = 0; i < MAX_CONNECTIONS; i++) {
    const struct conn *c = connections[i];
    if (!c)
      continue;
    if (c->mode == MODE_MP4 || c->mode == MODE_MJPEG) {
      viewers[c->video_stream]++;
    } else if (c->mode == MODE_AUDIO) {
      viewers[STREAM_AUDIO]++;
    } else if (c->mode == MODE_RTSP && c->playing) {
      viewers[c->video_stream] += c->tracks[TRACK_VIDEO].enabled;
      viewers[STREAM_AUDIO] += c->tracks[TRACK_AUDIO].enabled;
    }
  }
  for (int i = 0; i < NUM_STREAMS; i++)
    hub_viewers[i] = viewers[i];
}

/* ---- the queue ---- */

void conn_clear_queue(struct conn *c) {
  while (c->queue_len) {
    frame_unref(c->queue[c->queue_first]);
    c->queue_first = (c->queue_first + 1) % QUEUE_FRAMES;
    c->queue_len--;
  }
  c->queue_bytes = 0;
}

/* H.264 frames build on each other. So a client that is too slow does not lose single
   frames: its queue is emptied, and it goes on with the next key frame. Returns whether this
   frame should be queued. */
static int accept_h264_frame(struct conn *c, const struct frame *f) {
  if (c->wait_for_key && !f->is_key)
    return 0;
  c->wait_for_key = 0;
  /* the last two places are for sound */
  int full = c->queue_len >= QUEUE_FRAMES - 2 || c->queue_bytes + f->len > QUEUE_BYTES;
  if (!full)
    return 1;
  conn_clear_queue(c);
  if (f->is_key)
    return 1;
  c->wait_for_key = 1;
  hub_need_key[f->stream] = 1;
  return 0;
}

void conn_enqueue(struct conn *c, struct frame *f) {
  int accepted;
  if (c->mode == MODE_MJPEG)
    accepted = c->queue_len == 0; /* each picture stands alone, so skipping is fine */
  else if (f->stream < NUM_VIDEO_STREAMS)
    accepted = accept_h264_frame(c, f);
  else
    accepted = c->queue_len < QUEUE_FRAMES - 1;
  if (!accepted)
    return;
  c->queue[(c->queue_first + c->queue_len) % QUEUE_FRAMES] = f;
  c->queue_len++;
  c->queue_bytes += f->len;
  f->refs++;
}

/* ---- reading requests ---- */

const char *find_header(const char *request, const char *name, char *out, int cap) {
  int name_len = strlen(name);
  for (const char *line = strstr(request, "\r\n"); line; line = strstr(line, "\r\n")) {
    line += 2;
    if (strncasecmp(line, name, name_len) || line[name_len] != ':')
      continue;
    const char *value = line + name_len + 1;
    while (*value == ' ' || *value == '\t')
      value++;
    snprintf(out, cap, "%.*s", (int)strcspn(value, "\r"), value);
    return out;
  }
  return 0;
}

enum { INCOMPLETE = 0, INVALID = -1 };

/* RTSP clients send reports about the reception inside the connection: '$', channel, 2 bytes of
   length, data. They are skipped. Returns the length of the packet. */
static int take_rtcp(const struct conn *c) {
  if (c->in_len < 4)
    return INCOMPLETE;
  int len = 4 + ((u8)c->in[2] << 8 | (u8)c->in[3]);
  if (len > REQUEST_MAX)
    return INVALID;
  return c->in_len < len ? INCOMPLETE : len;
}

/* Answers the request at the start of c->in, if all of it is there. Returns its length. */
static int take_request(struct conn *c) {
  c->in[c->in_len] = 0;
  char *head_end = strstr(c->in, "\r\n\r\n");
  if (!head_end) {
    int has_zero_byte = strlen(c->in) < (size_t)c->in_len;
    return c->in_len >= REQUEST_MAX || has_zero_byte ? INVALID : INCOMPLETE;
  }

  head_end[2] = 0; /* so that find_header() does not look into the body */
  char length_text[24];
  int body_len = 0;
  if (find_header(c->in, "Content-Length", length_text, sizeof length_text))
    body_len = atoi(length_text);
  if (body_len < 0 ||
      body_len > REQUEST_MAX) /* check it before adding: the sum of a huge one would wrap around */
    return INVALID;
  char *body = head_end + 4;
  int len = body - c->in + body_len;
  if (len > REQUEST_MAX)
    return INVALID;
  if (c->in_len < len) {
    head_end[2] = '\r';
    return INCOMPLETE;
  }

  char next_byte = c->in[len]; /* belongs to the next request */
  c->in[len] = 0;
  if (c->is_rtsp)
    rtsp_request(c, c->in);
  else
    http_request(c, c->in, body);
  c->in[len] = next_byte;
  return len;
}

static int is_http_stream(const struct conn *c) {
  return !c->is_rtsp && c->mode != MODE_REQUESTS;
}

int conn_read(struct conn *c) {
  int got = recv(c->fd, c->in + c->in_len, REQUEST_MAX - c->in_len, MSG_DONTWAIT);
  if (got == 0)
    return -1;
  if (got < 0)
    return errno == EAGAIN || errno == EINTR ? 0 : -1;
  c->last_active = now_ms();
  if (is_http_stream(c)) { /* nothing it says matters any more */
    c->in_len = 0;
    return 0;
  }

  c->in_len += got;
  while (c->in_len && !c->closing && !is_http_stream(c)) {
    int used = c->is_rtsp && c->in[0] == '$' ? take_rtcp(c) : take_request(c);
    if (used == INVALID)
      return -1;
    if (used == INCOMPLETE)
      break;
    c->in_len -= used;
    memmove(c->in, c->in + used, c->in_len);
  }
  return 0;
}
