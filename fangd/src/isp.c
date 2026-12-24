/* Everything around the picture that is not video: the settings of the image signal processor (ISP)
   in /proc/isp, night vision, the status light, and the clock drawn on the picture. */
#include "fangd.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static void write_number(const char *path, int value) {
  char text[16];
  snprintf(text, sizeof text, "%d", value);
  if (write_file(path, text))
    log_msg("isp: cannot write %s", path);
}

/* ---- pins ---- */

/* Three pins hang on the audio chip. */
enum { PIN_IR_LEDS = 0, PIN_UNUSED = 1, PIN_LIGHT_SENSOR = 2 };

enum { INPUT = 0, OUTPUT = 1 };

static void audio_pin_set(int pin, int direction, int value) {
  int fd = open("/dev/snx_aud_gpio", O_RDWR | O_CLOEXEC);
  if (fd < 0)
    return;
  u8 command[2] = { 0, pin | direction << 4 | value << 5 };
  /* length 1, as the vendor's tool does it: the driver takes two bytes all the same */
  if (write(fd, command, 1) < 0)
    log_msg("isp: audio gpio write failed");
  close(fd);
}

/* 1 bright, 0 dark, -1 unknown */
static int read_light_sensor(void) {
  int fd = open("/dev/snx_aud_gpio", O_RDWR | O_CLOEXEC);
  if (fd < 0)
    return -1;
  u8 pins = 0; /* one bit per pin */
  int got = read(fd, &pins, 1);
  close(fd);
  return got < 0 ? -1 : pins >> PIN_LIGHT_SENSOR & 1;
}

/* The filter in front of the sensor keeps infrared light out, for natural colors by day. */
static void set_ir_filter(int in_front) {
  int fd = open("/dev/sfgpio", O_RDWR | O_CLOEXEC);
  if (fd < 0)
    return;
  int pin_direction_value[3] = { 2, OUTPUT, in_front };
  if (ioctl(fd, 1, pin_direction_value))
    log_msg("isp: IR filter ioctl failed");
  close(fd);
}

/* ---- night vision ---- */

#define READINGS_TO_SWITCH 4 /* one per second, so a passing shadow changes nothing */

static int is_night = -1; /* -1 until known */
static int readings_against;

int isp_is_night(void) {
  return is_night == 1;
}

static void switch_to(int night) { /* the same order as the original fang-hacks script */
  if (night) {
    write_number("/proc/isp/filter/saturation", 0); /* infrared has no color */
    audio_pin_set(PIN_IR_LEDS, OUTPUT, 1);
    set_ir_filter(0);
  } else {
    set_ir_filter(1);
    audio_pin_set(PIN_IR_LEDS, OUTPUT, 0);
    write_number("/proc/isp/filter/saturation", cfg.saturation);
  }
  log_msg("switching to %s mode", night ? "night" : "day");
  is_night = night;
  readings_against = 0;
}

void isp_every_second(void) {
  if (cfg.night != NIGHT_AUTO) {
    int night = cfg.night == NIGHT_ON;
    if (night != is_night)
      switch_to(night);
    return;
  }

  int bright = read_light_sensor();
  if (bright < 0)
    return;
  int night = !bright;
  if (night == is_night) {
    readings_against = 0;
    return;
  }
  int first_reading = is_night < 0;
  if (first_reading || ++readings_against >= READINGS_TO_SWITCH)
    switch_to(night);
}

/* ---- time zone ---- */

void timezone_init(void) {
  setenv("TZ", cfg.timezone[0] ? cfg.timezone : "UTC0", 1);
  tzset();
}

/* The chip draws the time from the kernel's clock and the kernel's own time zone. musl's
   settimeofday() ignores the zone, hence the bare system call. It must be given a time too, or its
   first use shifts the clock. */
void timezone_apply(void) {
  static int applied, applied_minutes;
  time_t now = time(0);
  struct tm tm;
  localtime_r(&now, &tm);
  int minutes_west = (int)(-tm.tm_gmtoff / 60);
  if (applied && minutes_west == applied_minutes)
    return;
  struct timezone zone = { .tz_minuteswest = minutes_west };
  struct timeval time;
  gettimeofday(&time, 0);
  if (syscall(SYS_settimeofday, &time, &zone) == 0) {
    applied = 1;
    applied_minutes = minutes_west;
  }
}

/* ---- clock on the picture ---- */

/* The chip draws date and time itself. It wants a bitmap for each character it may need:
   up to 32 of 16x32 pixels, 1 bit per pixel, the leftmost one in bit 0. They are made here
   by enlarging a 5x7 font. The chip only writes dates with '/', so that character is drawn
   as a dash: 2026-12-24. */
#define GLYPH_COUNT 14
#define GLYPH_BYTES 64 /* 32 rows of 2 bytes */
#define FONT_BYTES  (32 * GLYPH_BYTES)
#define DOT_WIDTH   3 /* pixels per dot of the 5x7 font */
#define DOT_HEIGHT  4

static const char glyph_order[] = " 0123456789:/.";

