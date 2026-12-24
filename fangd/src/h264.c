#include "fangd.h"
#include <string.h>

struct bits { const u8 *d; int n, p; }; /* reader over RBSP (emulation bytes removed) */
static int rd(struct bits *b) {
  if (b->p >= b->n * 8) { b->p++; return 0; }
  int v = b->d[b->p >> 3] >> (7 - (b->p & 7)) & 1;
  b->p++;
  return v;
}
static u32 rdn(struct bits *b, int n) { u32 v = 0; while (n--) v = v << 1 | rd(b); return v; }
static u32 rue(struct bits *b) {
  int z = 0;
  while (z < 32 && b->p < b->n * 8 && !rd(b)) z++;
  return z ? (1u << (z & 31)) - 1 + rdn(b, z & 31) : 0;
}
struct bitw { u8 *d; int cap, p; };
static void wr(struct bitw *b, int v) {
  if (b->p < b->cap * 8) {
    if (!(b->p & 7)) b->d[b->p >> 3] = 0;
    b->d[b->p >> 3] |= v << (7 - (b->p & 7));
  }
  b->p++;
}
static void wue(struct bitw *b, u32 v) {
  int z = 0;
  for (v++; v >> (z + 1); z++) {}
  for (int i = 0; i < z; i++) wr(b, 0);
  for (int i = z; i >= 0; i--) wr(b, v >> i & 1);
}

/* The encoder never reorders, but its SPS says neither that nor "picture order type 2", so a decoder must
   assume it might and hold frames back. Bitstream restrictions in a VUI settle it. */
int sps_low_delay(const u8 *in, int n, u8 *out, int cap) {
  u8 r[80], w[96];
  int rn = 0;
  if (n < 5 || n > 64) return 0;
  for (int i = 1, z = 0; i < n; i++) {
    if (z >= 2 && in[i] == 3) { z = 0; continue; }
    z = in[i] ? 0 : z + 1;
    r[rn++] = in[i];
  }
  struct bits b = { r, rn, 0 };
  u32 profile = rdn(&b, 8);
  rdn(&b, 16);
  rue(&b);
  if (profile == 100 || profile == 110 || profile == 122 || profile == 244) {
    if (rue(&b) == 3) rd(&b);
    rue(&b); rue(&b); rd(&b);
    if (rd(&b)) return 0; /* scaling lists: not from this encoder */
  }
  rue(&b);
  u32 poc = rue(&b);
  if (poc == 0) rue(&b);
  else if (poc == 1) return 0;
  u32 refs = rue(&b);
  rd(&b); rue(&b); rue(&b);
  if (!rd(&b)) rd(&b);
  rd(&b);
  if (rd(&b)) for (int i = 0; i < 4; i++) rue(&b);
  int vui_at = b.p;
  if (rd(&b) || b.p > rn * 8 || refs > 16) return 0; /* has a VUI already, or did not parse */
  struct bitw o = { w, sizeof w, 0 };
  b.p = 0;
  while (o.p < vui_at) wr(&o, rd(&b));
  wr(&o, 1);                               /* vui_parameters_present */
  for (int i = 0; i < 8; i++) wr(&o, 0);   /* aspect, overscan, signal type, chroma loc, timing, 2x hrd, pic struct */
  wr(&o, 1);                               /* bitstream_restriction */
  wr(&o, 1); wue(&o, 0); wue(&o, 0); wue(&o, 15); wue(&o, 15);
  wue(&o, 0);                              /* max_num_reorder_frames */
  wue(&o, refs ? refs : 1);                /* max_dec_frame_buffering */
  wr(&o, 1);
  while (o.p & 7) wr(&o, 0);
  int len = 0;
  if (cap < 1) return 0;
  out[len++] = in[0];
  for (int i = 0, z = 0; i < o.p / 8; i++) {
    if (z >= 2 && w[i] <= 3) { if (len >= cap) return 0; out[len++] = 3; z = 0; }
    if (len >= cap) return 0;
    out[len++] = w[i];
    z = w[i] ? 0 : z + 1;
  }
  return len;
}

/* The encoder writes [SPS PPS] and one slice per frame, so the search ends at the first slice:
   no need to walk the whole picture on a 200 MHz CPU. */
int h264_split(struct frame *f, struct params *p, int *changed) {
  const u8 *d = f->data;
  int i = 0;
  f->nnal = 0; f->key = 0;
  while (i + 3 < f->len && f->nnal < MAXNAL) {
    if (d[i] || d[i + 1] || d[i + 2] != 1) { i++; continue; }
    int s = i + 3, t = d[s] & 31, e = f->len;
    if (t != 1 && t != 5)
      for (e = s; e < f->len; e++) if (e + 2 < f->len && !d[e] && !d[e + 1] && d[e + 2] <= 1) break;
    i = e;
    while (e > s && !d[e - 1]) e--; /* zero padding */
    if (e == s) continue;
    if (t == 7) {
      u8 sps[80]; int n = sps_low_delay(d + s, e - s, sps, sizeof sps);
      if (!n && e - s <= (int)sizeof sps) memcpy(sps, d + s, n = e - s);
      if (n && (n != p->nsps || memcmp(sps, p->sps, n))) { memcpy(p->sps, sps, n); p->nsps = n; *changed = 1; }
      continue; /* senders use params, not the original */
    }
    if (t == 8) {
      if (e - s <= (int)sizeof p->pps && (e - s != p->npps || memcmp(d + s, p->pps, e - s))) {
        memcpy(p->pps, d + s, e - s); p->npps = e - s; *changed = 1;
      }
      continue;
    }
    if (t != 1 && t != 5) continue;
    if (t == 5) f->key = 1;
    f->nal[f->nnal].off = s; f->nal[f->nnal++].len = e - s;
  }
  return f->nnal;
}
