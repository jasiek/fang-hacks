/* Unit tests for everything that does not need the camera. */
#include "fangd.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int checks, failures;

#define CHECK(condition) check(condition, #condition, __LINE__)

static void check(int ok, const char *condition, int line) {
  checks++;
  if (ok)
    return;
  failures++;
  printf("FAIL test.c:%d %s\n", line, condition);
}

static int is(const char *a, const char *b) {
  return !strcmp(a, b);
}

static int from_hex(const char *hex, u8 *out) {
  int len = 0;
  for (; hex[0] && hex[1]; hex += 2) {
    unsigned byte;
    sscanf(hex, "%2x", &byte);
    out[len++] = byte;
  }
  return len;
}

/* ---- util.c and md5.c ---- */

static void test_md5(void) {
  char hash[33];
  md5_hex("", 0, hash);
  CHECK(is(hash, "d41d8cd98f00b204e9800998ecf8427e"));
  md5_hex("message digest", 14, hash);
  CHECK(is(hash, "f96b697d7cb7938d525a2f31aaf161d0"));

  /* 56 bytes is the first length at which the padding needs a block of its own */
  const char *digits =
      "12345678901234567890123456789012345678901234567890123456789012345678901234567890";
  md5_hex(digits, 80, hash);
  CHECK(is(hash, "57edf4a22be3c955ac49da2e2107b67a"));
  md5_hex(digits, 56, hash);
  CHECK(is(hash, "49f193adce178490e34d1b3a4ec0064c"));
}

static void test_base64(void) {
  char out[20];
  base64((const u8 *)"foobar", 6, out);
  CHECK(is(out, "Zm9vYmFy"));
  base64((const u8 *)"foob", 4, out);
  CHECK(is(out, "Zm9vYg=="));
}

static void test_url_decode(void) {
  char text[40];
  strcpy(text, "a%20b+c%C4%85");
  CHECK(url_decode(text) == 0 && is(text, "a b c\xc4\x85"));
  static const char *const bad[] = { "x%0a", "x%4",
                                     "%zz" }; /* control character, cut off, not hex */
  for (int i = 0; i < 3; i++) {
    strcpy(text, bad[i]);
    CHECK(url_decode(text) == -1);
  }
}

static void test_read_file_end(void) {
  const char *path = "/tmp/fangd-tail";
  char text[100];
  FILE *f = fopen(path, "w");
  fputs("first\nsecond\nthird\n", f);
  fclose(f);
  CHECK(read_file_end(path, text, 10) == 6 && is(text, "third\n")); /* whole lines only */
  CHECK(read_file_end(path, text, sizeof text) == 19);
}

/* ---- config.c ---- */

static const char config_path[] = "/tmp/fangd-test.conf";

static void test_config_values(void) {
  unlink(config_path);
  config_load(config_path);
  CHECK(cfg.http_port == 80 && cfg.sub_codec == SUB_H264 && !config_has_password());

  CHECK(config_set(&cfg, "main.kbps", "3000") == CONFIG_OK && cfg.main_kbps == 3000);
  CHECK(config_set(&cfg, "main.kbps", "99999") == CONFIG_BAD_VALUE);
  CHECK(config_set(&cfg, "main.kbps", "12x") == CONFIG_BAD_VALUE);
  CHECK(config_set(&cfg, "main.kbps", "") == CONFIG_BAD_VALUE);
  CHECK(cfg.main_kbps == 3000);

  CHECK(config_set(&cfg, "sub.codec", "mjpeg") == CONFIG_NEEDS_RESTART &&
        cfg.sub_codec == SUB_MJPEG);
  CHECK(config_set(&cfg, "sub.codec", "mjp") == CONFIG_BAD_VALUE);
  CHECK(config_set(&cfg, "sub.codec", "h264|mjpeg") == CONFIG_BAD_VALUE);
  CHECK(config_set(&cfg, "sub.codec", "") == CONFIG_BAD_VALUE);

  CHECK(config_set(&cfg, "nope", "1") == CONFIG_UNKNOWN_KEY);
  CHECK(config_set(&cfg, "device.name", "a\nb=c") == CONFIG_BAD_VALUE);
  CHECK(config_set(&cfg, "device.name", "0123456789012345678901234567890") == CONFIG_OK);
  CHECK(config_set(&cfg, "device.name", "01234567890123456789012345678901") == CONFIG_BAD_VALUE);
}

static void
test_config_file(void) { /* goes on with the values from above, and leaves a password set */
  strcpy(cfg.user, "admin");
  md5_hex_printf(cfg.password_hash, "admin:%s:secret12", AUTH_REALM);
  CHECK(config_save(&cfg) == 0);
  memset(&cfg, 0, sizeof cfg);
  config_load(config_path);
  CHECK(cfg.main_kbps == 3000 && cfg.sub_codec == SUB_MJPEG && strlen(cfg.name) == 31);
  CHECK(config_has_password());

  struct strbuf json = { 0 };
  config_json(&json);
  CHECK(!strstr(json.data, cfg.password_hash));
  CHECK(strstr(json.data, "\"main.kbps\":{\"restart\":0,\"value\":3000") != 0);
  free(json.data);
}

/* ---- auth.c ---- */

static char authorization[600];

static const char *login(const char *user, const char *nonce, const char *response) {
  snprintf(authorization, sizeof authorization,
           "Digest username=\"%s\", realm=\"fangd\", nonce=\"%s\", uri=\"/x\", qop=auth, "
           "nc=00000001, cnonce=\"abc\", response=\"%s\"",
           user, nonce, response);
  return authorization;
}

