/* Unit tests for everything that does not need the camera. */
#include "../src/mdns.c" /* the files themselves: most of what is tested here is static */
#include "../src/onvif.c"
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

/* ---- mdns.c ---- */

#define NAME_XIAOFANG "\x08xiaofang\x05local\0"

static void mdns_start(const char *name, int number) {
  strcpy(name_in_settings, name);
  name_number = number;
  lan.address.s_addr = inet_addr("192.168.1.50");
  services[SERVICE_HTTP].port = 80;
  services[SERVICE_RTSP].port = 554;
  make_names();
  step = NAME_IS_OURS;
  conflicts = 0;
}

static void test_mdns_names(void) {
  mdns_start("xiaofang", 1);
  CHECK(is(host_text, "xiaofang.local"));
  CHECK(host.len == 16 && !memcmp(host.bytes, NAME_XIAOFANG, 16));
  mdns_start("xiaofang", 2);
  CHECK(is(host_text, "xiaofang-2.local"));
  CHECK(!memcmp(services[SERVICE_HTTP].instance.bytes, "\x0cxiaofang (2)\x05_http", 19));
  mdns_start("  Front Door, N.1! ", 1);
  CHECK(is(host_text, "front-door-n-1.local"));
  mdns_start("", 1);
  CHECK(is(host_text, "xiaofang.local"));
  mdns_start("\xc5\x82\xc4\x85", 1); /* nothing that a host name may contain */
  CHECK(is(host_text, "xiaofang.local"));
}

static void ask(struct packet *p, const struct name *name, int type, int class) {
  put_header(p, 7, 0, 1, 0, 0, 0);
  put_name(p, name);
  put_u16(p, type);
  put_u16(p, class);
}

static u32 answers_to(const struct packet *p) {
  return read_questions(p->data, p->len).answers;
}

static void test_mdns_questions(void) {
  struct packet p;
  struct name other;
  mdns_start("xiaofang", 1);
  ask(&p, &host, TYPE_A, CLASS_IN);
  CHECK(answers_to(&p) == BIT(HOST_A) && !read_questions(p.data, p.len).alone);
  p.data[13] = 'X'; /* capital letters mean the same */
  CHECK(answers_to(&p) == BIT(HOST_A));
  ask(&p, &host, TYPE_A, CLASS_IN | CLASS_TOP_BIT);
  CHECK(answers_to(&p) == BIT(HOST_A) && read_questions(p.data, p.len).alone);
  ask(&p, &host, TYPE_AAAA, CLASS_IN);
  CHECK(answers_to(&p) == BIT(HOST_NSEC));
  ask(&p, &host, TYPE_ANY, CLASS_IN);
  CHECK(answers_to(&p) == (BIT(HOST_A) | BIT(HOST_NSEC)));
  ask(&p, &all_types, TYPE_PTR, CLASS_IN);
  CHECK(answers_to(&p) == (BIT(HTTP_TYPE) | BIT(RTSP_TYPE)));
  ask(&p, &services[SERVICE_RTSP].instance, TYPE_SRV, CLASS_IN);
  CHECK(answers_to(&p) == BIT(RTSP_SRV));
  make_name(&other, "someone", "local");
  ask(&p, &other, TYPE_ANY, CLASS_IN);
  CHECK(answers_to(&p) == 0);

  /* whoever knows the answer already gets none */
  ask(&p, &services[SERVICE_HTTP].type, TYPE_PTR, CLASS_IN);
  CHECK(answers_to(&p) == BIT(HTTP_PTR));
  p.data[7] = 1;
  put_record(&p, HTTP_PTR, RECORD_TTL, CLASS_IN);
  CHECK(answers_to(&p) == 0);
}

