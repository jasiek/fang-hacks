/* Sending: turns queued frames into RTP packets, MP4 fragments or JPEG parts, and writes
   them to the socket.

   Frames are never copied. Each write is a list of pieces (struct iovec): small headers from
   c->headers, and data that still sits in the frame. All sockets are non-blocking, so a slow client
   only holds up itself. */
#include "conn.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

#define REPORT_INTERVAL_MS  5000
#define UDP_PACKETS_AT_ONCE 96 /* then it is another client's turn */

#define RTP_VERSION     0x80
#define RTP_MARKER      0x80 /* on the last packet of a picture */
#define RTP_TYPE_H264   96
#define RTP_TYPE_ALAW   8
#define NAL_TYPE_SPLIT  28 /* "FU-A": a NAL unit in several packets */
#define SPLIT_FIRST     0x80
#define SPLIT_LAST      0x40
#define NTP_UNIX_OFFSET 2208988800u /* 1900 to 1970 in seconds */

int rtp_fd = -1, rtcp_fd = -1;
int udp_blocked;

static void put16(u8 *p, u32 value) {
  p[0] = value >> 8;
  p[1] = value;
}

static void put32(u8 *p, u32 value) {
  put16(p, value >> 16);
  put16(p + 2, value);
}

static void add_piece(struct conn *c, const void *data, int len) {
  struct iovec *piece = &c->pieces[c->piece_count++];
  piece->iov_base = (void *)data;
  piece->iov_len = len;
}

/* ---- the current frame ---- */

/* Before a key frame go the SPS and the PPS, as if they were NAL units -2 and -1 of it. */
enum { NAL_INDEX_SPS = -2, NAL_INDEX_PPS = -1 };

static void finish_frame(struct conn *c) {
  frame_unref(c->frame);
  c->frame = 0;
}

static int next_frame(struct conn *c) { /* 0 if none is waiting */
  finish_frame(c);
  if (!c->queue_len)
    return 0;
  struct frame *f = c->queue[c->queue_first];
  c->queue_first = (c->queue_first + 1) % QUEUE_FRAMES;
  c->queue_len--;
  c->queue_bytes -= f->len;
  c->frame = f;
  c->nal_offset = 0;
  c->nal_index = f->stream < NUM_VIDEO_STREAMS && f->is_key ? NAL_INDEX_SPS : 0;
  return 1;
}

/* ---- RTP ---- */

struct packet {
  u8 *header;
  int header_len;
  const u8 *payload;
  int payload_len;
  int marker;
};

static struct track *track_of_frame(struct conn *c) {
  return &c->tracks[c->frame->stream == STREAM_AUDIO ? TRACK_AUDIO : TRACK_VIDEO];
}

static int next_audio_payload(struct conn *c, struct packet *p) {
  if (c->nal_index) /* sent already: sound fits in one packet */
    return 0;
  c->nal_index = 1;
  p->payload = c->frame->data;
  p->payload_len = c->frame->len;
  return 1;
}

static void next_parameter_set(struct conn *c, struct packet *p) {
  const struct h264_params *params = &video_params[c->frame->stream];
  if (c->nal_index == NAL_INDEX_SPS) {
    p->payload = params->sps;
    p->payload_len = params->sps_len;
  } else {
    p->payload = params->pps;
    p->payload_len = params->pps_len;
  }
  c->nal_index++;
}

/* A NAL unit that does not fit in a packet is split. Its first byte is not sent as it is: two bytes
   in the header carry its contents, and say whether this is the first or the last part. */
static void next_nal_part(struct conn *c, struct packet *p, const u8 *nal, int nal_len) {
  int is_first = c->nal_offset == 0;
  int start = is_first ? 1 : c->nal_offset;
  int len = nal_len - start, len_max = RTP_PAYLOAD_MAX - 2;
  if (len > len_max)
    len = len_max;
  int is_last = start + len == nal_len;

  p->header[12] = (nal[0] & 0xe0) | NAL_TYPE_SPLIT;
  p->header[13] = (nal[0] & 0x1f) | (is_first ? SPLIT_FIRST : 0) | (is_last ? SPLIT_LAST : 0);
  p->header_len += 2;
  p->payload = nal + start;
  p->payload_len = len;
  if (is_last) {
    c->nal_offset = 0;
    c->nal_index++;
  } else {
    c->nal_offset = start + len;
  }
}

static int next_video_payload(struct conn *c, struct packet *p) {
  const struct frame *f = c->frame;
  if (c->nal_index >= f->num_nals)
    return 0;
  if (c->nal_index < 0) {
    next_parameter_set(c, p);
    return 1;
  }
  const u8 *nal = f->data + f->nals[c->nal_index].offset;
  int nal_len = f->nals[c->nal_index].len;
  if (nal_len > RTP_PAYLOAD_MAX) {
    next_nal_part(c, p, nal, nal_len);
  } else {
    p->payload = nal;
    p->payload_len = nal_len;
    c->nal_index++;
  }
  p->marker = c->nal_index == f->num_nals;
  return 1;
}

/* Makes the next packet of the current frame, with its header at `header`. Returns 0
   after the last one. */