static void sign(char response[33], const char *nonce, const char *request_hash) {
  md5_hex_printf(response, "%s:%s:00000001:abc:auth:%s", cfg.password_hash, nonce, request_hash);
}

static void get_nonce(char nonce[41]) {
  struct strbuf challenge = { 0 };
  auth_challenge(&challenge, "");
  snprintf(nonce, 41, "%s", strstr(challenge.data, "nonce=\"") + 7);
  free(challenge.data);
}

static void test_login(void) {
  char nonce[41], request_hash[33], response[33];
  get_nonce(nonce);
  md5_hex_printf(request_hash, "GET:/x");
  sign(response, nonce, request_hash);
  CHECK(auth_ok(login("admin", nonce, response), "GET", "/x"));

  CHECK(!auth_ok(authorization, "POST", "/x"));
  CHECK(!auth_ok(authorization, "GET", "/y"));
  CHECK(!auth_ok(0, "GET", "/x"));
  CHECK(!auth_ok(login("other", nonce, response), "GET", "/x"));
  response[0] ^= 1;
  CHECK(!auth_ok(login("admin", nonce, response), "GET", "/x"));

  char forged[41]; /* signed correctly, but this nonce is not from us */
  strcpy(forged, nonce);
  forged[39] = forged[39] == '0' ? '1' : '0';
  sign(response, forged, request_hash);
  CHECK(!auth_ok(login("admin", forged, response), "GET", "/x"));

  /* the older form without qop, as RTSP players send it */
  md5_hex_printf(response, "%s:%s:%s", cfg.password_hash, nonce, request_hash);
  snprintf(authorization, sizeof authorization,
           "Digest username=\"admin\", realm=\"fangd\", nonce=\"%s\", uri=\"/x\", response=\"%s\"",
           nonce, response);
  CHECK(auth_ok(authorization, "GET", 0));

  CHECK(!auth_ok("Digest ", "GET", 0));
  CHECK(!auth_ok("Digest username=\"admin", "GET", 0));
  CHECK(!auth_ok("Basic YTpi", "GET", 0));
}

/* ---- h264.c ---- */

#define CAMERA_SPS "67644029ac2ca80780227e54" /* as this camera's encoder writes it */

static void test_low_delay_sps(void) {
  u8 sps[80], changed[80], again[80];
  int len = from_hex(CAMERA_SPS, sps);
  int changed_len = h264_low_delay_sps(sps, len, changed, sizeof changed);
  CHECK(changed_len > len && !memcmp(sps, changed, len - 1)); /* only the end is new */
  CHECK(h264_low_delay_sps(changed, changed_len, again, sizeof again) == 0);
  CHECK(h264_low_delay_sps(sps, 4, changed, sizeof changed) == 0);

  printf("sps: ");
  for (int i = 0; i < changed_len; i++)
    printf("%02x", changed[i]);
  puts("");
}

static void
test_split(struct h264_params *params) { /* leaves the camera's parameter sets in params */
  struct frame *f = frame_new(256);
  int changed = 0;
  f->len = from_hex("00000001" CAMERA_SPS "0000"
                    "00000168ee388000000000"
                    "016588804000874f000000",
                    f->data);
  CHECK(h264_split(f, params, &changed) == 1 && f->is_key && changed);
  CHECK(params->pps_len == 4 && params->sps_len > 12);
  CHECK(f->nals[0].len == 7 && f->data[f->nals[0].offset] == 0x65);

  changed = 0;
  f->len = from_hex("0000000141aabbcc0000", f->data);
  CHECK(h264_split(f, params, &changed) == 1 && !f->is_key && !changed && f->nals[0].len == 4);

  f->len = 3;
  CHECK(h264_split(f, params, &changed) == 0);
  f->len = from_hex("00000001", f->data);
  CHECK(h264_split(f, params, &changed) == 0);
  free(f);
}

/* ---- mp4.c ---- */

static u32 read_be32(const u8 *p) {
  return (u32)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static void test_mp4(struct h264_params *params) {
  params->width = 1920;
  params->height = 1080;
  u8 start[1024];
  int len = mp4_init_segment(start, sizeof start, params), pos = 0, boxes = 0;
  while (pos + 8 <= len && read_be32(start + pos) >= 8) {
    pos += read_be32(start + pos);
    boxes++;
  }
  CHECK(len > 0 && pos == len && boxes == 2); /* the box lengths add up */
  CHECK(mp4_init_segment(start, 100, params) == -1);

  u8 header[MP4_FRAGMENT_HEADER_LEN];
  mp4_fragment_header(header, 1, 5, 3000, 1000, 1);
  CHECK(read_be32(header) == MP4_FRAGMENT_HEADER_LEN - 8);
  CHECK(!memcmp(header + 4, "moof", 4));
  CHECK(!memcmp(header + MP4_FRAGMENT_HEADER_LEN - 4, "mdat", 4));
}

int main(void) {
  test_md5();
  test_base64();
  test_url_decode();
  test_read_file_end();
  test_config_values();
  test_config_file();
  test_login();
  test_low_delay_sps();
  struct h264_params params = { 0 };
  test_split(&params);
  test_mp4(&params);
  printf("%d checks, %d failed\n", checks, failures);
  return failures != 0;
}
