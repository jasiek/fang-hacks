/* The web server: the page, the JSON interface behind it, snapshots and streams. */
#include "conn.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ---- replies ---- */

static const char *status_text(int code) {
  switch (code) {
  case 200:
    return "OK";
  case 400:
    return "Bad Request";
  case 401:
    return "Unauthorized";
  case 403:
    return "Forbidden";
  case 404:
    return "Not Found";
  case 409:
    return "Conflict";
  case 503:
    return "Service Unavailable";
  default:
    return "Internal Server Error";
  }
}

/* headers: complete lines to add, or null */
void http_reply(struct conn *c, int code, const char *type, const char *headers, const void *body,
                int len) {
  strbuf_printf(&c->out,
                "HTTP/1.1 %d %s\r\n"
                "Content-Type: %s\r\n"
                "Content-Length: %d\r\n"
                "Cache-Control: no-store\r\n"
                "X-Content-Type-Options: nosniff\r\n"
                "%s\r\n",
                code, status_text(code), type, len, headers ? headers : "");
  strbuf_add(&c->out, body, len);
}

void http_text(struct conn *c, int code, const char *text) {
  http_reply(c, code, "text/plain; charset=utf-8", 0, text, strlen(text));
}

static void reply_json(struct conn *c, void (*write_json)(struct strbuf *)) {
  struct strbuf json = { 0 };
  write_json(&json);
  http_reply(c, 200, "application/json", 0, json.data, json.len);
  free(json.data);
}

/* ---- GET ---- */

static void get_page(struct conn *c, char *body) {
  (void)body;
  static const char headers[] =
      "Content-Encoding: gzip\r\n"
      "X-Frame-Options: DENY\r\n"
      "Content-Security-Policy: default-src 'self'; connect-src 'self' data:; "
      "script-src 'unsafe-inline'; style-src 'unsafe-inline'; img-src 'self' data: blob:; "
      "media-src blob:\r\n";
  http_reply(c, 200, "text/html; charset=utf-8", headers, web_index_gz, web_index_gz_len);
}

static void get_status(struct conn *c, char *body) {
  (void)body;
  reply_json(c, status_json);
}

static void get_config(struct conn *c, char *body) {
  (void)body;
  reply_json(c, config_json);
}

static void get_wifi(struct conn *c, char *body) {
  (void)body;
  reply_json(c, wifi_json);
}

static void get_log(struct conn *c, char *body) {
  (void)body;
  const int cap = 16 * 1024;
  char *text = malloc(cap);
  int len = text && log_path ? read_file_end(log_path, text, cap) : 0;
  http_reply(c, 200, "text/plain; charset=utf-8", 0, len > 0 ? text : "", len > 0 ? len : 0);
  free(text);
}

static void get_snapshot(struct conn *c, char *body) {
  (void)body;
  c->mode = MODE_SNAPSHOT; /* net.c replies when the picture is there */
  hub_need_snapshot = 1;
}

/* A stream has no end and no length. The connection is closed after it. */
static void start_stream(struct conn *c, enum mode mode, int stream, const char *type) {
  strbuf_printf(&c->out,
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: %s\r\n"
                "Cache-Control: no-store\r\n"
                "Connection: close\r\n"
                "X-Accel-Buffering: no\r\n"
                "\r\n",
                type);
  c->mode = mode;
  c->video_stream = stream;
  c->wait_for_key = 1;
  c->closing = 0;
  if (stream < NUM_VIDEO_STREAMS)
    hub_need_key[stream] = 1;
  conn_count_viewers();
}

static void get_main_mp4(struct conn *c, char *body) {
  (void)body;
  start_stream(c, MODE_MP4, STREAM_MAIN, "video/mp4");
}

static void get_sub_mp4(struct conn *c, char *body) {
  (void)body;
  if (cfg.sub_codec == SUB_H264)
    start_stream(c, MODE_MP4, STREAM_SUB, "video/mp4");
  else
    http_text(c, 404, "not found");
}

static void get_sub_mjpeg(struct conn *c, char *body) {
  (void)body;
  if (cfg.sub_codec == SUB_MJPEG)
    start_stream(c, MODE_MJPEG, STREAM_SUB, "multipart/x-mixed-replace; boundary=frame");
  else
    http_text(c, 404, "not found");
}

