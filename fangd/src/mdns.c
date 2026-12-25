/* Answers to "xiaofang.local" and lists the camera in Bonjour browsers (mDNS, RFC 6762,
   and DNS-SD, RFC 6763).

   Nobody hands out .local names. Each device asks three times whether a name is taken ("probing"),
   then tells everyone that it has the name ("announcing"), and from then on answers questions about
   it. If the name is taken, it tries the next one: xiaofang-2.

   What we own is a short, fixed list of records, so a set of them is simply one bit per record. */
#include "conn.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define INTERFACE         "wlan0"
#define MDNS_PORT         5353
#define MDNS_GROUP        "224.0.0.251"
#define RECORD_TTL        120  /* seconds that others may remember an answer */
#define OLD_CLIENT_TTL    10   /* the same for clients that know only ordinary DNS */
#define PACKETS_AT_ONCE   20   /* then the video is served again */
#define REPEAT_MS         1000 /* a record goes to everyone at most this often */
#define PROBE_INTERVAL_MS 250
#define MANY_CONFLICTS    15 /* then slow down, as the standard demands */
#define LAST_NAME_NUMBER  99

enum {
  TYPE_A = 1,
  TYPE_PTR = 12,
  TYPE_TXT = 16,
  TYPE_AAAA = 28,
  TYPE_SRV = 33,
  TYPE_NSEC = 47,
  TYPE_ANY = 255
};

enum { CLASS_IN = 1, CLASS_ANY = 255 };

#define CLASS_TOP_BIT                                                                              \
  0x8000 /* in a question: "answer me alone"; in an answer: "forget older ones" */
#define FLAG_RESPONSE 0x8000
#define FLAGS_ANSWER  0x8400 /* a response, and we are the authority */

/* ---- our records ---- */

enum record {
  HOST_A,    /* xiaofang.local is 192.168.1.50 */
  HOST_NSEC, /* it has no IPv6 address. Without this answer, Macs wait seconds for one. */
  HTTP_PTR,  /* there is an _http._tcp called "xiaofang" */
  HTTP_SRV,  /* it is on xiaofang.local, port 80 */
  HTTP_TXT,  /* and its path is / */
  HTTP_TYPE, /* there are services of the type _http._tcp */
  RTSP_PTR,
  RTSP_SRV,
  RTSP_TXT,
  RTSP_TYPE,
  NUM_RECORDS
};

#define BIT(record) (1u << (record))
#define ALL_RECORDS (BIT(NUM_RECORDS) - 1)
/* Many devices may have these. The others are ours alone. */
#define SHARED_RECORDS (BIT(HTTP_PTR) | BIT(RTSP_PTR) | BIT(HTTP_TYPE) | BIT(RTSP_TYPE))

struct name { /* as in packets: each part after a byte with its length, then a 0 */
  u8 bytes[256];
  int len;
};

struct service {
  struct name type, instance; /* _http._tcp.local, xiaofang._http._tcp.local */
  int port;
  const char *text;
};

enum { SERVICE_HTTP, SERVICE_RTSP };

static struct service services[2] = { { .text = "path=/" }, { .text = "path=/main" } };
static struct name host, all_types;
static struct in_addr address; /* 0 while there is none */
static struct in_addr netmask;
static char name_in_settings[sizeof cfg.name];
static int name_number = 1; /* 2 for xiaofang-2 */
static char host_text[64];  /* for people: xiaofang.local */

static const struct service *service_of(enum record r) {
  return &services[r >= RTSP_PTR ? SERVICE_RTSP : SERVICE_HTTP];
}

static const struct name *owner_of(enum record r) {
  switch (r) {
  case HOST_A:
  case HOST_NSEC:
    return &host;
  case HTTP_PTR:
  case RTSP_PTR:
    return &service_of(r)->type;
  case HTTP_TYPE:
  case RTSP_TYPE:
    return &all_types;
  default:
    return &service_of(r)->instance;
  }
}

