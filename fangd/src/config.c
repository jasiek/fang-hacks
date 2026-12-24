/* One table drives parsing, validation, saving and what the web page shows. */
#include "fangd.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct config cfg;
static char cfg_path[200];

enum { T_INT, T_ENUM, T_STR };
enum { F_RESTART = 1, F_HIDDEN = 2 };
struct item {
  const char *key; int type; size_t off; int lo, hi, def, flags;
  const char *sdef; /* T_STR default, or T_ENUM names separated by '|' */
};
#define I(k, f, lo, hi, def, fl) { k, T_INT, offsetof(struct config, f), lo, hi, def, fl, 0 }
#define E(k, f, names, n, def, fl) { k, T_ENUM, offsetof(struct config, f), 0, n - 1, def, fl, names }
#define S(k, f, def, fl) { k, T_STR, offsetof(struct config, f), 0, sizeof ((struct config *)0)->f - 1, 0, fl, def }
static const struct item items[] = {
  S("device.name", name, "xiaofang", 0),
  S("device.tz", tz, "UTC0", F_RESTART),
  E("device.led", led, "off|on", 2, 1, 0),
  S("auth.user", user, "", F_HIDDEN),
  S("auth.ha1", ha1, "", F_HIDDEN),
  I("http.port", http_port, 1, 65535, 80, F_RESTART),
  I("rtsp.port", rtsp_port, 1, 65535, 554, F_RESTART),
  E("main.size", main_size, "1920x1080|960x540|480x270", 3, 0, F_RESTART),
  I("main.fps", main_fps, 1, 30, 25, 0),
  I("main.kbps", main_kbps, 200, 6000, 2000, 0),
  I("main.gop", main_gop, 1, 10, 2, 0),
  E("sub.codec", sub_codec, "h264|mjpeg", 2, SUB_H264, F_RESTART),
  E("sub.size", sub_size, "960x540|480x270", 2, 0, F_RESTART),
  I("sub.fps", sub_fps, 1, 30, 15, 0),
  I("sub.kbps", sub_kbps, 64, 2000, 500, 0),
  I("sub.quality", sub_quality, 10, 95, 60, 0),
  E("audio.enable", audio, "off|on", 2, 1, F_RESTART),
  I("audio.gain", audio_gain, 0, 100, 70, F_RESTART),
  I("audio.boost", audio_boost, 1, 8, 2, 0),
  I("image.brightness", brightness, 0, 127, 64, 0),
  I("image.contrast", contrast, 0, 64, 32, 0),
  I("image.saturation", saturation, 0, 255, 64, 0),
  I("image.sharpness", sharpness, 0, 6, 3, 0),
  E("image.mirror", mirror, "off|on", 2, 0, 0),
  E("image.flip", flip, "off|on", 2, 0, 0),
  E("image.antiflicker", hz, "50|60", 2, 0, 0),
  E("image.night", night, "auto|day|night", 3, NIGHT_AUTO, 0),
  E("image.clock", osd, "off|on", 2, 0, 0),
};
#define NITEMS (sizeof items / sizeof *items)

static int enum_find(const char *names, const char *v) {
  int n = strlen(v), i = 0;
  if (!n || strchr(v, '|')) return -1;
  for (const char *p = names; p; p = strchr(p, '|'), i++) {
    if (*p == '|') p++;
    if (!strncmp(p, v, n) && (p[n] == '|' || !p[n])) return i;
  }
  return -1;
}
static void enum_name(const char *names, int idx, char *out, int cap) {
  while (idx-- > 0 && names) { names = strchr(names, '|'); if (names) names++; }
  int i = 0;
  while (names && names[i] && names[i] != '|' && i < cap - 1) { out[i] = names[i]; i++; }
  out[i] = 0;
}

