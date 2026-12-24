/* Logging, clocks, files and strings. */
#include "fangd.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LOG_MAX (128 * 1024) /* the log lives in RAM: start over rather than grow */

const char *log_path;

/* ---- log ---- */

static int log_open(void) {
  if (!log_path)
    return STDERR_FILENO;
  struct stat st;
  int too_big = stat(log_path, &st) == 0 && st.st_size > LOG_MAX;
  return open(log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | (too_big ? O_TRUNC : 0), 0600);
}

static void log_va(const char *fmt, va_list args) {
  char line[512];
  time_t now = time(0);
  struct tm tm;
  localtime_r(&now, &tm);
  int len = strftime(line, sizeof line, "%Y-%m-%d %H:%M:%S ", &tm);
  int room = sizeof line - len - 1; /* one byte stays free for the newline */
  int text_len = vsnprintf(line + len, room, fmt, args);
  len += text_len < room ? text_len : room - 1;
  line[len++] = '\n';

  int fd = log_open();
  if (fd < 0)
    return;
  if (write(fd, line, len) < 0) {
    /* nowhere left to report it */
  }
  if (fd != STDERR_FILENO)
    close(fd);
}

void log_msg(const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  log_va(fmt, args);
  va_end(args);
}

void fatal(const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  log_va(fmt, args);
  va_end(args);
  _exit(1);
}

/* ---- clocks ---- */

static struct timespec since_boot(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t;
}

u64 now_ms(void) {
  struct timespec t = since_boot();
  return (u64)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

u32 now_90k(void) {
  struct timespec t = since_boot();
  return (u32)t.tv_sec * 90000u + (u32)(t.tv_nsec / 1000) * 9 / 100;
}

u32 now_8k(void) {
  struct timespec t = since_boot();
  return (u32)t.tv_sec * 8000u + (u32)(t.tv_nsec / 125000);
}

/* ---- data ---- */

void random_bytes(void *out, int count) {
  int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  if (fd < 0 || read(fd, out, count) != count)
    fatal("/dev/urandom: %s", strerror(errno));
  close(fd);
}

int base64(const u8 *in, int len, char *out) {
  static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  char *start = out;
  for (int i = 0; i < len; i += 3) {
    int left = len - i;
    u32 group = (u32)in[i] << 16;
    if (left > 1)
      group |= in[i + 1] << 8;
    if (left > 2)
      group |= in[i + 2];
    *out++ = digits[group >> 18];
    *out++ = digits[group >> 12 & 63];
    *out++ = left > 1 ? digits[group >> 6 & 63] : '=';
    *out++ = left > 2 ? digits[group & 63] : '=';
  }
  *out = 0;
  return out - start;
}

/* Takes equally long wherever the difference is, so the time says nothing about a secret. */
int equal_const_time(const char *a, const char *b) {
  size_t len = strlen(a);
  if (len != strlen(b))
    return 0;
  u8 difference = 0;
  for (size_t i = 0; i < len; i++)
    difference |= a[i] ^ b[i];
  return difference == 0;
}

static int hex_digit(int c) {
  if (c >= '0' && c <= '9')
    return c - '0';
  c |= 0x20; /* lower case */
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  return -1;
}

int url_decode(char *s) {
  char *out = s;
  for (; *s; s++) {
    int c = (u8)*s;
    if (c == '+') {
      c = ' ';
    } else if (c == '%') {
      int high = hex_digit((u8)s[1]);
      int low = high < 0 ? -1 : hex_digit((u8)s[2]);
      if (low < 0)
        return -1;
      c = high << 4 | low;
      s += 2;
    }
    if (c < 32 || c == 127)
      return -1;
    *out++ = c;
  }
  *out = 0;
  return 0;
}

/* ---- files ---- */

static int read_rest(int fd, char *buf, int cap) {
  int len = 0, got;
  while (len < cap - 1 && (got = read(fd, buf + len, cap - 1 - len)) > 0)
    len += got;
  buf[len] = 0;
  return len;
}

int read_file(const char *path, char *buf, int cap) {
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return -1;
  int len = read_rest(fd, buf, cap);
  close(fd);
  return len;
}

int read_file_end(const char *path, char *buf, int cap) {
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return -1;
  off_t size = lseek(fd, 0, SEEK_END);
  off_t start = size > cap - 1 ? size - (cap - 1) : 0;
  lseek(fd, start, SEEK_SET);
  int len = read_rest(fd, buf, cap);
  close(fd);

  char *newline = start ? strchr(buf, '\n') : 0;
  if (newline) { /* drop the line that was cut in the middle */
    int cut = newline + 1 - buf;
    len -= cut;
    memmove(buf, buf + cut, len + 1);
  }
  return len;
}

int write_file(const char *path, const char *text) {
  int fd = open(path, O_WRONLY | O_CLOEXEC);
  if (fd < 0)
    return -1;
  int len = strlen(text), written = write(fd, text, len);
  close(fd);
  return written == len ? 0 : -1;
}

/* ---- growing strings ---- */

void strbuf_add(struct strbuf *b, const void *data, int len) {
  int needed = b->len + len + 1;
  if (needed > b->cap) {
    int cap = b->cap ? b->cap : 512;
    while (cap < needed)
      cap *= 2;
    char *bigger = realloc(b->data, cap);
    if (!bigger)
      fatal("out of memory");
    b->data = bigger;
    b->cap = cap;
  }
  memcpy(b->data + b->len, data, len);
  b->len += len;
  b->data[b->len] = 0;
}

void strbuf_printf(struct strbuf *b, const char *fmt, ...) {
  char text[1024];
  va_list args;
  va_start(args, fmt);
  int len = vsnprintf(text, sizeof text, fmt, args);
  va_end(args);
  if (len >= (int)sizeof text)
    len = sizeof text - 1;
  if (len > 0)
    strbuf_add(b, text, len);
}

void strbuf_json(struct strbuf *b, const char *s) {
  strbuf_add(b, "\"", 1);
  for (; *s; s++) {
    u8 c = *s;
    if (c < 32) {
      strbuf_printf(b, "\\u%04x", c);
      continue;
    }
    if (c == '"' || c == '\\')
      strbuf_add(b, "\\", 1);
    strbuf_add(b, s, 1);
  }
  strbuf_add(b, "\"", 1);
}