static int type_of(enum record r) {
  switch (r) {
  case HOST_A:
    return TYPE_A;
  case HOST_NSEC:
    return TYPE_NSEC;
  case HTTP_SRV:
  case RTSP_SRV:
    return TYPE_SRV;
  case HTTP_TXT:
  case RTSP_TXT:
    return TYPE_TXT;
  default:
    return TYPE_PTR;
  }
}

/* What a PTR record points to. */
static const struct name *target_of(enum record r) {
  return r == HTTP_TYPE || r == RTSP_TYPE ? &service_of(r)->type : &service_of(r)->instance;
}

/* ---- names ---- */

static void add_label(struct name *n, const char *text, int len) {
  if (len < 1 || len > 63 || n->len + len + 2 > (int)sizeof n->bytes)
    return;
  n->bytes[n->len] = len;
  memcpy(n->bytes + n->len + 1, text, len);
  n->len += len + 1;
}

/* first: one label, which may contain dots, or null. rest: the others, separated by dots. */
static void make_name(struct name *n, const char *first, const char *rest) {
  n->len = 0;
  if (first)
    add_label(n, first, strlen(first));
  while (*rest) {
    int len = strcspn(rest, ".");
    add_label(n, rest, len);
    rest += len + (rest[len] == '.');
  }
  n->bytes[n->len++] = 0;
}

static u8 lower(u8 c) {
  return c >= 'A' && c <= 'Z' ? c + 32 : c;
}

static int same_name(const struct name *a, const struct name *b) {
  if (a->len != b->len)
    return 0;
  for (int i = 0; i < a->len; i++) /* the length bytes are below 'A' and so stay what they are */
    if (lower(a->bytes[i]) != lower(b->bytes[i]))
      return 0;
  return 1;
}

/* Host names allow only letters, digits and dashes: "Front door" becomes front-door. */
static void make_host_label(const char *name, char *out) { /* out is as large as name */
  int len = 0;
  for (; *name; name++) {
    u8 c = lower(*name);
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
      out[len++] = c;
    else if (len && out[len - 1] != '-')
      out[len++] = '-';
  }
  while (len && out[len - 1] == '-')
    len--;
  out[len] = 0;
}

static void make_names(void) {
  char label[sizeof cfg.name], host_label[48], instance[48];
  make_host_label(name_in_settings, label);
  const char *base = label[0] ? label : "xiaofang";
  const char *title = name_in_settings[0] ? name_in_settings : "xiaofang";
  if (name_number > 1) {
    snprintf(host_label, sizeof host_label, "%s-%d", base, name_number);
    snprintf(instance, sizeof instance, "%s (%d)", title, name_number);
  } else {
    snprintf(host_label, sizeof host_label, "%s", base);
    snprintf(instance, sizeof instance, "%s", title);
  }
  make_name(&host, host_label, "local");
  make_name(&all_types, 0, "_services._dns-sd._udp.local");
  make_name(&services[SERVICE_HTTP].type, 0, "_http._tcp.local");
  make_name(&services[SERVICE_RTSP].type, 0, "_rtsp._tcp.local");
  make_name(&services[SERVICE_HTTP].instance, instance, "_http._tcp.local");
  make_name(&services[SERVICE_RTSP].instance, instance, "_rtsp._tcp.local");
  snprintf(host_text, sizeof host_text, "%s.local", host_label);
}

/* ---- writing packets ---- */

struct packet {
  u8 data[1472]; /* what fits in one Ethernet frame */
  int len;
  int too_long;
};

static void put_bytes(struct packet *p, const void *data, int len) {
  if (p->len + len > (int)sizeof p->data) {
    p->too_long = 1;
    return;
  }
  memcpy(p->data + p->len, data, len);
  p->len += len;
}

static void put_u16(struct packet *p, u32 value) {
  u8 bytes[2] = { value >> 8, value };
  put_bytes(p, bytes, 2);
}

