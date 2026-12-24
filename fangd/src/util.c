#include "fangd.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

const char *log_path;

static void vlog(const char *fmt, va_list ap) {
  char line[512];
  time_t t = time(0);
  struct tm tm;
  localtime_r(&t, &tm);
  int n = strftime(line, sizeof line, "%Y-%m-%d %H:%M:%S ", &tm);
  int m = vsnprintf(line + n, sizeof line - n - 1, fmt, ap);
  n = m < (int)sizeof line - n - 1 ? n + m : (int)sizeof line - 2;
  line[n++] = '\n';
  int fd = 2;
  if (log_path) {
    struct stat st; /* lives in RAM: start over rather than grow */
    int trunc = stat(log_path, &st) == 0 && st.st_size > 128 * 1024 ? O_TRUNC : 0;
    fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | trunc, 0600);
    if (fd < 0) return;
  }
  if (write(fd, line, n) < 0) { /* nowhere left to report it */ }
  if (fd != 2) close(fd);
}
void logf_(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vlog(fmt, ap); va_end(ap); }
void fatal(const char *fmt, ...) {
  va_list ap; va_start(ap, fmt); vlog(fmt, ap); va_end(ap);
  _exit(1);
}

u64 now_ms(void) {
  struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
  return (u64)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
u32 now_90k(void) {
  struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
  return (u32)t.tv_sec * 90000u + (u32)(t.tv_nsec / 1000) * 9 / 100;
}

void random_bytes(void *p, int n) {
  int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  if (fd < 0 || read(fd, p, n) != n) fatal("/dev/urandom: %s", strerror(errno));
  close(fd);
}

/* RFC 1321 */
static void md5_block(u32 h[4], const u8 *p) {
  static const u8 S[4][4] = { { 7, 12, 17, 22 }, { 5, 9, 14, 20 }, { 4, 11, 16, 23 }, { 6, 10, 15, 21 } };
  static const u32 K[64] = {
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
    0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
    0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
    0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
    0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
    0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
    0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
    0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391 };
  u32 w[16], a = h[0], b = h[1], c = h[2], d = h[3];
  for (int i = 0; i < 16; i++) w[i] = p[4 * i] | p[4 * i + 1] << 8 | p[4 * i + 2] << 16 | (u32)p[4 * i + 3] << 24;
  for (int i = 0; i < 64; i++) {
    u32 f; int g, r = i / 16;
    if (r == 0) f = (b & c) | (~b & d), g = i;
    else if (r == 1) f = (d & b) | (~d & c), g = (5 * i + 1) & 15;
    else if (r == 2) f = b ^ c ^ d, g = (3 * i + 5) & 15;
    else f = c ^ (b | ~d), g = (7 * i) & 15;
    u32 t = a + f + K[i] + w[g]; int s = S[r][i & 3];
    a = d; d = c; c = b; b += t << s | t >> (32 - s);
  }
  h[0] += a; h[1] += b; h[2] += c; h[3] += d;
}
void md5_hex(const void *data, size_t n, char out[33]) {
  u32 h[4] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 };
  const u8 *p = data; size_t left = n;
  for (; left >= 64; p += 64, left -= 64) md5_block(h, p);
  u8 t[128] = { 0 };
  memcpy(t, p, left); t[left] = 0x80;
  size_t tl = left < 56 ? 64 : 128; u64 bits = (u64)n * 8;
  for (int i = 0; i < 8; i++) t[tl - 8 + i] = bits >> (8 * i);
  for (size_t i = 0; i < tl; i += 64) md5_block(h, t + i);
  for (int i = 0; i < 16; i++) sprintf(out + 2 * i, "%02x", h[i / 4] >> (8 * (i & 3)) & 255);
}
void md5_hexf(char out[33], const char *fmt, ...) {
  char buf[1600];
  va_list ap; va_start(ap, fmt); int n = vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
  if (n < 0 || n >= (int)sizeof buf) n = 0; /* oversized input never matches anything */
  md5_hex(buf, n, out);
}

int base64(const u8 *in, int n, char *out) {
  static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  int o = 0;
  for (int i = 0; i < n; i += 3) {
    u32 v = (u32)in[i] << 16 | (i + 1 < n ? in[i + 1] << 8 : 0) | (i + 2 < n ? in[i + 2] : 0);
    out[o++] = t[v >> 18]; out[o++] = t[v >> 12 & 63];
    out[o++] = i + 1 < n ? t[v >> 6 & 63] : '='; out[o++] = i + 2 < n ? t[v & 63] : '=';
  }
  out[o] = 0;
  return o;
}

int ct_equal(const char *a, const char *b) {
  size_t n = strlen(a);
  if (n != strlen(b)) return 0;
  u8 d = 0;
  for (size_t i = 0; i < n; i++) d |= a[i] ^ b[i];
  return d == 0;
}

int read_file(const char *path, char *buf, int cap) {
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  int n = 0, r;
  while (n < cap - 1 && (r = read(fd, buf + n, cap - 1 - n)) > 0) n += r;
  close(fd);
  buf[n] = 0;
  return n;
}
int read_tail(const char *path, char *buf, int cap) {
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  off_t size = lseek(fd, 0, SEEK_END), from = size > cap - 1 ? size - (cap - 1) : 0;
  lseek(fd, from, SEEK_SET);
  int n = 0, r;
  while (n < cap - 1 && (r = read(fd, buf + n, cap - 1 - n)) > 0) n += r;
  close(fd);
  buf[n] = 0;
  char *nl = from ? strchr(buf, '\n') : 0;
  if (nl) { n -= nl + 1 - buf; memmove(buf, nl + 1, n + 1); }
  return n;
}
int write_file(const char *path, const char *text) {
  int fd = open(path, O_WRONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  int n = strlen(text), r = write(fd, text, n);
  close(fd);
  return r == n ? 0 : -1;
}

static int hexval(int c) { return c >= '0' && c <= '9' ? c - '0' : (c |= 32) >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }
int url_decode(char *s) {
  char *o = s;
  for (; *s; s++) {
    int c = (u8)*s;
    if (c == '+') c = ' ';
    else if (c == '%') {
      int h = hexval((u8)s[1]), l = h < 0 ? -1 : hexval((u8)s[2]);
      if (l < 0) return -1;
      c = h << 4 | l; s += 2;
    }
    if (c < 32 || c == 127) return -1;
    *o++ = c;
  }
  *o = 0;
  return 0;
}

void sb_add(struct sb *b, const void *d, int n) {
  if (b->len + n + 1 > b->cap) {
    int cap = b->cap ? b->cap : 512;
    while (cap < b->len + n + 1) cap *= 2;
    char *p = realloc(b->p, cap);
    if (!p) fatal("out of memory");
    b->p = p; b->cap = cap;
  }
  memcpy(b->p + b->len, d, n);
  b->len += n; b->p[b->len] = 0;
}
void sb_fmt(struct sb *b, const char *fmt, ...) {
  char tmp[1024];
  va_list ap; va_start(ap, fmt); int n = vsnprintf(tmp, sizeof tmp, fmt, ap); va_end(ap);
  if (n >= (int)sizeof tmp) n = sizeof tmp - 1;
  if (n > 0) sb_add(b, tmp, n);
}
void sb_json(struct sb *b, const char *s) {
  sb_add(b, "\"", 1);
  for (; *s; s++) {
    u8 c = *s;
    if (c == '"' || c == '\\') { char e[2] = { '\\', c }; sb_add(b, e, 2); }
    else if (c < 32) sb_fmt(b, "\\u%04x", c);
    else sb_add(b, s, 1);
  }
  sb_add(b, "\"", 1);
}
