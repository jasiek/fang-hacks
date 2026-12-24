/* The RTSP server (RFC 2326). A player asks what there is (DESCRIBE), how to get each track
   (SETUP), and starts it (PLAY). The packets themselves are made in send.c. */
#include "conn.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#define SESSION_TIMEOUT 60 /* seconds, as told to the player */

struct request {
  const char *text; /* all of it, for find_header() */
  char method[20], url[400], cseq[24];
  int stream; /* STREAM_MAIN, STREAM_SUB, or -1 for an unknown path */
  int track;  /* TRACK_VIDEO, TRACK_AUDIO, or -1 if the URL names none */
};

/* ---- replies ---- */

/* headers: complete lines to add, or null */
static void reply(struct conn *c, const struct request *r, int code, const char *status,
                  const char *headers) {
  strbuf_printf(&c->out, "RTSP/1.0 %d %s\r\nCSeq: %s\r\n%s\r\n", code, status, r->cseq,
                headers ? headers : "");
}

static void reply_ok(struct conn *c, const struct request *r) {
  char headers[64] = "";
  if (c->session[0])
    snprintf(headers, sizeof headers, "Session: %s;timeout=%d\r\n", c->session, SESSION_TIMEOUT);
  reply(c, r, 200, "OK", headers);
}

static void reply_wrong_state(struct conn *c, const struct request *r) {
  reply(c, r, 455, "Method Not Valid in This State", 0);
}

static void reply_wrong_transport(struct conn *c, const struct request *r) {
  reply(c, r, 461, "Unsupported Transport", 0);
}

/* ---- DESCRIBE ---- */

static void add_description(struct strbuf *sdp, int stream) {
  const struct h264_params *params = &video_params[stream];
  char sps[120], pps[100];
  base64(params->sps, params->sps_len, sps);
  base64(params->pps, params->pps_len, pps);

  strbuf_printf(sdp,
                "v=0\r\n"
                "o=- 1 1 IN IP4 0.0.0.0\r\n"
                "s=%s\r\n"
                "c=IN IP4 0.0.0.0\r\n"
                "t=0 0\r\n"
                "a=range:npt=now-\r\n",
                cfg.name);
  strbuf_printf(sdp,
                "m=video 0 RTP/AVP 96\r\n"
                "b=AS:%d\r\n"
                "a=rtpmap:96 H264/90000\r\n"
                "a=fmtp:96 packetization-mode=1;profile-level-id=%02X%02X%02X;"
                "sprop-parameter-sets=%s,%s\r\n"
                "a=control:track0\r\n",
                stream == STREAM_SUB ? cfg.sub_kbps : cfg.main_kbps, params->sps[1], params->sps[2],
                params->sps[3], sps, pps);
  if (audio_available)
    strbuf_printf(sdp, "m=audio 0 RTP/AVP 8\r\n"
                       "a=rtpmap:8 PCMA/8000/1\r\n"
                       "a=control:track1\r\n");
}

static void handle_describe(struct conn *c, const struct request *r) {
  if (!video_params_ready[r->stream]) {
    reply(c, r, 503, "Service Unavailable", "Retry-After: 1\r\n");
    return;
  }
  struct strbuf sdp = { 0 };
  add_description(&sdp, r->stream);
  int ends_with_slash = r->url[strlen(r->url) - 1] == '/';
  char headers[600];
  snprintf(headers, sizeof headers,
           "Content-Base: %s%s\r\n"
           "Content-Type: application/sdp\r\n"
           "Content-Length: %d\r\n",
           r->url, ends_with_slash ? "" : "/", sdp.len);
  reply(c, r, 200, "OK", headers);
  strbuf_add(&c->out, sdp.data, sdp.len);
  free(sdp.data);
}

/* ---- SETUP ---- */

/* Reads how the player wants to get a track, for example "RTP/AVP/TCP;unicast;interleaved=0-1" or
   "RTP/AVP;unicast;client_port=5000-5001". Returns 0 if it cannot be done. */
static int parse_transport(const struct conn *c, const char *transport, int track,
                           struct track *t) {
  memset(t, 0, sizeof *t);
  t->enabled = 1;

  const char *tcp = strstr(transport, "RTP/AVP/TCP");
  if (tcp) {
    t->over_tcp = 1;
    const char *channel = strstr(tcp, "interleaved=");
    t->channel = channel ? atoi(channel + strlen("interleaved=")) : -1;
    if (t->channel < 0 || t->channel > 254)
      t->channel = track * 2;
    return 1;
  }

  const char *ports = strstr(transport, "client_port=");
  int rtp_port = 0, rtcp_port = 0;
  if (!ports || strstr(transport, "multicast") || rtp_fd < 0)
    return 0;
  if (sscanf(ports, "client_port=%d-%d", &rtp_port, &rtcp_port) < 1 || rtp_port < 1024 ||
      rtp_port > 65534)
    return 0;
  if (rtcp_port < 1024 || rtcp_port > 65535)
    rtcp_port = rtp_port + 1;
  /* Only ever to the player itself, so nobody can point a stream at someone else. */
  socklen_t len = sizeof t->rtp_to;
  if (getpeername(c->fd, (struct sockaddr *)&t->rtp_to, &len))
    return 0;
  t->rtcp_to = t->rtp_to;
  t->rtp_to.sin_port = htons(rtp_port);
  t->rtcp_to.sin_port = htons(rtcp_port);
  return 1;
}

static void make_session(struct conn *c) {
  if (c->session[0])
    return;
  u32 random[2];
  random_bytes(random, sizeof random);
  snprintf(c->session, sizeof c->session, "%08x%08x", random[0], random[1]);
}