static void put_u32(struct packet *p, u32 value) {
  put_u16(p, value >> 16);
  put_u16(p, value);
}

static void put_name(struct packet *p, const struct name *n) {
  put_bytes(p, n->bytes, n->len);
}

static void put_header(struct packet *p, int id, int flags, int questions, int answers,
                       int authorities, int additionals) {
  p->len = p->too_long = 0;
  put_u16(p, id);
  put_u16(p, flags);
  put_u16(p, questions);
  put_u16(p, answers);
  put_u16(p, authorities);
  put_u16(p, additionals);
}

static void put_content(struct packet *p, enum record r) {
  switch (type_of(r)) {
  case TYPE_A:
    put_bytes(p, &address, 4);
    break;
  case TYPE_NSEC: /* "the only type here is A": block 0, 1 byte of bits, bit 1 */
    put_name(p, &host);
    put_bytes(p, "\0\1\x40", 3);
    break;
  case TYPE_SRV:
    put_u32(p, 0); /* priority, weight */
    put_u16(p, service_of(r)->port);
    put_name(p, &host);
    break;
  case TYPE_TXT: {
    u8 len = strlen(service_of(r)->text);
    put_bytes(p, &len, 1);
    put_bytes(p, service_of(r)->text, len);
    break;
  }
  default:
    put_name(p, target_of(r));
  }
}

static void put_record(struct packet *p, enum record r, u32 ttl, int class) {
  put_name(p, owner_of(r));
  put_u16(p, type_of(r));
  put_u16(p, class);
  put_u32(p, ttl);
  int len_at = p->len;
  put_u16(p, 0);
  put_content(p, r);
  if (p->too_long)
    return;
  int len = p->len - len_at - 2;
  p->data[len_at] = len >> 8;
  p->data[len_at + 1] = len;
}

static void put_records(struct packet *p, u32 records, u32 ttl, int for_old_client) {
  for (int r = 0; r < NUM_RECORDS; r++) {
    if (!(records & BIT(r)))
      continue;
    int replaces = !for_old_client && !(SHARED_RECORDS & BIT(r));
    put_record(p, r, ttl, CLASS_IN | (replaces ? CLASS_TOP_BIT : 0));
  }
}

static int count_bits(u32 bits) {
  int count = 0;
  for (; bits; bits &= bits - 1)
    count++;
  return count;
}

/* ---- reading packets: they come from anybody, so nothing in them is trusted ---- */

struct reader {
  const u8 *data;
  int len, pos;
  int failed; /* once set, everything read is 0 */
};

static u32 get_u16(struct reader *r) {
  if (r->failed || r->pos + 2 > r->len) {
    r->failed = 1;
    return 0;
  }
  r->pos += 2;
  return r->data[r->pos - 2] << 8 | r->data[r->pos - 1];
}

static u32 get_u32(struct reader *r) {
  u32 high = get_u16(r);
  return high << 16 | get_u16(r);
}

/* A name may end with a jump to an earlier place in the packet. Only jumps further back are
   followed, so a packet cannot send us in circles. */
static void get_name(struct reader *r, struct name *n) {
  int pos = r->pos, jumped = 0, limit = r->pos;
  n->len = 0;
  while (!r->failed) {
    if (pos >= r->len)
      break;
    int len = r->data[pos];
    if (len >= 0xc0) {
      if (pos + 2 > r->len)
        break;
      int target = (len & 0x3f) << 8 | r->data[pos + 1];
      if (!jumped)
        r->pos = pos + 2;
      jumped = 1;
      if (target >= limit)
        break;
      pos = limit = target;
      continue;
    }
    if (len > 63 || pos + 1 + len > r->len || n->len + len + 1 > (int)sizeof n->bytes)
      break;
    memcpy(n->bytes + n->len, r->data + pos, len + 1);
    n->len += len + 1;
    pos += len + 1;
    if (len == 0) {
      if (!jumped)
        r->pos = pos;
      return;
    }
  }
  r->failed = 1;
  n->len = 0;
}