static void test_mdns_answers(void) {
  struct packet p;
  mdns_start("a name of exactly 31 characters", 99); /* the longest there can be */
  build_answer(&p, ALL_RECORDS, RECORD_TTL);
  CHECK(!p.too_long && p.len < 1472);
  struct reader r = { .data = p.data, .len = p.len };
  struct header h = get_header(&r);
  struct foreign_record f;
  int count = 0;
  while (count < h.answers + h.additionals && get_record(&r, &f))
    count++;
  CHECK(h.flags == FLAGS_ANSWER && count == NUM_RECORDS && r.pos == p.len);

  mdns_start("xiaofang", 1);
  build_answer(&p, BIT(HTTP_PTR), RECORD_TTL);
  CHECK(p.data[7] == 1 && p.data[11] == 4); /* with it: SRV, TXT, A, NSEC */

  struct packet query;
  ask(&query, &host, TYPE_A, CLASS_IN);
  struct question_result q = read_questions(query.data, query.len);
  build_answer_for_old_client(&p, &q, query.data);
  static const u8 record[] = { 0, TYPE_A, 0,   CLASS_IN, 0, 0, 0, OLD_CLIENT_TTL,
                               0, 4,      192, 168,      1, 50 };
  CHECK(p.data[1] == 7 && p.data[5] == 1 && p.data[7] == 1);
  CHECK(!memcmp(p.data + 12, query.data + 12, query.len - 12));
  CHECK(!memcmp(p.data + p.len - sizeof record, record, sizeof record));
}

/* The packet that a device at this address sends when it has (or, as a probe, wants) our name. */
static void other_device(struct packet *p, const char *its_address, int is_probe) {
  struct in_addr ours = lan.address;
  lan.address.s_addr = inet_addr(its_address);
  put_header(p, 0, is_probe ? 0 : FLAGS_ANSWER, 0, is_probe ? 0 : 1, is_probe ? 1 : 0, 0);
  put_record(p, HOST_A, RECORD_TTL, CLASS_IN);
  lan.address = ours;
}

static void test_mdns_conflicts(void) {
  struct packet p;
  mdns_start("xiaofang", 1);
  other_device(&p, "192.168.1.50", 0); /* our own words, repeated by somebody */
  handle_response(p.data, p.len);
  CHECK(step == NAME_IS_OURS);

  other_device(&p, "192.168.1.60", 0);
  handle_response(p.data, p.len);
  CHECK(step == PROBE_1 && is(host_text, "xiaofang.local")); /* first ask again */
  handle_response(p.data, p.len);
  CHECK(step == PROBE_1 && is(host_text, "xiaofang-2.local"));
  step = NAME_IS_OURS;
  handle_response(p.data, p.len); /* the old name does not concern us any more */
  CHECK(step == NAME_IS_OURS);

  mdns_start("xiaofang", 1);
  other_device(&p, "192.168.1.60", 1);
  CHECK(loses_against(p.data, p.len));
  other_device(&p, "192.168.1.40", 1);
  CHECK(!loses_against(p.data, p.len));
}

static void read_everything(const u8 *data, int len) {
  struct sockaddr_in from = { .sin_family = AF_INET };
  read_questions(data, len);
  loses_against(data, len);
  mdns_start("xiaofang", 1);
  handle_response(data, len);
  mdns_start("xiaofang", 1);
  handle_query(data, len, &from);
}

static void test_mdns_broken_packets(void) {
  static const u8 circle[] = { 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0xc0, 12, 0, 1, 0, 1 };
  struct reader r = { .data = circle, .len = sizeof circle, .pos = 12 };
  struct name name;
  get_name(&r, &name);
  CHECK(r.failed && name.len == 0);

  /* each one in a buffer of its own size, so a memory checker would see reading too far */
  struct packet p[3];
  mdns_start("xiaofang", 1);
  build_answer(&p[0], ALL_RECORDS, RECORD_TTL);
  other_device(&p[1], "192.168.1.60", 1);
  ask(&p[2], &services[SERVICE_HTTP].type, TYPE_PTR, CLASS_IN);
  p[2].data[7] = 1;
  put_record(&p[2], HTTP_PTR, RECORD_TTL, CLASS_IN);
  log_path = "/dev/null";
  srand(1);
  int rounds = 0;
  for (; rounds < 30000; rounds++) {
    const struct packet *whole = &p[rounds % 3];
    int len = rand() % 2 ? whole->len : rand() % (whole->len + 1);
    u8 *copy = malloc(len ? len : 1);
    memcpy(copy, whole->data, len);
    for (int changes = rand() % 6; changes && len; changes--)
      copy[rand() % len] = rand() % 3 ? rand() : 0xc0;
    read_everything(copy, len);
    free(copy);
  }
  log_path = 0;
  CHECK(rounds == 30000); /* still alive */
}

