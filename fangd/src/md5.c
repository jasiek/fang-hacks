/* MD5 (RFC 1321). Broken as a hash, but it is what Digest login is defined with. */
#include "fangd.h"
#include <stdio.h>
#include <string.h>

/* clang-format off */
static const u32 K[64] = {
  0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
  0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
  0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
  0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
  0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
  0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
  0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
  0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
};
static const u8 SHIFT[4][4] = {
  { 7, 12, 17, 22 }, { 5, 9, 14, 20 }, { 4, 11, 16, 23 }, { 6, 10, 15, 21 },
};

/* clang-format on */

static u32 read_le32(const u8 *p) {
  return p[0] | p[1] << 8 | p[2] << 16 | (u32)p[3] << 24;
}

static void md5_block(u32 state[4], const u8 *block) {
  u32 words[16], a = state[0], b = state[1], c = state[2], d = state[3];
  for (int i = 0; i < 16; i++)
    words[i] = read_le32(block + 4 * i);

  for (int i = 0; i < 64; i++) {
    int round = i / 16, word;
    u32 mix;
    switch (round) {
    case 0:
      mix = (b & c) | (~b & d);
      word = i;
      break;
    case 1:
      mix = (d & b) | (~d & c);
      word = (5 * i + 1) & 15;
      break;
    case 2:
      mix = b ^ c ^ d;
      word = (3 * i + 5) & 15;
      break;
    default:
      mix = c ^ (b | ~d);
      word = (7 * i) & 15;
    }
    u32 sum = a + mix + K[i] + words[word];
    int shift = SHIFT[round][i & 3];
    a = d;
    d = c;
    c = b;
    b += sum << shift | sum >> (32 - shift);
  }
  state[0] += a;
  state[1] += b;
  state[2] += c;
  state[3] += d;
}

void md5_hex(const void *data, size_t len, char out[33]) {
  u32 state[4] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 };
  const u8 *p = data;
  size_t left = len;
  for (; left >= 64; p += 64, left -= 64)
    md5_block(state, p);

  /* the rest, a 1 bit, zeros, and the length in bits */
  u8 tail[128] = { 0 };
  memcpy(tail, p, left);
  tail[left] = 0x80;
  size_t tail_len = left < 56 ? 64 : 128;
  u64 bits = (u64)len * 8;
  for (int i = 0; i < 8; i++)
    tail[tail_len - 8 + i] = bits >> (8 * i);
  for (size_t i = 0; i < tail_len; i += 64)
    md5_block(state, tail + i);

  for (int i = 0; i < 16; i++)
    sprintf(out + 2 * i, "%02x", state[i / 4] >> (8 * (i & 3)) & 255);
}

void md5_hex_printf(char out[33], const char *fmt, ...) {
  char text[1600];
  va_list args;
  va_start(args, fmt);
  int len = vsnprintf(text, sizeof text, fmt, args);
  va_end(args);
  if (len < 0 || len >= (int)sizeof text)
    len = 0; /* the hash of nothing: oversized input never matches */
  md5_hex(text, len, out);
}