struct foreign_record { /* one that somebody else sent */
  struct name owner;
  int type;
  u32 ttl;
  struct reader content;
};

static int get_record(struct reader *r,
                      struct foreign_record *f) { /* 0 at the end or if it is broken */
  get_name(r, &f->owner);
  f->type = get_u16(r);
  get_u16(r); /* class */
  f->ttl = get_u32(r);
  int len = get_u16(r);
  if (r->failed || r->pos + len > r->len) {
    r->failed = 1;
    return 0;
  }
  /* the data stays reachable from the start, for jumps */
  f->content = (struct reader){ .data = r->data, .len = r->pos + len, .pos = r->pos };
  r->pos += len;
  return 1;
}

struct header {
  int id, flags, questions, answers, authorities, additionals;
};

static struct header get_header(struct reader *r) {
  struct header h;
  h.id = get_u16(r);
  h.flags = get_u16(r);
  h.questions = get_u16(r);
  h.answers = get_u16(r);
  h.authorities = get_u16(r);
  h.additionals = get_u16(r);
  return h;
}

/* ---- answering ---- */

static u32 records_for_question(const struct name *name, int type, int class) {
  u32 found = 0;
  if (class != CLASS_IN && class != CLASS_ANY)
    return 0;
  for (int r = 0; r < NUM_RECORDS; r++)
    if ((type == TYPE_ANY || type == type_of(r)) && same_name(name, owner_of(r)))
      found |= BIT(r);
  if (!found && same_name(name, &host))
    found = BIT(HOST_NSEC); /* "there is no such thing" is an answer too */
  return found;
}

/* Records that whoever asked will want to know next. */
static u32 useful_with(u32 answers) {
  u32 extra = 0;
  if (answers & BIT(HTTP_PTR))
    extra |= BIT(HTTP_SRV) | BIT(HTTP_TXT);
  if (answers & BIT(RTSP_PTR))
    extra |= BIT(RTSP_SRV) | BIT(RTSP_TXT);
  if ((answers | extra) & (BIT(HTTP_SRV) | BIT(RTSP_SRV) | BIT(HOST_A) | BIT(HOST_NSEC)))
    extra |= BIT(HOST_A) | BIT(HOST_NSEC);
  return extra & ~answers;
}

/* Browsers list the shared records they know already, so that not everybody answers again. */
static u32 already_known(struct reader *r, int count) {
  u32 known = 0;
  struct foreign_record f;
  while (count-- > 0 && get_record(r, &f)) {
    struct name target;
    if (f.type != TYPE_PTR || f.ttl < RECORD_TTL / 2)
      continue;
    get_name(&f.content, &target);
    for (int i = 0; i < NUM_RECORDS; i++)
      if (SHARED_RECORDS & BIT(i) && same_name(&f.owner, owner_of(i)) &&
          same_name(&target, target_of(i)))
        known |= BIT(i);
  }
  return known;
}

struct question_result {
  u32 answers;
  int is_probe;          /* the sender wants to take a name */
  int alone;             /* it wants the answer for itself only */
  int id, num_questions; /* to repeat them to an old client */
  int questions_end;
};

static struct question_result read_questions(const u8 *data, int len) {
  struct question_result result = { .alone = 1 };
  struct reader r = { .data = data, .len = len };
  struct header h = get_header(&r);
  for (int i = 0; i < h.questions && !r.failed; i++) {
    struct name name;
    get_name(&r, &name);
    int type = get_u16(&r), class = get_u16(&r);
    if (r.failed)
      break;
    result.answers |= records_for_question(&name, type, class & ~CLASS_TOP_BIT);
    if (!(class & CLASS_TOP_BIT))
      result.alone = 0;
  }
  result.id = h.id;
  result.num_questions = h.questions;
  result.questions_end = r.pos;
  result.is_probe = h.authorities > 0;
  if (r.failed)
    result.answers = 0;
  else if (h.answers)
    result.answers &= ~already_known(&r, h.answers);
  return result;
}

