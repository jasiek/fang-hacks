/* The network thread: one poll() loop that serves every client. */
#include "conn.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <unistd.h>

#define FALLBACK_HTTP_PORT  8080
#define UDP_PORT_TRIES      10
#define REPLY_TIME_MS       700   /* before a restart, for the reply to get out */
#define SENSOR_SILENCE_MS   10000 /* then the video driver hangs */
#define SNAPSHOT_TIMEOUT_MS 5000
#define IDLE_TIMEOUT_MS     30000 /* no request */
#define STREAM_TIMEOUT_MS   15000 /* a viewer that takes no data */

static int http_fd = -1, rtsp_fd = -1;
int udp_port;

/* ---- listening ---- */

static int listen_on(int port, int type) { /* type: SOCK_STREAM (TCP) or SOCK_DGRAM (UDP) */
  int fd = socket(AF_INET, type, 0), on = 1;
  if (fd < 0)
    return -1;
  fcntl(fd, F_SETFD, FD_CLOEXEC);
  fcntl(fd, F_SETFL, O_NONBLOCK);
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
  struct sockaddr_in address = { .sin_family = AF_INET, .sin_port = htons(port) };
  if (bind(fd, (struct sockaddr *)&address, sizeof address) ||
      (type == SOCK_STREAM && listen(fd, 8))) {
    int reason = errno;
    close(fd);
    errno = reason;
    return -1;
  }
  return fd;
}

static int open_http(void) { /* returns the port */
  http_fd = listen_on(cfg.http_port, SOCK_STREAM);
  if (http_fd >= 0)
    return cfg.http_port;
  /* The settings page must stay within reach, or a bad port could not be corrected. */
  log_msg("http: port %d: %s, using %d", cfg.http_port, strerror(errno), FALLBACK_HTTP_PORT);
  http_fd = listen_on(FALLBACK_HTTP_PORT, SOCK_STREAM);
  if (http_fd < 0)
    fatal("http: port %d: %s", FALLBACK_HTTP_PORT, strerror(errno));
  return FALLBACK_HTTP_PORT;
}

static void open_rtsp(void) {
  rtsp_fd = listen_on(cfg.rtsp_port, SOCK_STREAM);
  if (rtsp_fd < 0)
    fatal("rtsp: port %d: %s", cfg.rtsp_port, strerror(errno));
}

static void open_udp(void) { /* a free pair of ports. Without one, RTSP works over TCP only. */
  for (int i = 0; i < UDP_PORT_TRIES; i++) {
    udp_port = UDP_FIRST_PORT + 2 * i;
    rtp_fd = listen_on(udp_port, SOCK_DGRAM);
    rtcp_fd = listen_on(udp_port + 1, SOCK_DGRAM);
    if (rtp_fd >= 0 && rtcp_fd >= 0)
      return;
    if (rtp_fd >= 0)
      close(rtp_fd);
    if (rtcp_fd >= 0)
      close(rtcp_fd);
    rtp_fd = rtcp_fd = -1;
  }
}

/* ---- handing out frames ---- */

static int wants_frame(const struct conn *c, const struct frame *f) {
  int is_audio = f->stream == STREAM_AUDIO;
  switch (c->mode) {
  case MODE_RTSP:
    if (!c->playing || !c->tracks[is_audio ? TRACK_AUDIO : TRACK_VIDEO].enabled)
      return 0;
    return is_audio || c->video_stream == f->stream;
  case MODE_MP4:
  case MODE_MJPEG:
    return c->video_stream == f->stream;
  case MODE_AUDIO:
    return is_audio;
  default:
    return 0;
  }
}

static void hand_out(struct frame *f) {
  for (int i = 0; i < MAX_CONNECTIONS; i++) {
    struct conn *c = connections[i];
    if (!c)
      continue;
    if (f->stream != STREAM_SNAPSHOT) {
      if (wants_frame(c, f))
        conn_enqueue(c, f);
    } else if (c->mode == MODE_SNAPSHOT) {
      c->mode = MODE_REQUESTS;
      http_reply(c, 200, "image/jpeg", 0, f->data, f->len);
    }
  }
}

static void take_frames(void) {
  struct frame *f = hub_take_all();
  while (f) {
    struct frame *next = f->next;
    status_count_frame(f);
    hand_out(f);
    frame_unref(f);
    f = next;
  }
}

/* ---- restart and reboot ---- */

static u64 restart_at, reboot_at; /* now_ms(), 0 for never */

void net_restart_soon(void) {
  restart_at = now_ms() + REPLY_TIME_MS;
}

void net_reboot_soon(void) {
  reboot_at = now_ms() + REPLY_TIME_MS;
}

int net_is_restarting(void) {
  return restart_at != 0;
}

static void restart_if_due(u64 now) {
  if (restart_at && now >= restart_at) {
    log_msg("restarting to apply settings");
    _exit(EXIT_RESTART);
  }
  if (reboot_at && now >= reboot_at) {
    log_msg("rebooting");
    sync();
    reboot(RB_AUTOBOOT);
    _exit(EXIT_RESTART);
  }
}

/* ---- once per second ---- */

