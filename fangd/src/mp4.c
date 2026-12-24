/* Fragmented MP4 for Media Source Extensions: one fragment per frame, so the muxer adds no delay. */
#include "fangd.h"
#include <string.h>

struct w { u8 *p; int n, cap; };
static void raw(struct w *w, const void *d, int n) { if (w->n + n <= w->cap) memcpy(w->p + w->n, d, n); w->n += n; }
static void b1(struct w *w, u32 v) { u8 b = v; raw(w, &b, 1); }
static void b2(struct w *w, u32 v) { b1(w, v >> 8); b1(w, v); }
static void b4(struct w *w, u32 v) { b2(w, v >> 16); b2(w, v); }
static void zeros(struct w *w, int n) { while (n-- > 0) b1(w, 0); }
static int box(struct w *w, const char *type) { int at = w->n; b4(w, 0); raw(w, type, 4); return at; }
static void end(struct w *w, int at) {
  u32 n = w->n - at;
  if (w->n > w->cap) return;
  w->p[at] = n >> 24; w->p[at + 1] = n >> 16; w->p[at + 2] = n >> 8; w->p[at + 3] = n;
}
static void matrix(struct w *w) {
  static const u32 m[9] = { 0x10000, 0, 0, 0, 0x10000, 0, 0, 0, 0x40000000 };
  for (int i = 0; i < 9; i++) b4(w, m[i]);
}

int mp4_init_segment(u8 *out, int cap, const struct params *p) {
  struct w W = { out, 0, cap }, *w = &W;
  int a = box(w, "ftyp"); raw(w, "iso5", 4); b4(w, 512); raw(w, "iso5iso6mp41avc1", 16); end(w, a);
  int moov = box(w, "moov");
  a = box(w, "mvhd"); b4(w, 0); zeros(w, 8); b4(w, 1000); b4(w, 0); b4(w, 0x10000); b2(w, 0x100); zeros(w, 10); matrix(w); zeros(w, 24); b4(w, 2); end(w, a);
  int trak = box(w, "trak");
  a = box(w, "tkhd"); b4(w, 3); zeros(w, 8); b4(w, 1); zeros(w, 8); zeros(w, 16); matrix(w); b4(w, p->w << 16); b4(w, p->h << 16); end(w, a);
  int mdia = box(w, "mdia");
  a = box(w, "mdhd"); b4(w, 0); zeros(w, 8); b4(w, 90000); b4(w, 0); b2(w, 0x55c4); b2(w, 0); end(w, a);
  a = box(w, "hdlr"); b4(w, 0); b4(w, 0); raw(w, "vide", 4); zeros(w, 12); raw(w, "video", 6); end(w, a);
  int minf = box(w, "minf");
  a = box(w, "vmhd"); b4(w, 1); zeros(w, 8); end(w, a);
  int dinf = box(w, "dinf"), dref = box(w, "dref"); b4(w, 0); b4(w, 1); a = box(w, "url "); b4(w, 1); end(w, a); end(w, dref); end(w, dinf);
  int stbl = box(w, "stbl");
  int stsd = box(w, "stsd"); b4(w, 0); b4(w, 1);
  int avc1 = box(w, "avc1"); zeros(w, 6); b2(w, 1); zeros(w, 16); b2(w, p->w); b2(w, p->h); b4(w, 0x480000); b4(w, 0x480000); b4(w, 0); b2(w, 1); zeros(w, 32); b2(w, 24); b2(w, 0xffff);
  a = box(w, "avcC"); b1(w, 1); b1(w, p->sps[1]); b1(w, p->sps[2]); b1(w, p->sps[3]); b1(w, 0xff); b1(w, 0xe1);
  b2(w, p->nsps); raw(w, p->sps, p->nsps); b1(w, 1); b2(w, p->npps); raw(w, p->pps, p->npps);
  if (p->sps[1] >= 100) { b1(w, 0xfd); b1(w, 0xf8); b1(w, 0xf8); b1(w, 0); } /* 4:2:0, 8 bit */
  end(w, a); end(w, avc1); end(w, stsd);
  a = box(w, "stts"); zeros(w, 8); end(w, a);
  a = box(w, "stsc"); zeros(w, 8); end(w, a);
  a = box(w, "stsz"); zeros(w, 12); end(w, a);
  a = box(w, "stco"); zeros(w, 8); end(w, a);
  end(w, stbl); end(w, minf); end(w, mdia); end(w, trak);
  int mvex = box(w, "mvex"); a = box(w, "trex"); b4(w, 0); b4(w, 1); b4(w, 1); zeros(w, 12); end(w, a); end(w, mvex);
  end(w, moov);
  return w->n <= cap ? w->n : -1;
}

void mp4_fragment(u8 *out, u32 seq, u64 tfdt, u32 dur, u32 size, int key) {
  struct w W = { out, 0, MP4_FRAG_HDR }, *w = &W;
  int moof = box(w, "moof");
  int a = box(w, "mfhd"); b4(w, 0); b4(w, seq); end(w, a);
  int traf = box(w, "traf");
  a = box(w, "tfhd"); b4(w, 0x020000); b4(w, 1); end(w, a);
  a = box(w, "tfdt"); b4(w, 0x01000000); b4(w, tfdt >> 32); b4(w, tfdt); end(w, a);
  a = box(w, "trun"); b4(w, 0x000701); b4(w, 1); b4(w, MP4_FRAG_HDR);
  b4(w, dur); b4(w, size); b4(w, key ? 0x02000000 : 0x01010000); end(w, a);
  end(w, traf); end(w, moof);
  b4(w, size + 8); raw(w, "mdat", 4);
}