static void build_answer(struct packet *p, u32 answers, u32 ttl) {
  u32 extra = ttl ? useful_with(answers) : 0;
  put_header(p, 0, FLAGS_ANSWER, 0, count_bits(answers), 0, count_bits(extra));
  put_records(p, answers, ttl, 0);
  put_records(p, extra, ttl, 0);
}

/* An ordinary DNS client, such as dig, expects its question back, and does not know the top bit. */
static void build_answer_for_old_client(struct packet *p, const struct question_result *q,
                                        const u8 *query) {
  put_header(p, q->id, FLAGS_ANSWER, q->num_questions, count_bits(q->answers), 0, 0);
  put_bytes(p, query + 12,
            q->questions_end - 12); /* at the same place, so jumps in it stay right */
  put_records(p, q->answers, OLD_CLIENT_TTL, 1);
}

/* ---- the socket ---- */

static int mdns_fd = -1;
static u32 last_sent[NUM_RECORDS]; /* to everyone, now_ms() */

static void send_packet(const struct packet *p, const struct sockaddr_in *to) {
  if (p->too_long)
    return;
  if (sendto(mdns_fd, p->data, p->len, MSG_DONTWAIT | MSG_NOSIGNAL, (const struct sockaddr *)to,
             sizeof *to) < 0) {
    /* the network is down or busy: whoever asked will ask again */
  }
}

static void send_to_all(const struct packet *p) {
  struct sockaddr_in group = { .sin_family = AF_INET, .sin_port = htons(MDNS_PORT) };
  group.sin_addr.s_addr = inet_addr(MDNS_GROUP);
  send_packet(p, &group);
}

static void announce(u32 ttl) { /* 0: "forget these" */
  struct packet p;
  build_answer(&p, ALL_RECORDS, ttl);
  send_to_all(&p);
}

