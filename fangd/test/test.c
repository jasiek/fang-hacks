/* Unit tests for everything that does not need the camera. */
#include "fangd.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
static int bad, n;
#define T(x) do { n++; if (!(x)) { bad++; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); } } while (0)

static int unhex(const char *s, u8 *o) { int k = 0; for (; s[0] && s[1]; s += 2) { unsigned v; sscanf(s, "%2x", &v); o[k++] = v; } return k; }

int main(void) {
  char h[33], b[200];
  md5_hex("", 0, h); T(!strcmp(h, "d41d8cd98f00b204e9800998ecf8427e"));
  md5_hex("message digest", 14, h); T(!strcmp(h, "f96b697d7cb7938d525a2f31aaf161d0"));
  const char *l = "12345678901234567890123456789012345678901234567890123456789012345678901234567890";
  md5_hex(l, 80, h); T(!strcmp(h, "57edf4a22be3c955ac49da2e2107b67a"));
  md5_hex(l, 56, h); T(!strcmp(h, "49f193adce178490e34d1b3a4ec0064c"));
  base64((const u8 *)"foobar", 6, b); T(!strcmp(b, "Zm9vYmFy"));
  base64((const u8 *)"foob", 4, b); T(!strcmp(b, "Zm9vYg=="));
  strcpy(b, "a%20b+c%C4%85"); T(!url_decode(b) && !strcmp(b, "a b c\xc4\x85"));
  strcpy(b, "x%0a"); T(url_decode(b)); strcpy(b, "x%4"); T(url_decode(b)); strcpy(b, "%zz"); T(url_decode(b));

  /* tail of a file: whole lines only */
  FILE *tf = fopen("/tmp/fangd-tail", "w"); fputs("first\nsecond\nthird\n", tf); fclose(tf);
  T(read_tail("/tmp/fangd-tail", b, 10) == 6 && !strcmp(b, "third\n")); T(read_tail("/tmp/fangd-tail", b, sizeof b) == 19);

  /* config: defaults, bounds, enum, round trip, bad file lines */
  char path[] = "/tmp/fangd-test.conf"; unlink(path);
  config_load(path);
  T(cfg.http_port == 80 && cfg.sub_codec == SUB_H264 && !config_auth_on());
  T(config_set(&cfg, "main.kbps", "3000") == 0 && cfg.main_kbps == 3000);
  T(config_set(&cfg, "main.kbps", "99999") == -2 && config_set(&cfg, "main.kbps", "12x") == -2 && config_set(&cfg, "main.kbps", "") == -2 && cfg.main_kbps == 3000);
  T(config_set(&cfg, "sub.codec", "mjpeg") == 1 && cfg.sub_codec == SUB_MJPEG);
  T(config_set(&cfg, "sub.codec", "mjp") == -2 && config_set(&cfg, "sub.codec", "h264|mjpeg") == -2 && config_set(&cfg, "sub.codec", "") == -2);
  T(config_set(&cfg, "nope", "1") == -1 && config_set(&cfg, "device.name", "a\nb=c") == -2);
  T(config_set(&cfg, "device.name", "0123456789012345678901234567890") == 0 && config_set(&cfg, "device.name", "01234567890123456789012345678901") == -2);
  strcpy(cfg.user, "admin"); md5_hexf(cfg.ha1, "admin:%s:secret12", REALM);
  T(config_save(&cfg) == 0);
  memset(&cfg, 0, sizeof cfg); config_load(path);
  T(cfg.main_kbps == 3000 && cfg.sub_codec == SUB_MJPEG && config_auth_on() && strlen(cfg.name) == 31);
  struct sb j = { 0 }; config_json(&j); T(!strstr(j.p, cfg.ha1) && strstr(j.p, "\"main.kbps\":{\"restart\":0,\"value\":3000")); free(j.p);

  /* digest: a right answer, then each way to be wrong */
  struct sb c = { 0 }; auth_challenge(&c, ""); char nonce[41]; strncpy(nonce, strstr(c.p, "nonce=\"") + 7, 40); nonce[40] = 0; free(c.p);
  char ha2[33], r[33], a[600];
  md5_hexf(ha2, "GET:/x"); md5_hexf(r, "%s:%s:00000001:abc:auth:%s", cfg.ha1, nonce, ha2);
#define AUTH "Digest username=\"%s\", realm=\"fangd\", nonce=\"%s\", uri=\"/x\", qop=auth, nc=00000001, cnonce=\"abc\", response=\"%s\""
  snprintf(a, sizeof a, AUTH, "admin", nonce, r); T(auth_ok(a, "GET", "/x")); T(!auth_ok(a, "POST", "/x")); T(!auth_ok(a, "GET", "/y")); T(!auth_ok(0, "GET", "/x"));
  snprintf(a, sizeof a, AUTH, "other", nonce, r); T(!auth_ok(a, "GET", "/x"));
  r[0] ^= 1; snprintf(a, sizeof a, AUTH, "admin", nonce, r); T(!auth_ok(a, "GET", "/x"));
  char forged[41]; strcpy(forged, nonce); forged[39] = forged[39] == '0' ? '1' : '0';
  md5_hexf(r, "%s:%s:00000001:abc:auth:%s", cfg.ha1, forged, ha2); snprintf(a, sizeof a, AUTH, "admin", forged, r); T(!auth_ok(a, "GET", "/x"));
  md5_hexf(r, "%s:%s:%s", cfg.ha1, nonce, ha2); snprintf(a, sizeof a, "Digest username=\"admin\", realm=\"fangd\", nonce=\"%s\", uri=\"/x\", response=\"%s\"", nonce, r); T(auth_ok(a, "GET", 0)); /* RFC 2069, as RTSP clients */
  T(!auth_ok("Digest ", "GET", 0) && !auth_ok("Digest username=\"admin", "GET", 0) && !auth_ok("Basic YTpi", "GET", 0));

  /* SPS from this camera: gains the VUI once, everything before it unchanged */
  u8 s[80], o[80], o2[80]; int k = unhex("67644029ac2ca80780227e54", s), m = sps_low_delay(s, k, o, sizeof o);
  T(m > k && !memcmp(s, o, k - 1)); T(sps_low_delay(o, m, o2, sizeof o2) == 0); T(sps_low_delay(s, 4, o, sizeof o) == 0);
  printf("sps: "); for (int i = 0; i < m; i++) printf("%02x", o[i]); puts("");

  /* frame splitting: key frame with parameter sets and padding, then a P frame */
  const char *key = "0000000167644029ac2ca80780227e540000000168ee3880000000016588804000874f000000";
  struct frame *f = frame_new(256); struct params p = { 0 }; int ch = 0;
  f->len = unhex(key, f->data); T(h264_split(f, &p, &ch) == 1 && f->key && ch);
  T(p.npps == 4 && p.nsps == m && f->nal[0].len == 7 && f->data[f->nal[0].off] == 0x65);
  ch = 0; f->len = unhex("0000000141aabbcc0000", f->data); T(h264_split(f, &p, &ch) == 1 && !f->key && !ch && f->nal[0].len == 4);
  f->len = 3; T(h264_split(f, &p, &ch) == 0); f->len = unhex("00000001", f->data); T(h264_split(f, &p, &ch) == 0);
  free(f);

  /* MP4: box sizes must add up */
  p.w = 1920; p.h = 1080; u8 seg[1024]; int sn = mp4_init_segment(seg, sizeof seg, &p), at = 0, boxes = 0;
  while (at + 8 <= sn) { u32 z = seg[at] << 24 | seg[at + 1] << 16 | seg[at + 2] << 8 | seg[at + 3]; if (z < 8) break; at += z; boxes++; }
  T(sn > 0 && at == sn && boxes == 2); T(mp4_init_segment(seg, 100, &p) == -1);
  u8 fr[MP4_FRAG_HDR]; mp4_fragment(fr, 1, 5, 3000, 1000, 1);
  T((fr[2] << 8 | fr[3]) == MP4_FRAG_HDR - 8 && !memcmp(fr + 4, "moof", 4) && !memcmp(fr + MP4_FRAG_HDR - 4, "mdat", 4));
  printf("%d checks, %d failed\n", n, bad);
  return bad != 0;
}
