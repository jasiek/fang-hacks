/* Image controls in /proc/isp, the day/night switch and the status light. */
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

static int night = -1, votes;

static void proc_int(const char *path, int v) {
  char s[16]; snprintf(s, sizeof s, "%d", v);
  if (write_file(path, s)) logf_("isp: cannot write %s", path);
}

/* Pins on the audio codec: one command byte after a zero byte; reading returns all pins as a bitmask. */
enum { AUD_IR_LED = 0, AUD_UNUSED = 1, AUD_LIGHT = 2 };
static void aud_gpio(int pin, int output, int value) {
  int fd = open("/dev/snx_aud_gpio", O_RDWR | O_CLOEXEC);
  if (fd < 0) return;
  u8 cmd[2] = { 0, pin | output << 4 | (output && value) << 5 };
  if (write(fd, cmd, 1) < 0) logf_("isp: audio gpio write failed"); /* length 1, as the vendor tool: the driver takes two bytes */
  close(fd);
}
static int light_sensor(void) { /* 1 bright, 0 dark, -1 unknown */
  int fd = open("/dev/snx_aud_gpio", O_RDWR | O_CLOEXEC);
  if (fd < 0) return -1;
  u8 v = 0; int r = read(fd, &v, 1);
  close(fd);
  return r < 0 ? -1 : v >> AUD_LIGHT & 1;
}
static void ircut(int value) {
  int fd = open("/dev/sfgpio", O_RDWR | O_CLOEXEC);
  if (fd < 0) return;
  int arg[3] = { 2, 1, value }; /* pin, output, level */
  if (ioctl(fd, 1, arg)) logf_("isp: IR filter ioctl failed");
  close(fd);
}

static void go(int to_night) { /* same order as the stock fang-hacks script */
  if (to_night) {
    proc_int("/proc/isp/filter/saturation", 0);
    aud_gpio(AUD_IR_LED, 1, 1);
    ircut(0);
  } else {
    ircut(1);
    aud_gpio(AUD_IR_LED, 1, 0);
    proc_int("/proc/isp/filter/saturation", cfg.saturation);
  }
  if (night != to_night) logf_("switching to %s mode", to_night ? "night" : "day");
  night = to_night; votes = 0;
}
int isp_is_night(void) { return night == 1; }

void isp_tick(void) {
  int want = cfg.night == NIGHT_ON ? 1 : cfg.night == NIGHT_DAY ? 0 : -1;
  if (want < 0) {
    int l = light_sensor();
    if (l < 0) return;
    want = !l;
    if (night >= 0 && want != night && ++votes < 4) return; /* a passing shadow does not flip it */
    if (want == night) votes = 0;
  }
  if (want != night) go(want);
}

void tz_init(void) {
  setenv("TZ", cfg.tz[0] ? cfg.tz : "UTC0", 1);
  tzset();
}
/* The chip draws the time from the kernel clock and the kernel's own time zone. musl's settimeofday() drops the
   zone, hence the bare system call. Its time argument must not be null: then the first call shifts the clock. */
void tz_apply(void) {
  time_t t = time(0);
  struct tm tm; localtime_r(&t, &tm);
  struct timezone z = { .tz_minuteswest = (int)(-tm.tm_gmtoff / 60) };
  static int last = 1 << 20;
  if (z.tz_minuteswest == last) return;
  struct timeval tv; gettimeofday(&tv, 0);
  if (!syscall(SYS_settimeofday, &tv, &z)) last = z.tz_minuteswest;
}

/* The chip draws date and time itself, given a bitmap for each character of the template: up to 32 of 16x32
   pixels, leftmost pixel in bit 0. Built from a 5x7 font, each dot 3x4 pixels. The chip only writes dates with
   '/', so that glyph is drawn as a dash: 2026-12-24. */
static void clock_overlay(int on) {
  static const char tmpl[] = " 0123456789:/.";
  static const u8 dots[14][7] = { /* leftmost dot in bit 4 */
    { 0 }, { 14, 17, 19, 21, 25, 17, 14 }, { 4, 12, 4, 4, 4, 4, 14 }, { 14, 17, 1, 2, 4, 8, 31 }, { 31, 2, 4, 2, 1, 17, 14 },
    { 2, 6, 10, 18, 31, 2, 2 }, { 31, 16, 30, 1, 1, 17, 14 }, { 6, 8, 16, 30, 17, 17, 14 }, { 31, 1, 2, 4, 8, 8, 8 },
    { 14, 17, 17, 14, 17, 17, 14 }, { 14, 17, 17, 15, 1, 2, 12 }, { 0, 4, 4, 0, 4, 4, 0 }, { 0, 0, 0, 31, 0, 0, 0 }, { 0, 0, 0, 0, 0, 4, 4 } };
  static int drawn;
  char p[64];
  if (!on && !drawn) return;
  u8 font[2048] = { 0 };
  for (int g = 0; g < 14; g++)
    for (int y = 0; y < 28; y++)
      for (int x = 0; x < 15; x++)
        if (dots[g][y / 4] >> (4 - x / 3) & 1) font[g * 64 + (y + 2) * 2 + x / 8] |= 1 << (x & 7);
  for (int i = 0; i < 2; i++) {
#define OSD(name) (snprintf(p, sizeof p, "/proc/isp/osd/%d/" name, i), p)
    if (on) {
      write_file(OSD("template"), tmpl);
      int fd = open(OSD("font"), O_WRONLY | O_CLOEXEC);
      if (fd < 0 || write(fd, font, sizeof font) != sizeof font) logf_("isp: clock font not accepted");
      if (fd >= 0) close(fd);
      write_file(OSD("edg-color"), "0x0"); write_file(OSD("edg-transparent"), "0xff");
      write_file(OSD("bgd-color"), "0x0"); write_file(OSD("bgd-transparent"), "0x80");
      write_file(OSD("size"), "3");
    }
    proc_int(OSD("timestamp"), on);
    proc_int(OSD("enable"), on);
#undef OSD
  }
  drawn = on;
}

void isp_apply(void) {
  proc_int("/proc/isp/filter/brightness", cfg.brightness);
  proc_int("/proc/isp/filter/contrast", cfg.contrast);
  proc_int("/proc/isp/filter/sharpness", cfg.sharpness);
  if (night != 1) proc_int("/proc/isp/filter/saturation", cfg.saturation);
  proc_int("/proc/isp/mirror-flip/mode", cfg.flip | cfg.mirror << 1);
  proc_int("/proc/isp/ae/light-freqency-hz", cfg.hz ? 60 : 50);
  clock_overlay(cfg.osd);
  write_file("/sys/class/gpio/gpio3/value", "0");                /* orange: left on by the stock app */
  write_file("/sys/class/gpio/gpio4/value", cfg.led ? "0" : "1"); /* blue, active low */
  tz_apply();
}
void isp_init(void) {
  aud_gpio(AUD_UNUSED, 1, 0);
  aud_gpio(AUD_LIGHT, 0, 0);
  isp_apply();
}