static void get_audio(struct conn *c, char *body) {
  (void)body;
  if (audio_available)
    start_stream(c, MODE_AUDIO, STREAM_AUDIO, "audio/x-alaw-basic");
  else
    http_text(c, 404, "not found");
}

/* ---- POST ---- */

enum { FORM_OK, FORM_MISSING, FORM_INVALID };

/* Copies one decoded value out of a form: key=value&key=value */
static int form_value(const char *form, const char *key, char *out, int cap) {
  int key_len = strlen(key);
  out[0] = 0;
  for (const char *field = form; field; field = strchr(field, '&')) {
    if (*field == '&')
      field++;
    if (strncmp(field, key, key_len) || field[key_len] != '=')
      continue;
    const char *value = field + key_len + 1;
    int len = strcspn(value, "&");
    if (len >= cap)
      return FORM_INVALID;
    memcpy(out, value, len);
    out[len] = 0;
    return url_decode(out) ? FORM_INVALID : FORM_OK;
  }
  return FORM_MISSING;
}

/* Until the restart, the file is ahead of cfg. Saving cfg again now would undo the last change. */
static int refuse_while_restarting(struct conn *c) {
  if (!net_is_restarting())
    return 0;
  http_text(c, 409, "restarting, try again in a moment");
  return 1;
}

static int save_settings(struct conn *c, const struct config *next) {
  if (config_save(next) == 0)
    return 1;
  http_text(c, 500, "could not write the settings to the card");
  return 0;
}

/* Applies one "key=value" to the settings. Returns a CONFIG_ code, or replies and returns -1. */
static int apply_field(struct conn *c, struct config *next, char *field) {
  char *value = strchr(field, '=');
  if (!value) {
    http_text(c, 400, "bad form");
    return -1;
  }
  *value++ = 0;
  if (url_decode(field) || url_decode(value)) {
    http_text(c, 400, "bad encoding");
    return -1;
  }
  int is_login = !strncmp(field, "auth.", 5); /* only by /api/password */
  int result = is_login ? CONFIG_UNKNOWN_KEY : config_set(next, field, value);
  if (result >= 0)
    return result;
  char message[160];
  snprintf(message, sizeof message,
           result == CONFIG_UNKNOWN_KEY ? "unknown setting: %.60s" : "value not accepted for %.60s",
           field);
  http_text(c, 400, message);
  return -1;
}

static void post_config(struct conn *c, char *body) {
  if (refuse_while_restarting(c))
    return;
  struct config next = cfg; /* all or nothing */
  int needs_restart = 0;
  char *rest;
  for (char *field = strtok_r(body, "&", &rest); field; field = strtok_r(0, "&", &rest)) {
    int result = apply_field(c, &next, field);
    if (result < 0)
      return;
    if (result == CONFIG_NEEDS_RESTART)
      needs_restart = 1;
  }
  if (next.http_port == next.rtsp_port) {
    http_text(c, 400, "the two ports must differ");
    return;
  }
  if (!save_settings(c, &next))
    return;
  if (needs_restart) {
    net_restart_soon(); /* the new process reads them; until then the streams keep the old ones */
  } else {
    cfg = next;
    isp_apply();
  }
  const char *reply = needs_restart ? "{\"restart\":1}" : "{\"restart\":0}";
  http_reply(c, 200, "application/json", 0, reply, strlen(reply));
}

static void post_password(struct conn *c, char *body) {
  char user[256], password[256];
  struct config next = cfg;
  if (form_value(body, "user", user, sizeof user) != FORM_OK || !user[0] ||
      strlen(user) >= sizeof next.user || strpbrk(user, ":\"\\")) {
    http_text(c, 400, "user name: 1 to 31 characters, without : \" or \\");
    return;
  }
  if (form_value(body, "password", password, sizeof password) != FORM_OK || strlen(password) < 8 ||
      strlen(password) > 63) {
    http_text(c, 400, "password: 8 to 63 characters");
    return;
  }
  if (refuse_while_restarting(c))
    return;
  strcpy(next.user, user);
  md5_hex_printf(next.password_hash, "%s:%s:%s", user, AUTH_REALM, password);
  memset(password, 0, sizeof password);
  if (!save_settings(c, &next))
    return;
  cfg = next;
  log_msg("password changed from %s", c->ip);
  http_text(c, 200, "ok");
}