/* ---- onvif.c ---- */

volatile int audio_available;
static int reply_code;
static char reply_text[8192];

void http_reply(struct conn *c, int code, const char *type, const char *headers, const void *body,
                int len) {
  (void)c, (void)type, (void)headers;
  reply_code = code;
  if (len >= (int)sizeof reply_text)
    len = sizeof reply_text - 1; /* then it is not well-formed */
  memcpy(reply_text, body, len);
  reply_text[len] = 0;
}

/* Whether each element is closed, in the right order. */
static int is_well_formed(const char *xml) {
  const char *open[30];
  int depth = 0;
  for (const char *p = strchr(xml, '<'); p; p = strchr(p, '<')) {
    p++;
    int len = strcspn(p, " />");
    const char *end = strpbrk(p, "<>");
    if (!end || *end != '>')
      return 0;
    if (*p == '/') {
      len = strcspn(p + 1, ">");
      if (!depth || strncmp(open[--depth], p + 1, len) || !strchr(" >", open[depth][len]))
        return 0;
    } else if (*p != '?' && end[-1] != '/') {
      if (depth == 30)
        return 0;
      open[depth++] = p;
    }
    p = end;
  }
  return depth == 0;
}

static int contains(const char *text) {
  return strstr(reply_text, text) != 0;
}

static void ask_onvif(const char *service, const char *user, const char *question) {
  char xml[1000];
  struct conn c = { .fd = -1 };
  snprintf(xml, sizeof xml,
           "<S:Envelope><S:Header><w:Username>%s</w:Username></S:Header><S:Body>%s</S:Body></"
           "S:Envelope>",
           user, question);
  onvif_request(&c, service, xml, 0);
  CHECK(is_well_formed(reply_text));
}

static void test_onvif_answers(void) {
  strcpy(cfg.user, "a&b");
  strcpy(cfg.name, "Front door <1>");
  strcpy(cfg.timezone, "<+03>-3");
  for (audio_available = 0; audio_available < 2; audio_available++) {
    for (const struct operation *o = operations; o < operations + NUM_OPERATIONS; o++) {
      char question[200];
      snprintf(question, sizeof question,
               "<x:%s xmlns:x='y'><ProfileToken>main</ProfileToken></x:%s>", o->name, o->name);
      ask_onvif(o->service, "a&amp;b", question);
      CHECK(reply_code == 200);
      ask_onvif(o->service, "someone", question);
      CHECK(reply_code == (o->flags & FOR_ALL ? 200 : 400));
    }
  }
  ask_onvif("media", "", "<GetProfiles/>");
  CHECK(contains("NotAuthorized") && !contains("main"));
  ask_onvif("device", "a&amp;b", "<SystemReboot/>");
  CHECK(reply_code == 400 && contains("not implemented"));
  ask_onvif("device", "a&amp;b", "");
  CHECK(reply_code == 400);

  cfg.sub_codec = SUB_H264;
  ask_onvif("media", "a&amp;b", "<GetProfiles/>");
  CHECK(contains("token=\"main\"") && contains("token=\"sub\""));
  ask_onvif("media", "a&amp;b", "<GetStreamUri><ProfileToken> sub </ProfileToken></GetStreamUri>");
  CHECK(reply_code == 200 && contains("/sub</tt:Uri>"));
  cfg.sub_codec = !SUB_H264;
  ask_onvif("media", "a&amp;b", "<GetProfiles/>");
  CHECK(contains("token=\"main\"") && !contains("token=\"sub\""));
  ask_onvif("media", "a&amp;b", "<GetStreamUri><ProfileToken>sub</ProfileToken></GetStreamUri>");
  CHECK(reply_code == 400 && contains("No such profile"));
}

