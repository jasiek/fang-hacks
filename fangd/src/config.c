/* The settings. One table drives reading, checking, saving, and what the web page shows. */
#include "fangd.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct config cfg;
static char config_path[200];

enum type { TYPE_NUMBER, TYPE_CHOICE, TYPE_TEXT };

enum {
  LIVE = 0,
  RESTART = 1,
  HIDDEN = 2
}; /* flags: when a change takes effect; not shown on the page */

struct setting {
  const char *key;
  enum type type;
  size_t offset; /* of the field in struct config: an int, or a char array for TYPE_TEXT */
  int min, max;  /* TYPE_TEXT: max is the longest length */
  int def;       /* default number, or index of the default choice */
  int flags;
  const char *text; /* TYPE_CHOICE: the names, separated by |. TYPE_TEXT: the default */
};

#define NUMBER(key, field, min, max, def, flags)                                                   \
  { key, TYPE_NUMBER, offsetof(struct config, field), min, max, def, flags, 0 }
#define CHOICE(key, field, names, count, def, flags)                                               \
  { key, TYPE_CHOICE, offsetof(struct config, field), 0, (count)-1, def, flags, names }
#define TEXT(key, field, def, flags)                                                               \
  { key, TYPE_TEXT, offsetof(struct config, field), 0, sizeof cfg.field - 1, 0, flags, def }

/* clang-format off */
static const struct setting settings[] = {
  /*     key                 field              range or choices                     default      */
  TEXT(  "device.name",      name,                                                  "xiaofang", LIVE),
  TEXT(  "device.tz",        timezone,                                              "UTC0",     RESTART),
  CHOICE("device.led",       status_led,        "off|on", 2,                        1,          LIVE),
  TEXT(  "auth.user",        user,                                                  "",         HIDDEN),
  TEXT(  "auth.ha1",         password_hash,                                         "",         HIDDEN),
  NUMBER("http.port",        http_port,         1, 65535,                           80,         RESTART),
  NUMBER("rtsp.port",        rtsp_port,         1, 65535,                           554,        RESTART),
  CHOICE("main.size",        main_size,         "1920x1080|960x540|480x270", 3,     0,          RESTART),
  NUMBER("main.fps",         main_fps,          1, 30,                              25,         LIVE),
  NUMBER("main.kbps",        main_kbps,         200, 6000,                          2000,       LIVE),
  NUMBER("main.gop",         main_key_interval, 1, 10,                              2,          LIVE),
  CHOICE("sub.codec",        sub_codec,         "h264|mjpeg", 2,                    SUB_H264,   RESTART),
  CHOICE("sub.size",         sub_size,          "960x540|480x270", 2,               0,          RESTART),
  NUMBER("sub.fps",          sub_fps,           1, 30,                              15,         LIVE),
  NUMBER("sub.kbps",         sub_kbps,          64, 2000,                           500,        LIVE),
  NUMBER("sub.quality",      sub_jpeg_quality,  10, 95,                             60,         LIVE),
  CHOICE("audio.enable",     audio,             "off|on", 2,                        1,          RESTART),
  NUMBER("audio.gain",       audio_gain,        0, 100,                             70,         RESTART),
  NUMBER("audio.boost",      audio_boost,       1, 8,                               2,          LIVE),
  NUMBER("image.brightness", brightness,        0, 127,                             64,         LIVE),
  NUMBER("image.contrast",   contrast,          0, 64,                              32,         LIVE),
  NUMBER("image.saturation", saturation,        0, 255,                             64,         LIVE),
  NUMBER("image.sharpness",  sharpness,         0, 6,                               3,          LIVE),
  CHOICE("image.mirror",     mirror,            "off|on", 2,                        0,          LIVE),
  CHOICE("image.flip",       flip,              "off|on", 2,                        0,          LIVE),
  CHOICE("image.antiflicker", mains_60hz,       "50|60", 2,                         0,          LIVE),
  CHOICE("image.night",      night,             "auto|day|night", 3,                NIGHT_AUTO, LIVE),
  CHOICE("image.clock",      clock,             "off|on", 2,                        0,          LIVE),
};
/* clang-format on */
#define NUM_SETTINGS (sizeof settings / sizeof *settings)

static char *text_field(struct config *c, const struct setting *s) {
  return (char *)c + s->offset;
}

static int *number_field(struct config *c, const struct setting *s) {
  return (int *)((char *)c + s->offset);
}

/* ---- choices: "off|on" ---- */

static int choice_index(const char *names, const char *wanted) {
  int len = strlen(wanted), index = 0;
  if (!len || strchr(wanted, '|'))
    return -1;
  for (const char *name = names; name; index++) {
    if (!strncmp(name, wanted, len) && (name[len] == '|' || !name[len]))
      return index;
    name = strchr(name, '|');
    if (name)
      name++;
  }
  return -1;
}

static void choice_name(const struct setting *s, int index, char *out, int cap) {
  const char *name = s->text;
  while (index-- > 0 && strchr(name, '|'))
    name = strchr(name, '|') + 1;
  snprintf(out, cap, "%.*s", (int)strcspn(name, "|"), name);
}

/* ---- changing a value ---- */