/* clang-format off */
static const u8 small_font[GLYPH_COUNT][7] = {
  /* space */ { 0b00000, 0b00000, 0b00000, 0b00000, 0b00000, 0b00000, 0b00000 },
  /* 0 */     { 0b01110, 0b10001, 0b10011, 0b10101, 0b11001, 0b10001, 0b01110 },
  /* 1 */     { 0b00100, 0b01100, 0b00100, 0b00100, 0b00100, 0b00100, 0b01110 },
  /* 2 */     { 0b01110, 0b10001, 0b00001, 0b00010, 0b00100, 0b01000, 0b11111 },
  /* 3 */     { 0b11111, 0b00010, 0b00100, 0b00010, 0b00001, 0b10001, 0b01110 },
  /* 4 */     { 0b00010, 0b00110, 0b01010, 0b10010, 0b11111, 0b00010, 0b00010 },
  /* 5 */     { 0b11111, 0b10000, 0b11110, 0b00001, 0b00001, 0b10001, 0b01110 },
  /* 6 */     { 0b00110, 0b01000, 0b10000, 0b11110, 0b10001, 0b10001, 0b01110 },
  /* 7 */     { 0b11111, 0b00001, 0b00010, 0b00100, 0b01000, 0b01000, 0b01000 },
  /* 8 */     { 0b01110, 0b10001, 0b10001, 0b01110, 0b10001, 0b10001, 0b01110 },
  /* 9 */     { 0b01110, 0b10001, 0b10001, 0b01111, 0b00001, 0b00010, 0b01100 },
  /* : */     { 0b00000, 0b00100, 0b00100, 0b00000, 0b00100, 0b00100, 0b00000 },
  /* / */     { 0b00000, 0b00000, 0b00000, 0b11111, 0b00000, 0b00000, 0b00000 },
  /* . */     { 0b00000, 0b00000, 0b00000, 0b00000, 0b00000, 0b00100, 0b00100 },
};

/* clang-format on */

static void make_font(u8 font[FONT_BYTES]) {
  memset(font, 0, FONT_BYTES);
  for (int glyph = 0; glyph < GLYPH_COUNT; glyph++) {
    u8 *bitmap = font + glyph * GLYPH_BYTES + 2 * 2; /* two empty rows at the top */
    for (int y = 0; y < 7 * DOT_HEIGHT; y++) {
      for (int x = 0; x < 5 * DOT_WIDTH; x++) {
        int dot = small_font[glyph][y / DOT_HEIGHT] >> (4 - x / DOT_WIDTH) & 1;
        if (dot)
          bitmap[y * 2 + x / 8] |= 1 << (x % 8);
      }
    }
  }
}

static const char *overlay_path(int stream, const char *name) {
  static char path[64];
  snprintf(path, sizeof path, "/proc/isp/osd/%d/%s", stream, name);
  return path;
}

static void write_font(int stream, const u8 font[FONT_BYTES]) {
  int fd = open(overlay_path(stream, "font"), O_WRONLY | O_CLOEXEC);
  if (fd < 0 || write(fd, font, FONT_BYTES) != FONT_BYTES)
    log_msg("isp: clock font not accepted");
  if (fd >= 0)
    close(fd);
}

static void apply_clock(int on) {
  static int is_on;
  if (!on && !is_on)
    return;
  u8 font[FONT_BYTES];
  make_font(font);
  for (int stream = 0; stream < NUM_VIDEO_STREAMS; stream++) {
    if (on) {
      write_file(overlay_path(stream, "template"), glyph_order);
      write_font(stream, font);
      /* white digits, black edge, half-transparent black behind them */
      write_file(overlay_path(stream, "edg-color"), "0x0");
      write_file(overlay_path(stream, "edg-transparent"), "0xff");
      write_file(overlay_path(stream, "bgd-color"), "0x0");
      write_file(overlay_path(stream, "bgd-transparent"), "0x80");
      write_file(overlay_path(stream, "size"), "3");
    }
    write_number(overlay_path(stream, "timestamp"), on);
    write_number(overlay_path(stream, "enable"), on);
  }
  is_on = on;
}

/* ---- all of it ---- */

static void apply_lights(void) {
  write_file("/sys/class/gpio/gpio3/value", "0"); /* orange: the stock app leaves it on */
  write_file("/sys/class/gpio/gpio4/value", cfg.status_led ? "0" : "1"); /* blue: 0 is on */
}

void isp_apply(void) {
  write_number("/proc/isp/filter/brightness", cfg.brightness);
  write_number("/proc/isp/filter/contrast", cfg.contrast);
  write_number("/proc/isp/filter/sharpness", cfg.sharpness);
  if (!isp_is_night())
    write_number("/proc/isp/filter/saturation", cfg.saturation);
  write_number("/proc/isp/mirror-flip/mode", cfg.flip | cfg.mirror << 1);
  write_number("/proc/isp/ae/light-freqency-hz", cfg.mains_60hz ? 60 : 50); /* sic */
  apply_clock(cfg.clock);
  apply_lights();
  timezone_apply();
}

void isp_init(void) {
  audio_pin_set(PIN_UNUSED, OUTPUT, 0);
  audio_pin_set(PIN_LIGHT_SENSOR, INPUT, 0);
  isp_apply();
}