#define SEARCH(what)                                                                               \
  "<e:Envelope><e:Header><a:MessageID>uuid:7</a:MessageID></e:Header><e:Body>" what                \
  "</e:Body></e:Envelope>"

static int finds_us(const char *xml) {
  struct strbuf b = { 0 };
  int found = answer_search(xml, &b);
  reply_text[0] = 0;
  if (found) {
    snprintf(reply_text, sizeof reply_text, "%s", b.data);
    CHECK(is_well_formed(reply_text) && contains("<a:RelatesTo>uuid:7</a:RelatesTo>"));
  }
  free(b.data);
  return found;
}

static void test_onvif_search(void) {
  strcpy(cfg.name, "Front door");
  CHECK(finds_us(SEARCH("<d:Probe/>")));
  CHECK(contains("/name/Front%20door") && contains("<d:ProbeMatches>"));
  CHECK(finds_us(SEARCH("<Probe><Types>dp0:NetworkVideoTransmitter</Types><Scopes>"
                        "onvif://www.onvif.org/Profile/Streaming</Scopes></Probe>")));
  CHECK(finds_us(SEARCH("<Probe><Scopes>onvif://www.onvif.org/profile/</Scopes></Probe>")));
  CHECK(!finds_us(SEARCH("<Probe><Types>dp0:Printer</Types></Probe>")));
  CHECK(!finds_us(SEARCH("<Probe><Scopes>onvif://www.onvif.org/Prof</Scopes></Probe>")));
  CHECK(!finds_us(SEARCH("<Probe><Scopes>onvif://www.onvif.org/Profile/G</Scopes></Probe>")));
  CHECK(!finds_us(SEARCH("<d:Hello/>")));
  CHECK(!finds_us("<Envelope><Body><Probe/></Body></Envelope>")); /* no MessageID */

  char id[46], resolve[300];
  make_id(id);
  CHECK(strlen(id) == 45);
  snprintf(resolve, sizeof resolve, SEARCH("<Resolve><a:Address>%s</a:Address></Resolve>"), id);
  CHECK(finds_us(resolve) && contains("<d:ResolveMatches>"));
  CHECK(!finds_us(SEARCH("<Resolve><a:Address>urn:uuid:other</a:Address></Resolve>")));
}

static void test_onvif_broken_requests(void) {
  static const char *const whole[] = {
    SEARCH("<Probe><Types>a:Device</Types><Scopes>onvif://www.onvif.org/name</Scopes></Probe>"),
    SEARCH("<Resolve><a:Address>urn:uuid:1</a:Address></Resolve>"),
    SEARCH("<GetStreamUri><ProfileToken>main</ProfileToken></GetStreamUri>"),
  };
  static const char special[] = "<>:/ \n&";
  struct conn c = { .fd = -1 };
  srand(2);
  int rounds = 0;
  for (; rounds < 30000; rounds++) {
    const char *from = whole[rounds % 3];
    int len = rand() % 2 ? strlen(from) : rand() % (strlen(from) + 1);
    char *copy = malloc(len + 1); /* its own size, as above */
    memcpy(copy, from, len);
    copy[len] = 0;
    for (int changes = rand() % 6; changes && len; changes--)
      copy[rand() % len] = rand() % 3 ? special[rand() % 7] : rand();
    struct strbuf b = { 0 };
    answer_search(copy, &b);
    free(b.data);
    onvif_request(&c, "media", copy, 1);
    free(copy);
  }
  CHECK(rounds == 30000);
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
  test_mdns_names();
  test_mdns_questions();
  test_mdns_answers();
  test_mdns_conflicts();
  test_mdns_broken_packets();
  test_onvif_answers();
  test_onvif_search();
  test_onvif_broken_requests();
  printf("%d checks, %d failed\n", checks, failures);
  return failures != 0;
}