static int next_packet(struct conn *c, u8 *header, struct packet *p) {
  int is_audio = c->frame->stream == STREAM_AUDIO;
  struct track *t = track_of_frame(c);
  *p = (struct packet){ .header = header, .header_len = 12 };
  if (!(is_audio ? next_audio_payload(c, p) : next_video_payload(c, p)))
    return 0;
  header[0] = RTP_VERSION;
  header[1] = (is_audio ? RTP_TYPE_ALAW : RTP_TYPE_H264) | (p->marker ? RTP_MARKER : 0);
  put16(header + 2, t->sequence++);
  put32(header + 4, c->frame->timestamp);
  put32(header + 8, t->source_id);
  t->packets++;
  t->bytes += p->header_len - 12 + p->payload_len;
  return 1;
}

/* An RTCP report says which wall clock time belongs to which RTP timestamp. Players need it to keep
   sound and picture together. Writes 44 bytes and returns that. */
static int make_report(struct track *t, int is_audio, u8 *p) {
  struct timespec wall;
  clock_gettime(CLOCK_REALTIME, &wall);
  u32 timestamp = is_audio ? now_8k() : now_90k();
  put32(p, 0x80c80006); /* sender report, 7 words */
  put32(p + 4, t->source_id);
  put32(p + 8, (u32)wall.tv_sec + NTP_UNIX_OFFSET);
  put32(p + 12, (u32)(((u64)wall.tv_nsec << 32) / 1000000000)); /* fraction of a second */
  put32(p + 16, timestamp);
  put32(p + 20, t->packets);
  put32(p + 24, t->bytes);
  put32(p + 28, 0x81ca0003); /* source description, 4 words */
  put32(p + 32, t->source_id);
  memcpy(p + 36, "\1\5fangd\0", 8); /* item 1 (CNAME), 5 letters */
  return 44;
}

static int report_is_due(struct track *t) {
  u64 now = now_ms();
  if (now < t->next_report)
    return 0;
  t->next_report = now + REPORT_INTERVAL_MS;
  return 1;
}

/* ---- RTP inside the RTSP connection ---- */

/* Each packet is preceded by '$', the channel, and its length. */
static void put_tcp_prefix(u8 *p, int channel, int len) {
  p[0] = '$';
  p[1] = channel;
  put16(p + 2, len);
}

static int build_rtp_write(struct conn *c) {
  u8 *header = c->headers;
  int packets = 0;
  while (packets < PACKETS_PER_WRITE) {
    if (!c->frame && !next_frame(c))
      break;
    struct track *t = track_of_frame(c);
    if (!t->over_tcp)
      break;

    /* A report goes first, or waits for the next write: c->headers has room for one. */
    if (now_ms() >= t->next_report) {
      if (c->piece_count)
        break;
      report_is_due(t); /* sets the time of the next one */
      int len = make_report(t, c->frame->stream == STREAM_AUDIO, header + 4);
      put_tcp_prefix(header, t->channel + 1, len);
      add_piece(c, header, 4 + len);
      header += 4 + len;
    }

    struct packet p;
    if (!next_packet(c, header + 4, &p)) {
      if (packets)
        break; /* the pieces still point into this frame, so keep it until the next write */
      finish_frame(c);
      continue;
    }
    put_tcp_prefix(header, t->channel, p.header_len + p.payload_len);
    add_piece(c, header, 4 + p.header_len);
    add_piece(c, p.payload, p.payload_len);
    header += 4 + p.header_len;
    packets++;
  }
  return c->piece_count > 0;
}

/* ---- RTP over UDP ---- */

static int udp_send(int fd, const struct sockaddr_in *to,
                    const struct packet *p) { /* 0 if the socket is full */
  struct iovec pieces[2] = { { p->header, p->header_len }, { (void *)p->payload, p->payload_len } };
  struct msghdr message = {
    .msg_name = (void *)to,
    .msg_namelen = sizeof *to,
    .msg_iov = pieces,
    .msg_iovlen = p->payload_len ? 2 : 1,
  };
  if (sendmsg(fd, &message, MSG_DONTWAIT | MSG_NOSIGNAL) >= 0)
    return 1;
  return errno != EAGAIN &&
         errno != ENOBUFS; /* other errors: the packet is lost, as UDP packets may be */
}

static void send_udp(struct conn *c) {
  for (int i = 0; i < UDP_PACKETS_AT_ONCE; i++) {
    if (!c->frame && !next_frame(c))
      return;
    struct track *t = track_of_frame(c);
    u8 header[64];
    if (report_is_due(t)) {
      int len = make_report(t, c->frame->stream == STREAM_AUDIO, header);
      udp_send(rtcp_fd, &t->rtcp_to, &(struct packet){ .header = header, .header_len = len });
    }

    struct track track_before = *t;
    int index_before = c->nal_index, offset_before = c->nal_offset;
    struct packet p;
    if (!next_packet(c, header, &p)) {
      finish_frame(c);
      continue;
    }
    if (!udp_send(rtp_fd, &t->rtp_to, &p)) { /* take it back and try again later */
      *t = track_before;
      c->nal_index = index_before;
      c->nal_offset = offset_before;
      break;
    }
  }
  udp_blocked = 1; /* there is more: come back as soon as the socket takes it */
}