static void post_wifi(struct conn *c, char *body) {
  char ssid[256], password[256];
  int has_ssid = form_value(body, "ssid", ssid, sizeof ssid) == FORM_OK;
  int password_ok = form_value(body, "password", password, sizeof password) != FORM_INVALID;
  int result = has_ssid && password_ok ? wifi_start_join(ssid, password) : WIFI_BAD_INPUT;
  memset(password, 0, sizeof password);
  if (result == WIFI_BAD_INPUT)
    http_text(c, 400,
              "network name: 1 to 32 characters; password: 8 to 63, or empty for an open network");
  else if (result == WIFI_BUSY)
    http_text(c, 409, "still busy with the last request");
  else
    http_text(c, 200, "connecting");
}

static void post_wifi_scan(struct conn *c, char *body) {
  (void)body;
  if (wifi_start_scan() == WIFI_STARTED)
    http_text(c, 200, "scanning");
  else
    http_text(c, 409, "still busy with the last request");
}

static void post_restart(struct conn *c, char *body) {
  (void)body;
  http_text(c, 200, "restarting");
  net_restart_soon();
}

static void post_reboot(struct conn *c, char *body) {
  (void)body;
  http_text(c, 200, "rebooting");
  net_reboot_soon();
}

/* ---- finding the right one ---- */

static const struct route {
  const char *method, *path;
  void (*handler)(struct conn *c, char *body);
} routes[] = {
  { "GET", "/", get_page },
  { "GET", "/api/status", get_status },
  { "GET", "/api/config", get_config },
  { "GET", "/api/wifi", get_wifi },
  { "GET", "/api/log", get_log },
  { "GET", "/snapshot.jpg", get_snapshot },
  { "GET", "/stream/main.mp4", get_main_mp4 },
  { "GET", "/stream/sub.mp4", get_sub_mp4 },
  { "GET", "/stream/sub.mjpg", get_sub_mjpeg },
  { "GET", "/stream/audio.alaw", get_audio },
  { "POST", "/api/config", post_config },
  { "POST", "/api/password", post_password },
  { "POST", "/api/wifi", post_wifi },
  { "POST", "/api/wifi/scan", post_wifi_scan },
  { "POST", "/api/restart", post_restart },
  { "POST", "/api/reboot", post_reboot },
};

#define NUM_ROUTES (sizeof routes / sizeof *routes)

static void reply_login_required(struct conn *c) {
  static const char text[] = "password required\n";
  struct strbuf headers = { 0 };
  auth_challenge(&headers, ", qop=\"auth\"");
  http_reply(c, 401, "text/plain", headers.data, text, strlen(text));
  free(headers.data);
}

static void reject(struct conn *c, const char *text) {
  http_text(c, 400, text);
  c->closing = 1;
}

void http_request(struct conn *c, const char *request, char *body) {
  char method[8], target[256], value[600];
  if (sscanf(request, "%7s %255s", method, target) != 2 || target[0] != '/') {
    reject(c, "bad request");
    return;
  }
  int is_post = !strcmp(method, "POST");
  if (!is_post && strcmp(method, "GET")) {
    reject(c, "method not supported");
    return;
  }
  if (find_header(request, "Connection", value, sizeof value) && !strcasecmp(value, "close"))
    c->closing = 1;

  int logged_in =
      auth_ok(find_header(request, "Authorization", value, sizeof value), method, target);
  if (is_post && !strcmp(target, "/onvif/device_service")) { /* these have a login of their own */
    onvif_request(c, "device", body, logged_in);
    return;
  }
  if (is_post && !strcmp(target, "/onvif/media_service")) {
    onvif_request(c, "media", body, logged_in);
    return;
  }
  if (!logged_in) {
    reply_login_required(c);
    return;
  }
  /* A page on another site can make a browser send a POST here, but not with a
     header of its own. */
  if (is_post && !find_header(request, "X-Fangd", value, sizeof value)) {
    http_text(c, 403, "missing X-Fangd header");
    return;
  }

  target[strcspn(target, "?")] = 0;
  for (const struct route *r = routes; r < routes + NUM_ROUTES; r++) {
    if (!strcmp(r->method, method) && !strcmp(r->path, target)) {
      r->handler(c, body);
      return;
    }
  }
  http_text(c, 404, "not found");
}