static int parse_number(const struct setting *s, const char *value, int *out) {
  char *end;
  errno = 0;
  long number = strtol(value, &end, 10);
  if (end == value || *end || errno || number < s->min || number > s->max)
    return -1;
  *out = number;
  return 0;
}

static int set_text(struct config *c, const struct setting *s, const char *value) {
  char *field = text_field(c, s);
  if ((int)strlen(value) > s->max)
    return CONFIG_BAD_VALUE;
  for (const char *p = value; *p; p++)
    if ((u8)*p < 32 || *p == 127) /* a line break would become a line of its own in the file */
      return CONFIG_BAD_VALUE;
  if (!strcmp(field, value))
    return CONFIG_OK;
  strcpy(field, value);
  return s->flags & RESTART ? CONFIG_NEEDS_RESTART : CONFIG_OK;
}

static int set_number(struct config *c, const struct setting *s, const char *value) {
  int number;
  if (s->type == TYPE_CHOICE)
    number = choice_index(s->text, value);
  else if (parse_number(s, value, &number))
    return CONFIG_BAD_VALUE;
  if (number < 0)
    return CONFIG_BAD_VALUE;
  int *field = number_field(c, s);
  if (*field == number)
    return CONFIG_OK;
  *field = number;
  return s->flags & RESTART ? CONFIG_NEEDS_RESTART : CONFIG_OK;
}

int config_set(struct config *c, const char *key, const char *value) {
  for (const struct setting *s = settings; s < settings + NUM_SETTINGS; s++)
    if (!strcmp(s->key, key))
      return s->type == TYPE_TEXT ? set_text(c, s, value) : set_number(c, s, value);
  return CONFIG_UNKNOWN_KEY;
}

/* ---- the file ---- */

static void set_defaults(struct config *c) {
  for (const struct setting *s = settings; s < settings + NUM_SETTINGS; s++) {
    if (s->type == TYPE_TEXT)
      strcpy(text_field(c, s), s->text);
    else
      *number_field(c, s) = s->def;
  }
}

void config_load(const char *path) {
  snprintf(config_path, sizeof config_path, "%s", path);
  set_defaults(&cfg);
  FILE *f = fopen(path, "re");
  if (!f) {
    log_msg("config: %s: %s, using defaults", path, strerror(errno));
    return;
  }
  char line[256];
  while (fgets(line, sizeof line, f)) {
    line[strcspn(line, "\r\n")] = 0;
    char *equals = strchr(line, '=');
    if (line[0] == '#' || !equals)
      continue;
    *equals = 0;
    if (config_set(&cfg, line, equals + 1) < 0)
      log_msg("config: ignoring bad line for '%s'", line);
  }
  fclose(f);
}

/* Written beside the old file and renamed over it, so power loss leaves one or the other. */
int config_save(const struct config *c) {
  struct config copy = *c;
  struct strbuf text = { 0 };
  strbuf_printf(&text, "# fangd settings. Edited by the web page; safe to edit by hand while fangd "
                       "is stopped.\n");
  for (const struct setting *s = settings; s < settings + NUM_SETTINGS; s++) {
    char name[32];
    if (s->type == TYPE_TEXT) {
      strbuf_printf(&text, "%s=%s\n", s->key, text_field(&copy, s));
    } else if (s->type == TYPE_NUMBER) {
      strbuf_printf(&text, "%s=%d\n", s->key, *number_field(&copy, s));
    } else {
      choice_name(s, *number_field(&copy, s), name, sizeof name);
      strbuf_printf(&text, "%s=%s\n", s->key, name);
    }
  }

  char temporary[210];
  snprintf(temporary, sizeof temporary, "%s.new", config_path);
  int fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  int ok = fd >= 0 && write(fd, text.data, text.len) == text.len && fsync(fd) == 0;
  if (fd >= 0 && close(fd))
    ok = 0;
  if (ok && rename(temporary, config_path))
    ok = 0;
  if (!ok) {
    log_msg("config: could not save %s: %s", config_path, strerror(errno));
    unlink(temporary);
  }
  free(text.data);
  return ok ? 0 : -1;
}

/* ---- for the web page ---- */

void config_json(struct strbuf *b) {
  const char *separator = "{";
  for (const struct setting *s = settings; s < settings + NUM_SETTINGS; s++) {
    if (s->flags & HIDDEN)
      continue;
    strbuf_printf(b, "%s\"%s\":{\"restart\":%d,\"value\":", separator, s->key, s->flags & RESTART);
    separator = ",";
    if (s->type == TYPE_TEXT) {
      strbuf_json(b, text_field(&cfg, s));
      strbuf_printf(b, ",\"max\":%d}", s->max);
    } else if (s->type == TYPE_NUMBER) {
      strbuf_printf(b, "%d,\"min\":%d,\"max\":%d,\"def\":%d}", *number_field(&cfg, s), s->min,
                    s->max, s->def);
    } else {
      char name[32];
      choice_name(s, *number_field(&cfg, s), name, sizeof name);
      strbuf_printf(b, "\"%s\",\"options\":\"%s\"}", name, s->text);
    }
  }
  strbuf_printf(b, "}");
}

int config_has_password(void) {
  return cfg.user[0] && strlen(cfg.password_hash) == 32;
}