int mdns_open(int http_port, int rtsp_port) {
  services[SERVICE_HTTP].port = http_port;
  services[SERVICE_RTSP].port = rtsp_port;
  mdns_fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (mdns_fd < 0)
    return -1;
  int on = 1, off = 0, hops = 255;
  fcntl(mdns_fd, F_SETFD, FD_CLOEXEC);
  fcntl(mdns_fd, F_SETFL, O_NONBLOCK);
  setsockopt(mdns_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
  setsockopt(mdns_fd, IPPROTO_IP, IP_MULTICAST_LOOP, &off, sizeof off);
  setsockopt(mdns_fd, IPPROTO_IP, IP_MULTICAST_TTL, &hops, sizeof hops);
  setsockopt(mdns_fd, IPPROTO_IP, IP_TTL, &hops, sizeof hops);
  struct sockaddr_in any = { .sin_family = AF_INET, .sin_port = htons(MDNS_PORT) };
  if (bind(mdns_fd, (struct sockaddr *)&any, sizeof any)) {
    log_msg("mdns: port %d: %s, so there is no .local name", MDNS_PORT, strerror(errno));
    close(mdns_fd);
    mdns_fd = -1;
  }
  return mdns_fd;
}

static void join_group(void) {
  struct ip_mreqn group = { .imr_ifindex = if_nametoindex(INTERFACE) };
  group.imr_multiaddr.s_addr = inet_addr(MDNS_GROUP);
  setsockopt(mdns_fd, IPPROTO_IP, IP_DROP_MEMBERSHIP, &group, sizeof group);
  if (setsockopt(mdns_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &group, sizeof group) ||
      setsockopt(mdns_fd, IPPROTO_IP, IP_MULTICAST_IF, &group, sizeof group))
    log_msg("mdns: cannot join the group: %s", strerror(errno));
}

static struct in_addr interface_setting(unsigned long request) { /* 0 if there is none */
  struct ifreq r;
  memset(&r, 0, sizeof r);
  strcpy(r.ifr_name, INTERFACE);
  if (ioctl(mdns_fd, request, &r))
    return (struct in_addr){ 0 };
  return ((struct sockaddr_in *)&r.ifr_addr)->sin_addr;
}

/* ---- claiming the name ---- */

enum step { PROBE_1, PROBE_2, PROBE_3, ANNOUNCE_1, ANNOUNCE_2, NAME_IS_OURS };
static enum step step;
static u64 next_step_at;
static int conflicts;

static void start_probing(int delay_ms) {
  step = PROBE_1;
  next_step_at = now_ms() + delay_ms;
}

static int
short_random_delay(void) { /* so that cameras switched on together do not all ask at once */
  u8 random;
  random_bytes(&random, 1);
  return random;
}

/* "Does anybody have these names? I would like to use them like this." */
static void send_probe(void) {
  const struct name *names[] = { &host, &services[SERVICE_HTTP].instance,
                                 &services[SERVICE_RTSP].instance };
  u32 wanted = BIT(HOST_A) | BIT(HTTP_SRV) | BIT(RTSP_SRV);
  struct packet p;
  put_header(&p, 0, 0, 3, 0, count_bits(wanted), 0);
  for (int i = 0; i < 3; i++) {
    put_name(&p, names[i]);
    put_u16(&p, TYPE_ANY);
    put_u16(&p, CLASS_IN);
  }
  put_records(&p, wanted, RECORD_TTL, 1);
  send_to_all(&p);
}

static void handle_conflict(void) {
  int delay = ++conflicts > MANY_CONFLICTS ? 5000 : short_random_delay();
  if (step >= ANNOUNCE_1) { /* we had it: ask again first, it may be a mistake */
    start_probing(delay);
    return;
  }
  name_number = name_number < LAST_NAME_NUMBER ? name_number + 1 : 2;
  make_names();
  log_msg("mdns: the name is taken, trying %s", host_text);
  start_probing(delay);
}

/* Does this record of somebody else mean that they use one of our names? */
static int is_conflict(struct foreign_record *f) {
  if (!f->ttl)
    return 0; /* they are giving it up */
  if (same_name(&f->owner, &host)) {
    if (f->type == TYPE_AAAA)
      return 1; /* we have no such address, so it is another device */
    return f->type == TYPE_A && f->content.pos + 4 == f->content.len &&
           memcmp(f->content.data + f->content.pos, &address, 4) != 0;
  }
  for (int i = 0; i < 2; i++) {
    if (f->type != TYPE_SRV || !same_name(&f->owner, &services[i].instance))
      continue;
    struct name target;
    get_u32(&f->content); /* priority, weight */
    get_u16(&f->content); /* port */
    get_name(&f->content, &target);
    return !f->content.failed && !same_name(&target, &host);
  }
  return 0;
}

static void handle_response(const u8 *data, int len) {
  struct reader r = { .data = data, .len = len };
  struct header h = get_header(&r);
  if (h.questions) /* not allowed in a multicast response */
    return;
  struct foreign_record f;
  int count = h.answers + h.authorities + h.additionals;
  while (count-- > 0 && get_record(&r, &f)) {
    if (is_conflict(&f)) {
      handle_conflict();
      return;
    }
  }
}

/* Two devices may probe for the same name at the same moment. The one with the higher address wins,
   and the other waits a second. By then the winner has the name, and says so. */
static int loses_against(const u8 *data, int len) {
  struct reader r = { .data = data, .len = len };
  struct header h = get_header(&r);
  for (int i = 0; i < h.questions && !r.failed; i++) {
    struct name name;
    get_name(&r, &name);
    get_u32(&r); /* type, class */
  }
  struct foreign_record f;
  int count = h.answers + h.authorities;
  while (count-- > 0 && get_record(&r, &f))
    if (f.type == TYPE_A && same_name(&f.owner, &host) && f.content.pos + 4 == f.content.len)
      return memcmp(f.content.data + f.content.pos, &address, 4) > 0;
  return 0;
}

/* ---- the parts that net.c calls ---- */

static u32 without_recent(u32 records, int interval_ms) {
  u32 now = now_ms();
  for (int r = 0; r < NUM_RECORDS; r++) {
    if (!(records & BIT(r)))
      continue;
    if (last_sent[r] && now - last_sent[r] < (u32)interval_ms)
      records &= ~BIT(r);
    else
      last_sent[r] = now | 1; /* 0 means never */
  }
  return records;
}

static void handle_query(const u8 *data, int len, const struct sockaddr_in *from) {
  if (step < ANNOUNCE_1) { /* the name is not ours yet */
    if (loses_against(data, len))
      start_probing(1000);
    return;
  }
  struct question_result q = read_questions(data, len);
  if (!q.answers)
    return;
  struct packet p;
  if (from->sin_port != htons(MDNS_PORT)) {
    build_answer_for_old_client(&p, &q, data);
    send_packet(&p, from);
  } else if (q.alone) {
    build_answer(&p, q.answers, RECORD_TTL);
    send_packet(&p, from);
  } else {
    /* a probe must be answered quickly, or the other device takes our name */
    u32 answers = without_recent(q.answers, q.is_probe ? PROBE_INTERVAL_MS : REPEAT_MS);
    if (!answers)
      return;
    build_answer(&p, answers, RECORD_TTL);
    send_to_all(&p);
  }
}

void mdns_receive(void) {
  for (int i = 0; i < PACKETS_AT_ONCE; i++) {
    u8 data[1500];
    struct sockaddr_in from;
    socklen_t from_len = sizeof from;
    int len =
        recvfrom(mdns_fd, data, sizeof data, MSG_DONTWAIT, (struct sockaddr *)&from, &from_len);
    if (len < 0)
      return;
    /* Local network only: nobody outside may ask, or use us to flood others with answers. */
    int is_local = !((from.sin_addr.s_addr ^ address.s_addr) & netmask.s_addr);
    if (len < 12 || !address.s_addr || !is_local || from.sin_addr.s_addr == address.s_addr)
      continue;
    if (!(data[2] & FLAG_RESPONSE >> 8))
      handle_query(data, len, &from);
    else if (from.sin_port == htons(MDNS_PORT))
      handle_response(data, len);
  }
}

static void follow_settings(void) { /* after a new camera name */
  if (!strcmp(name_in_settings, cfg.name))
    return;
  if (address.s_addr && step >= ANNOUNCE_1)
    announce(0);
  strcpy(name_in_settings, cfg.name);
  name_number = 1;
  make_names();
  start_probing(short_random_delay());
}

static void follow_address(void) { /* DHCP may take a while, or give another one later */
  struct in_addr now = interface_setting(SIOCGIFADDR);
  if (now.s_addr == address.s_addr)
    return;
  address = now;
  netmask = interface_setting(SIOCGIFNETMASK);
  if (!address.s_addr)
    return;
  join_group();
  start_probing(short_random_delay());
}

void mdns_every_second(void) {
  if (mdns_fd < 0)
    return;
  follow_settings();
  follow_address();
}

void mdns_run(u64 now) {
  if (mdns_fd < 0 || !address.s_addr || step == NAME_IS_OURS || now < next_step_at)
    return;
  if (step <= PROBE_3) {
    send_probe();
    next_step_at = now + PROBE_INTERVAL_MS;
  } else {
    announce(RECORD_TTL);
    next_step_at = now + 1000;
  }
  step++;
  if (step == NAME_IS_OURS) {
    conflicts = 0;
    log_msg("mdns: this camera is %s", host_text);
  }
}

const char *mdns_host_name(void) {
  return mdns_fd >= 0 && address.s_addr && step >= ANNOUNCE_1 ? host_text : "";
}