/* ---- HTTP streams ---- */

static int build_mp4_write(struct conn *c) {
  if (!next_frame(c))
    return 0;
  const struct frame *f = c->frame;
  if (!c->mp4_sequence) { /* the start of the file goes out with the first key frame */
    u8 start[1024];
    int len = mp4_init_segment(start, sizeof start, &video_params[f->stream]);
    if (len < 0) {
      c->mode = MODE_REQUESTS;
      c->closing = 1;
      return 0;
    }
    strbuf_add(&c->out, start, len);
    c->mp4_last_timestamp = f->timestamp - 3000;
  }

  /* How long a frame lasts is only known when the next one comes. Using the time since the previous
     one instead keeps the timeline free of gaps, without holding a frame back. */
  u32 duration = f->timestamp - c->mp4_last_timestamp;
  if (!duration)
    duration = 1;
  int size = 0;
  for (int i = 0; i < f->num_nals; i++)
    size += 4 + f->nals[i].len;
  mp4_fragment_header(c->headers, ++c->mp4_sequence, c->mp4_time, duration, size, f->is_key);
  c->mp4_time += duration;
  c->mp4_last_timestamp = f->timestamp;

  add_piece(c, c->headers, MP4_FRAGMENT_HEADER_LEN);
  for (int i = 0; i < f->num_nals; i++) {
    put32(c->nal_lengths[i], f->nals[i].len);
    add_piece(c, c->nal_lengths[i], 4);
    add_piece(c, f->data + f->nals[i].offset, f->nals[i].len);
  }
  return 1;
}

static int build_mjpeg_write(struct conn *c) {
  if (!next_frame(c))
    return 0;
  char *header = (char *)c->headers;
  int len =
      snprintf(header, sizeof c->headers,
               "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %d\r\n\r\n", c->frame->len);
  add_piece(c, header, len);
  add_piece(c, c->frame->data, c->frame->len);
  add_piece(c, "\r\n", 2);
  return 1;
}

static int build_audio_write(struct conn *c) {
  if (!next_frame(c))
    return 0;
  add_piece(c, c->frame->data, c->frame->len);
  return 1;
}

/* ---- writing ---- */

static int uses_udp(const struct conn *c) {
  for (int i = 0; i < 2; i++)
    if (c->tracks[i].enabled && !c->tracks[i].over_tcp)
      return 1;
  return 0;
}

static int build_next_write(struct conn *c) { /* 0 if there is nothing to send */
  c->piece_count = c->piece_next = 0;
  switch (c->mode) {
  case MODE_RTSP:
    if (!c->playing)
      return 0;
    if (uses_udp(c)) {
      send_udp(c);
      return 0;
    }
    return build_rtp_write(c);
  case MODE_MP4:
    return build_mp4_write(c);
  case MODE_MJPEG:
    return build_mjpeg_write(c);
  case MODE_AUDIO:
    return build_audio_write(c);
  default:
    return 0;
  }
}

static ssize_t send_pieces(struct conn *c) {
  struct msghdr message = {
    .msg_iov = c->pieces + c->piece_next,
    .msg_iovlen = c->piece_count - c->piece_next,
  };
  ssize_t sent = sendmsg(c->fd, &message, MSG_DONTWAIT | MSG_NOSIGNAL);
  ssize_t left = sent;
  while (left > 0) {
    struct iovec *piece = &c->pieces[c->piece_next];
    if ((size_t)left < piece->iov_len) {
      piece->iov_base = (char *)piece->iov_base + left;
      piece->iov_len -= left;
      break;
    }
    left -= piece->iov_len;
    c->piece_next++;
  }
  return sent;
}

static ssize_t send_replies(struct conn *c) {
  ssize_t sent =
      send(c->fd, c->out.data + c->out_sent, c->out.len - c->out_sent, MSG_DONTWAIT | MSG_NOSIGNAL);
  if (sent > 0)
    c->out_sent += sent;
  if (c->out_sent == c->out.len)
    c->out_sent = c->out.len = 0;
  return sent;
}

int conn_send(struct conn *c) {
  c->blocked = 0;
  for (;;) {
    int replies_waiting = c->out.len > c->out_sent;
    int pieces_waiting = c->piece_next < c->piece_count;
    /* A write that has begun is finished first, or a reply would land in the middle of a packet.
       With MP4 it is the other way round: its start is queued as a reply, together with the pieces
       of the first frame. */
    ssize_t sent;
    if (pieces_waiting && !(c->mode == MODE_MP4 && replies_waiting)) {
      sent = send_pieces(c);
    } else if (replies_waiting) {
      sent = send_replies(c);
    } else if (c->closing && c->mode == MODE_REQUESTS) {
      return -1;
    } else if (build_next_write(c)) {
      continue;
    } else {
      return 0;
    }

    if (sent > 0) {
      c->last_active = now_ms();
    } else if (sent < 0 && errno == EAGAIN) {
      c->blocked = 1;
      return 0;
    } else if (sent == 0 || errno != EINTR) {
      return -1;
    }
  }
}