static int is_udp_viewer(const struct conn *c) {
  return c->mode == MODE_RTSP && c->playing && !c->tracks[TRACK_VIDEO].over_tcp &&
         !c->tracks[TRACK_AUDIO].over_tcp;
}

static void check_timeout(int index, u64 now) {
  struct conn *c = connections[index];
  int idle_ms = now > c->last_active ? (int)(now - c->last_active) : 0;
  if (c->mode == MODE_SNAPSHOT) {
    if (idle_ms > SNAPSHOT_TIMEOUT_MS) {
      c->mode = MODE_REQUESTS;
      http_text(c, 503, "no picture");
      if (conn_send(c))
        conn_close(index);
    }
    return;
  }
  if (is_udp_viewer(c)) /* says nothing for long; TCP keepalive notices when it has gone */
    return;
  if (idle_ms > (c->mode == MODE_REQUESTS ? IDLE_TIMEOUT_MS : STREAM_TIMEOUT_MS))
    conn_close(index);
}

static void every_second(u64 now) {
  static int seconds;
  isp_every_second();
  if (++seconds % 60 == 0)
    timezone_apply(); /* daylight saving time may have begun or ended */
  status_every_second(now);
  lan_update();
  mdns_every_second();
  onvif_every_second();

  u32 heartbeat = video_heartbeat;
  if (heartbeat && (int)((u32)now - heartbeat) > SENSOR_SILENCE_MS)
    fatal("video: no picture from the sensor for %d s", SENSOR_SILENCE_MS / 1000);

  for (int i = 0; i < MAX_CONNECTIONS; i++)
    if (connections[i])
      check_timeout(i, now);
}

/* ---- the loop ---- */

static void discard_packets(int fd) { /* what UDP players send us: reports about the reception */
  char packet[1500];
  while (recv(fd, packet, sizeof packet, MSG_DONTWAIT) > 0) {
  }
}

static int events_wanted(const struct conn *c) {
  int events = 0;
  if (c->out.len < UNSENT_MAX)
    events |= POLLIN;
  if (c->blocked)
    events |= POLLOUT;
  return events;
}

/* Waits for something to do, at most half a second, and reads all input. */
static void wait_and_read(int frames_fd, int mdns_fd, int onvif_fd) {
  enum { FRAMES, HTTP, RTSP, RTP, RTCP, MDNS, ONVIF, FIRST_CLIENT };
  struct pollfd fds[FIRST_CLIENT + MAX_CONNECTIONS] = {
    [FRAMES] = { frames_fd, POLLIN, 0 },
    [HTTP] = { http_fd, POLLIN, 0 },
    [RTSP] = { rtsp_fd, POLLIN, 0 },
    [RTP] = { rtp_fd, POLLIN | (udp_blocked ? POLLOUT : 0), 0 },
    [RTCP] = { rtcp_fd, POLLIN, 0 },
    [MDNS] = { mdns_fd, POLLIN, 0 },
    [ONVIF] = { onvif_fd, POLLIN, 0 },
  };
  for (int i = 0; i < MAX_CONNECTIONS; i++) {
    const struct conn *c = connections[i];
    fds[FIRST_CLIENT + i] =
        (struct pollfd){ c ? c->fd : -1, c ? events_wanted(c) : 0, 0 }; /* -1 is skipped */
  }
  if (poll(fds, FIRST_CLIENT + MAX_CONNECTIONS, 500) < 0) {
    if (errno != EINTR)
      fatal("poll: %s", strerror(errno));
    return;
  }

  udp_blocked = 0;
  if (fds[RTP].revents & POLLIN)
    discard_packets(rtp_fd);
  if (fds[RTCP].revents & POLLIN)
    discard_packets(rtcp_fd);
  if (fds[MDNS].revents)
    mdns_receive();
  if (fds[ONVIF].revents)
    onvif_receive();
  for (int i = 0; i < MAX_CONNECTIONS; i++)
    if (fds[FIRST_CLIENT + i].revents & (POLLIN | POLLERR | POLLHUP) && conn_read(connections[i]))
      conn_close(i);
  if (fds[FRAMES].revents)
    take_frames();
  if (fds[HTTP].revents)
    conn_accept(http_fd, 0);
  if (fds[RTSP].revents)
    conn_accept(rtsp_fd, 1);
}

static void send_to_all(void) {
  for (int i = 0; i < MAX_CONNECTIONS; i++)
    if (connections[i] && conn_send(connections[i]))
      conn_close(i);
}

void net_run(void) {
  int frames_fd = hub_init();
  int http_port = open_http();
  open_rtsp();
  open_udp();
  int mdns_fd = mdns_open(http_port, cfg.rtsp_port);
  int onvif_fd = onvif_open(http_port);
  video_start();
  audio_start();
  log_msg("fangd %s: web on port %d, rtsp on port %d%s", VERSION, http_port, cfg.rtsp_port,
          config_has_password() ? "" : ", NO password set");

  u64 last_second = 0;
  for (;;) {
    wait_and_read(frames_fd, mdns_fd, onvif_fd);
    u64 now = now_ms();
    *net_heartbeat = (u32)now;
    send_to_all();
    if (now - last_second >= 1000) {
      last_second = now;
      every_second(now);
    }
    mdns_run(now);
    restart_if_due(now);
  }
}