static void handle_setup(struct conn *c, const struct request *r) {
  int track = r->track < 0 ? TRACK_VIDEO : r->track;
  if (track > TRACK_AUDIO || (track == TRACK_AUDIO && !audio_available)) {
    reply(c, r, 404, "Not Found", 0);
    return;
  }
  if (c->playing) {
    reply_wrong_state(c, r);
    return;
  }
  char transport[600];
  if (!find_header(r->text, "Transport", transport, sizeof transport)) {
    reply(c, r, 400, "Bad Request", 0);
    return;
  }
  struct track t;
  const struct track *other = &c->tracks[!track];
  /* One way for both tracks keeps send.c simple. Players never mix them. */
  if (!parse_transport(c, transport, track, &t) ||
      (other->enabled && other->over_tcp != t.over_tcp)) {
    reply_wrong_transport(c, r);
    return;
  }
  random_bytes(&t.source_id, sizeof t.source_id);
  random_bytes(&t.sequence, sizeof t.sequence);
  c->tracks[track] = t;
  if (track == TRACK_VIDEO)
    c->video_stream = r->stream;
  make_session(c);

  char how[120], headers[300];
  if (t.over_tcp)
    snprintf(how, sizeof how, "RTP/AVP/TCP;unicast;interleaved=%d-%d", t.channel, t.channel + 1);
  else
    snprintf(how, sizeof how, "RTP/AVP;unicast;client_port=%d-%d;server_port=%d-%d",
             ntohs(t.rtp_to.sin_port), ntohs(t.rtcp_to.sin_port), udp_port, udp_port + 1);
  snprintf(headers, sizeof headers, "Transport: %s;ssrc=%08X\r\nSession: %s;timeout=%d\r\n", how,
           t.source_id, c->session, SESSION_TIMEOUT);
  reply(c, r, 200, "OK", headers);
}

/* ---- the rest ---- */

static void handle_play(struct conn *c, const struct request *r) {
  if (!c->tracks[TRACK_VIDEO].enabled && !c->tracks[TRACK_AUDIO].enabled) {
    reply_wrong_state(c, r);
    return;
  }
  char headers[100];
  snprintf(headers, sizeof headers, "Session: %s;timeout=%d\r\nRange: npt=now-\r\n", c->session,
           SESSION_TIMEOUT);
  reply(c, r, 200, "OK", headers);
  c->mode = MODE_RTSP;
  c->playing = 1;
  c->wait_for_key = 1;
  hub_need_key[c->video_stream] = 1;
  conn_count_viewers();
}

static void stop_playing(struct conn *c) {
  c->playing = 0;
  conn_clear_queue(c);
  conn_count_viewers();
}

static void handle_pause(struct conn *c, const struct request *r) {
  stop_playing(c);
  reply_ok(c, r);
}

static void handle_teardown(struct conn *c, const struct request *r) {
  stop_playing(c);
  reply(c, r, 200, "OK", 0);
  c->mode = MODE_REQUESTS;
  c->closing = 1;
}

/* /main, /sub, or /unicast as in the old server; then possibly /track0
   (picture) or /track1 (sound). */
static void parse_url(struct request *r) {
  char path[128];
  const char *host = strstr(r->url, "://");
  const char *start = host ? strchr(host + 3, '/') : r->url;
  snprintf(path, sizeof path, "%.127s", start ? start : "/");
  path[strcspn(path, "?")] = 0;

  r->track = -1;
  char *track = strstr(path, "/track");
  if (track) {
    r->track = atoi(track + strlen("/track"));
    *track = 0;
  }
  int len = strlen(path);
  while (len && path[len - 1] == '/')
    path[--len] = 0;

  if (!len || !strcmp(path, "/main") || !strcmp(path, "/unicast"))
    r->stream = STREAM_MAIN;
  else if (!strcmp(path, "/sub") && cfg.sub_codec == SUB_H264)
    r->stream = STREAM_SUB;
  else
    r->stream = -1;
}

static int is_method(const struct request *r, const char *method) {
  return !strcmp(r->method, method);
}

static int may_continue(struct conn *c, const struct request *r) {
  char authorization[600];
  if (auth_ok(find_header(r->text, "Authorization", authorization, sizeof authorization), r->method,
              0))
    return 1;
  struct strbuf headers = { 0 };
  auth_challenge(&headers, "");
  reply(c, r, 401, "Unauthorized", headers.data);
  free(headers.data);
  return 0;
}

void rtsp_request(struct conn *c, const char *text) {
  struct request r = { .text = text, .cseq = "0" };
  if (sscanf(text, "%19s %399s", r.method, r.url) != 2) {
    c->closing = 1;
    return;
  }
  find_header(text, "CSeq", r.cseq, sizeof r.cseq);
  if (is_method(&r, "OPTIONS")) { /* players ask this before they log in */
    reply(c, &r, 200, "OK",
          "Public: OPTIONS, DESCRIBE, SETUP, PLAY, PAUSE, TEARDOWN, GET_PARAMETER, "
          "SET_PARAMETER\r\n");
    return;
  }
  if (!may_continue(c, &r))
    return;

  parse_url(&r);
  if (is_method(&r, "GET_PARAMETER") || is_method(&r, "SET_PARAMETER"))
    reply_ok(c, &r); /* players use these to keep the session alive */
  else if (is_method(&r, "TEARDOWN"))
    handle_teardown(c, &r);
  else if (r.stream < 0)
    reply(c, &r, 404, "Not Found", 0);
  else if (is_method(&r, "DESCRIBE"))
    handle_describe(c, &r);
  else if (is_method(&r, "SETUP"))
    handle_setup(c, &r);
  else if (is_method(&r, "PLAY"))
    handle_play(c, &r);
  else if (is_method(&r, "PAUSE"))
    handle_pause(c, &r);
  else
    reply(c, &r, 501, "Not Implemented", 0);
}