int config_set(struct config *c, const char *key, const char *val) {
  for (const struct item *it = items; it < items + NITEMS; it++) {
    if (strcmp(it->key, key)) continue;
    void *p = (char *)c + it->off;
    if (it->type == T_STR) {
      int n = strlen(val);
      if (n > it->hi) return -2;
      for (int i = 0; i < n; i++) if ((u8)val[i] < 32 || val[i] == 127) return -2;
      if (strcmp(p, val)) { strcpy(p, val); return !!(it->flags & F_RESTART); }
      return 0;
    }
    int v;
    if (it->type == T_ENUM) { if ((v = enum_find(it->sdef, val)) < 0) return -2; }
    else {
      char *end; errno = 0;
      long l = strtol(val, &end, 10);
      if (end == val || *end || errno || l < it->lo || l > it->hi) return -2;
      v = l;
    }
    if (*(int *)p == v) return 0;
    *(int *)p = v;
    return !!(it->flags & F_RESTART);
  }
  return -1;
}

void config_load(const char *path) {
  snprintf(cfg_path, sizeof cfg_path, "%s", path);
  for (const struct item *it = items; it < items + NITEMS; it++) {
    void *p = (char *)&cfg + it->off;
    if (it->type == T_STR) strcpy(p, it->sdef); else *(int *)p = it->def;
  }
  FILE *f = fopen(path, "re");
  if (!f) { logf_("config: %s: %s, using defaults", path, strerror(errno)); return; }
  char line[256];
  while (fgets(line, sizeof line, f)) {
    line[strcspn(line, "\r\n")] = 0;
    char *eq = strchr(line, '=');
    if (line[0] == '#' || !eq) continue;
    *eq = 0;
    if (config_set(&cfg, line, eq + 1) < 0) logf_("config: ignoring bad line for '%s'", line);
  }
  fclose(f);
}

/* Written beside the old file and renamed over it, so power loss leaves one or the other. */
int config_save(const struct config *c) {
  char tmp[210];
  snprintf(tmp, sizeof tmp, "%s.new", cfg_path);
  int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) { logf_("config: %s: %s", tmp, strerror(errno)); return -1; }
  struct sb b = { 0 };
  sb_fmt(&b, "# fangd settings. Edited by the web page; safe to edit by hand while fangd is stopped.\n");
  for (const struct item *it = items; it < items + NITEMS; it++) {
    const void *p = (const char *)c + it->off; char name[32];
    if (it->type == T_STR) sb_fmt(&b, "%s=%s\n", it->key, (const char *)p);
    else if (it->type == T_INT) sb_fmt(&b, "%s=%d\n", it->key, *(const int *)p);
    else { enum_name(it->sdef, *(const int *)p, name, sizeof name); sb_fmt(&b, "%s=%s\n", it->key, name); }
  }
  int ok = write(fd, b.p, b.len) == b.len && fsync(fd) == 0;
  if (close(fd)) ok = 0;
  free(b.p);
  if (!ok || rename(tmp, cfg_path)) { logf_("config: save failed: %s", strerror(errno)); unlink(tmp); return -1; }
  return 0;
}

void config_json(struct sb *b) {
  int first = 1;
  sb_fmt(b, "{");
  for (const struct item *it = items; it < items + NITEMS; it++) {
    if (it->flags & F_HIDDEN) continue;
    void *p = (char *)&cfg + it->off; char name[32];
    sb_fmt(b, "%s\"%s\":{\"restart\":%d,", first ? "" : ",", it->key, it->flags & F_RESTART);
    first = 0;
    if (it->type == T_STR) { sb_fmt(b, "\"value\":"); sb_json(b, p); sb_fmt(b, ",\"max\":%d}", it->hi); }
    else if (it->type == T_INT) sb_fmt(b, "\"value\":%d,\"min\":%d,\"max\":%d,\"def\":%d}", *(int *)p, it->lo, it->hi, it->def);
    else { enum_name(it->sdef, *(int *)p, name, sizeof name); sb_fmt(b, "\"value\":\"%s\",\"options\":\"%s\"}", name, it->sdef); }
  }
  sb_fmt(b, "}");
}

int config_auth_on(void) { return cfg.user[0] && strlen(cfg.ha1) == 32; }
