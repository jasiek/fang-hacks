/* ONVIF: how Home Assistant and video recorders find the camera, and learn the
   addresses of its streams.

   It has two parts. WS-Discovery answers "which cameras are there?", which is sent to everyone in
   the network. After that come questions over HTTP. Both are written in SOAP, which is XML with a
   Header and a Body.

   Nothing here can change the camera or show its picture: the answers are descriptions. ONVIF has a
   login of its own, but checking it takes the password in readable form, and we only keep a hash.
   So we check the user name, to remind people to fill it in. What protects the picture is the login
   of RTSP and HTTP. */
#include "conn.h"
#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>

/* ---- writing XML ---- */

static void add(struct strbuf *b, const char *text) {
  strbuf_add(b, text, strlen(text));
}

static void add_escaped(struct strbuf *b, const char *text) {
  for (; *text; text++) {
    if (*text == '&')
      add(b, "&amp;");
    else if (*text == '<')
      add(b, "&lt;");
    else if (*text == '>')
      add(b, "&gt;");
    else
      strbuf_add(b, text, 1);
  }
}

/* ---- reading XML: only as much as these requests need ---- */

/* Every sender picks its own prefixes, as in <d:Probe> or <wsd:Probe>, so names are compared
   without them. */
static int tag_is(const char *tag, const char *name) { /* tag: after the '<' */
  int len = strcspn(tag, " \t\r\n/>");
  const char *colon = memchr(tag, ':', len);
  if (colon) {
    len -= colon + 1 - tag;
    tag = colon + 1;
  }
  return len == (int)strlen(name) && !memcmp(tag, name, len);
}

/* Returns what follows the first opening tag with this name, or null. */
static const char *find_element(const char *xml, const char *name) {
  for (const char *p = strchr(xml, '<'); p; p = strchr(p + 1, '<')) {
    if (!tag_is(p + 1, name))
      continue;
    const char *end = strchr(p, '>');
    return end ? end + 1 : 0;
  }
  return 0;
}

/* Copies the text of an element, still escaped. Returns 0 if it is missing, empty or too long. */
static int get_text(const char *xml, const char *name, char *out, int cap) {
  out[0] = 0;
  const char *text = find_element(xml, name);
  if (!text)
    return 0;
  text += strspn(text, " \t\r\n");
  int len = strcspn(text, "<");
  while (len && strchr(" \t\r\n", text[len - 1]))
    len--;
  if (!len || len >= cap)
    return 0;
  memcpy(out, text, len);
  out[len] = 0;
  return 1;
}

/* The first element in the Body says what is wanted, such as GetProfiles. */
static int get_operation(const char *xml, char *out, int cap) {
  const char *body = find_element(xml, "Body");
  const char *tag = body ? strchr(body, '<') : 0;
  if (!tag)
    return 0;
  tag++;
  int len = strcspn(tag, " \t\r\n/>");
  const char *colon = memchr(tag, ':', len);
  if (colon) {
    len -= colon + 1 - tag;
    tag = colon + 1;
  }
  if (!len || len >= cap)
    return 0;
  memcpy(out, tag, len);
  out[len] = 0;
  return 1;
}

/* ---- who we are ---- */

#define SCOPE "onvif://www.onvif.org/"

enum { NUM_SCOPES = 6, SCOPE_LEN = 160 };

static void format_mac(char out[18]) {
  const u8 *m = lan.mac;
  sprintf(out, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
}

static void
make_id(char out[46]) { /* never changes, so others recognize the camera at any address */
  char mac[18], h[33];
  format_mac(mac);
  md5_hex_printf(h, "fangd %s", mac);
  sprintf(out, "urn:uuid:%.8s-%.4s-3%.3s-8%.3s-%.12s", h, h + 8, h + 13, h + 17, h + 20);
}

/* Scopes are labels in the form of addresses. Searches can ask for them, and Home Assistant takes
   the name, the model and the MAC address from them. */
static void make_scopes(char scopes[NUM_SCOPES][SCOPE_LEN]) {
  char mac[18];
  format_mac(mac);
  strcpy(scopes[0], SCOPE "type/NetworkVideoTransmitter");
  strcpy(scopes[1], SCOPE "type/video_encoder");
  strcpy(scopes[2], SCOPE "Profile/Streaming");
  strcpy(scopes[3], SCOPE "hardware/XiaoFang");
  sprintf(scopes[4], SCOPE "MAC/%s", mac);
  char *out = scopes[5] + sprintf(scopes[5], SCOPE "name/");
  for (const char *p = cfg.name[0] ? cfg.name : "xiaofang"; *p; p++) {
    u8 c = *p;
    int plain = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                strchr("-_.", c);
    out += sprintf(out, plain ? "%c" : "%%%02X", c);
  }
}

/* ---- WS-Discovery ---- */

#define DISCOVERY_PORT     3702
#define DISCOVERY_GROUP    "239.255.255.250"
#define DISCOVERY_HOPS     4
#define SEARCHES_AT_ONCE   10
#define MEMBERSHIP_SECONDS 60
#define DISCOVERY          "http://schemas.xmlsoap.org/ws/2005/04/discovery"
#define ADDRESSING         "http://schemas.xmlsoap.org/ws/2004/08/addressing"

static int discovery_fd = -1, discovery_http_port;

int onvif_open(int http_port) {
  discovery_http_port = http_port;
  discovery_fd = lan_open(DISCOVERY_PORT, DISCOVERY_HOPS);
  if (discovery_fd < 0)
    log_msg("onvif: port %d: %s, so searches will not find the camera", DISCOVERY_PORT,
            strerror(errno));
  return discovery_fd;
}

static int scope_matches(const char *ours, const char *wanted, int len) {
  while (len && wanted[len - 1] == '/')
    len--;
  return !strncasecmp(ours, wanted, len) && (!ours[len] || ours[len] == '/');
}

/* A search may name types and scopes, separated by spaces. We must have all of them. */
static int search_matches(const char *probe) {
  char types[300], wanted[600], scopes[NUM_SCOPES][SCOPE_LEN];
  char *rest;
  get_text(probe, "Types", types, sizeof types);
  for (char *type = strtok_r(types, " \t\r\n", &rest); type; type = strtok_r(0, " \t\r\n", &rest))
    if (!tag_is(type, "NetworkVideoTransmitter") && !tag_is(type, "Device"))
      return 0;

  make_scopes(scopes);
  get_text(probe, "Scopes", wanted, sizeof wanted);
  for (char *scope = strtok_r(wanted, " \t\r\n", &rest); scope;
       scope = strtok_r(0, " \t\r\n", &rest)) {
    int found = 0;
    for (int i = 0; i < NUM_SCOPES; i++)
      found |= scope_matches(scopes[i], scope, strlen(scope));
    if (!found)
      return 0;
  }
  return 1;
}

static void add_discovery_header(struct strbuf *b, const char *action, const char *to,
                                 const char *relates_to) {
  static u32 number;
  u32 r[4];
  random_bytes(r, sizeof r);
  add(b,
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
      "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" xmlns:a=\"" ADDRESSING "\" "
      "xmlns:d=\"" DISCOVERY "\" xmlns:dn=\"http://www.onvif.org/ver10/network/wsdl\">");
  strbuf_printf(b, "<s:Header><a:MessageID>urn:uuid:%08x-%04x-4%03x-8%03x-%08x%04x</a:MessageID>",
                r[0], r[1] >> 16, r[1] & 0xfff, r[2] >> 20, r[3], r[2] & 0xffff);
  if (relates_to)
    strbuf_printf(b, "<a:RelatesTo>%s</a:RelatesTo>", relates_to);
  strbuf_printf(b,
                "<a:To>%s</a:To><a:Action>" DISCOVERY "/%s</a:Action>"
                "<d:AppSequence InstanceId=\"1\" MessageNumber=\"%u\"/></s:Header>",
                to, action, ++number);
}

static void add_discovery_match(struct strbuf *b) {
  char id[46], scopes[NUM_SCOPES][SCOPE_LEN];
  make_id(id);
  make_scopes(scopes);
  strbuf_printf(b,
                "<a:EndpointReference><a:Address>%s</a:Address></a:EndpointReference>"
                "<d:Types>dn:NetworkVideoTransmitter</d:Types><d:Scopes>",
                id);
  for (int i = 0; i < NUM_SCOPES; i++)
    strbuf_printf(b, "%s%s", i ? " " : "", scopes[i]);
  strbuf_printf(b,
                "</d:Scopes><d:XAddrs>http://%s:%d/onvif/device_service</d:XAddrs>"
                "<d:MetadataVersion>1</d:MetadataVersion>",
                inet_ntoa(lan.address), discovery_http_port);
}

/* Returns 1 and the answer if this is a search that we match. */
static int answer_search(const char *xml, struct strbuf *b) {
  char operation[16], message_id[128];
  if (!get_operation(xml, operation, sizeof operation) ||
      !get_text(xml, "MessageID", message_id, sizeof message_id))
    return 0;
  const char *kind; /* Resolve asks where a camera is now that was found before */
  if (!strcmp(operation, "Probe")) {
    kind = "Probe";
    if (!search_matches(find_element(xml, "Body")))
      return 0;
  } else if (!strcmp(operation, "Resolve")) {
    char id[46], wanted[80];
    kind = "Resolve";
    make_id(id);
    if (!get_text(find_element(xml, "Body"), "Address", wanted, sizeof wanted) ||
        strcasecmp(id, wanted))
      return 0;
  } else {
    return 0;
  }
  char action[20];
  snprintf(action, sizeof action, "%sMatches", kind);
  add_discovery_header(b, action, ADDRESSING "/role/anonymous", message_id);
  strbuf_printf(b, "<s:Body><d:%sMatches><d:%sMatch>", kind, kind);
  add_discovery_match(b);
  strbuf_printf(b, "</d:%sMatch></d:%sMatches></s:Body></s:Envelope>", kind, kind);
  return 1;
}

static void send_discovery(const struct strbuf *b, const struct sockaddr_in *to) {
  if (sendto(discovery_fd, b->data, b->len, MSG_DONTWAIT | MSG_NOSIGNAL,
             (const struct sockaddr *)to, sizeof *to) < 0) {
    /* the network is down or busy: searches are repeated */
  }
}

void onvif_receive(void) {
  for (int i = 0; i < SEARCHES_AT_ONCE; i++) {
    char xml[4096];
    struct sockaddr_in from;
    socklen_t from_len = sizeof from;
    int len = recvfrom(discovery_fd, xml, sizeof xml - 1, MSG_DONTWAIT, (struct sockaddr *)&from,
                       &from_len);
    if (len < 0)
      return;
    if (!lan_is_neighbor(from.sin_addr))
      continue;
    xml[len] = 0;
    struct strbuf answer = { 0 };
    if (answer_search(xml, &answer))
      send_discovery(&answer, &from);
    free(answer.data);
  }
}

static void say_hello(void) { /* for programs that wait for new cameras instead of searching */
  struct sockaddr_in group = { .sin_family = AF_INET, .sin_port = htons(DISCOVERY_PORT) };
  group.sin_addr.s_addr = inet_addr(DISCOVERY_GROUP);
  struct strbuf b = { 0 };
  add_discovery_header(&b, "Hello", "urn:schemas-xmlsoap-org:ws:2005:04:discovery", 0);
  add(&b, "<s:Body><d:Hello>");
  add_discovery_match(&b);
  add(&b, "</d:Hello></s:Body></s:Envelope>");
  send_discovery(&b, &group);
  free(b.data);
}

void onvif_every_second(void) {
  static struct in_addr known_address;
  static int seconds;
  if (discovery_fd < 0 || !lan.address.s_addr)
    return;
  if (known_address.s_addr != lan.address.s_addr) {
    known_address = lan.address;
    seconds = 0;
    lan_join(discovery_fd, DISCOVERY_GROUP);
    say_hello();
  }
  if (seconds++ % MEMBERSHIP_SECONDS == 0)
    lan_report_membership(DISCOVERY_GROUP);
}

/* ---- questions over HTTP ---- */

struct call {
  const char *xml;   /* the request */
  struct strbuf *b;  /* the answer */
  const char *error; /* set if there is none */
  char ip[16];       /* our address as the client sees it */
  int port;
};

static void get_time(struct call *c) {
  time_t now = time(0);
  struct tm utc, local;
  gmtime_r(&now, &utc);
  localtime_r(&now, &local);
  strbuf_printf(c->b,
                "<tds:SystemDateAndTime><tt:DateTimeType>NTP</tt:DateTimeType>"
                "<tt:DaylightSavings>%s</tt:DaylightSavings><tt:TimeZone><tt:TZ>",
                local.tm_isdst > 0 ? "true" : "false");
  add_escaped(c->b, cfg.timezone[0] ? cfg.timezone : "UTC0");
  strbuf_printf(
      c->b,
      "</tt:TZ></tt:TimeZone><tt:UTCDateTime>"
      "<tt:Time><tt:Hour>%d</tt:Hour><tt:Minute>%d</tt:Minute><tt:Second>%d</tt:Second></tt:Time>"
      "<tt:Date><tt:Year>%d</tt:Year><tt:Month>%d</tt:Month><tt:Day>%d</tt:Day></tt:Date>"
      "</tt:UTCDateTime></tds:SystemDateAndTime>",
      utc.tm_hour, utc.tm_min, utc.tm_sec, utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday);
}

static void get_device_information(struct call *c) {
  char mac[18];
  format_mac(mac);
  strbuf_printf(c->b,
                "<tds:Manufacturer>fangd</tds:Manufacturer><tds:Model>XiaoFang</tds:Model>"
                "<tds:FirmwareVersion>" VERSION "</tds:FirmwareVersion>"
                "<tds:SerialNumber>%s</tds:SerialNumber><tds:HardwareId>SN98600</tds:HardwareId>",
                mac);
}

static void get_capabilities(struct call *c) {
  strbuf_printf(
      c->b,
      "<tds:Capabilities><tt:Device><tt:XAddr>http://%s:%d/onvif/device_service</tt:XAddr></"
      "tt:Device>"
      "<tt:Media><tt:XAddr>http://%s:%d/onvif/media_service</tt:XAddr><tt:StreamingCapabilities>"
      "<tt:RTPMulticast>false</tt:RTPMulticast><tt:RTP_TCP>true</tt:RTP_TCP>"
      "<tt:RTP_RTSP_TCP>true</tt:RTP_RTSP_TCP></tt:StreamingCapabilities></tt:Media></"
      "tds:Capabilities>",
      c->ip, c->port, c->ip, c->port);
}

static void get_services(struct call *c) {
  static const char *const names[] = { "device", "media" };
  for (int i = 0; i < 2; i++)
    strbuf_printf(
        c->b,
        "<tds:Service><tds:Namespace>http://www.onvif.org/ver10/%s/wsdl</tds:Namespace>"
        "<tds:XAddr>http://%s:%d/onvif/%s_service</tds:XAddr>"
        "<tds:Version><tt:Major>2</tt:Major><tt:Minor>0</tt:Minor></tds:Version></tds:Service>",
        names[i], c->ip, c->port, names[i]);
}

static void get_device_service_capabilities(struct call *c) {
  add(c->b, "<tds:Capabilities><tds:Network/><tds:Security UsernameToken=\"true\"/><tds:System/>"
            "</tds:Capabilities>");
}

static void get_network_interfaces(struct call *c) {
  char mac[18];
  format_mac(mac);
  int prefix_len = 0;
  for (u32 mask = ntohl(lan.netmask.s_addr); mask; mask <<= 1)
    prefix_len++;
  strbuf_printf(
      c->b,
      "<tds:NetworkInterfaces token=\"wlan0\"><tt:Enabled>true</tt:Enabled>"
      "<tt:Info><tt:Name>wlan0</tt:Name><tt:HwAddress>%s</tt:HwAddress><tt:MTU>1500</tt:MTU></"
      "tt:Info>"
      "<tt:IPv4><tt:Enabled>true</tt:Enabled><tt:Config><tt:FromDHCP><tt:Address>%s</tt:Address>"
      "<tt:PrefixLength>%d</tt:PrefixLength></tt:FromDHCP><tt:DHCP>true</tt:DHCP></tt:Config></"
      "tt:IPv4>"
      "</tds:NetworkInterfaces>",
      mac, inet_ntoa(lan.address), prefix_len);
}

static void get_scopes(struct call *c) {
  char scopes[NUM_SCOPES][SCOPE_LEN];
  make_scopes(scopes);
  for (int i = 0; i < NUM_SCOPES; i++)
    strbuf_printf(
        c->b,
        "<tds:Scopes><tt:ScopeDef>Fixed</tt:ScopeDef><tt:ScopeItem>%s</tt:ScopeItem></tds:Scopes>",
        scopes[i]);
}

static void get_media_service_capabilities(struct call *c) {
  add(c->b,
      "<trt:Capabilities SnapshotUri=\"true\"><trt:ProfileCapabilities "
      "MaximumNumberOfProfiles=\"2\"/>"
      "<trt:StreamingCapabilities RTPMulticast=\"false\" RTP_TCP=\"true\" RTP_RTSP_TCP=\"true\"/>"
      "</trt:Capabilities>");
}

static void get_video_sources(struct call *c) {
  add(c->b,
      "<trt:VideoSources token=\"sensor\"><tt:Framerate>30</tt:Framerate><tt:Resolution>"
      "<tt:Width>1920</tt:Width><tt:Height>1080</tt:Height></tt:Resolution></trt:VideoSources>");
}

/* A profile is a stream with its settings. RTSP has the substream only as H.264. */
static const char *const profile_tokens[NUM_VIDEO_STREAMS] = { "main", "sub" };

static int has_profile(int stream) {
  return stream == STREAM_MAIN || cfg.sub_codec == SUB_H264;
}

static void
add_stream_end(struct strbuf *b) { /* required by the standard, though we have no multicast */
  add(b, "<tt:Multicast><tt:Address><tt:Type>IPv4</tt:Type><tt:IPv4Address>0.0.0.0</tt:IPv4Address>"
         "</tt:Address><tt:Port>0</tt:Port><tt:TTL>0</tt:TTL><tt:AutoStart>false</tt:AutoStart></"
         "tt:Multicast>"
         "<tt:SessionTimeout>PT60S</tt:SessionTimeout>");
}

static void add_profile(struct strbuf *b, const char *element, int stream) {
  const char *token = profile_tokens[stream];
  int is_sub = stream == STREAM_SUB, halvings = is_sub ? cfg.sub_size + 1 : cfg.main_size;
  int fps = is_sub ? cfg.sub_fps : cfg.main_fps;
  strbuf_printf(b,
                "<trt:%s token=\"%s\" fixed=\"true\"><tt:Name>%s</tt:Name>"
                "<tt:VideoSourceConfiguration "
                "token=\"sensor\"><tt:Name>sensor</tt:Name><tt:UseCount>2</tt:UseCount>"
                "<tt:SourceToken>sensor</tt:SourceToken><tt:Bounds x=\"0\" y=\"0\" width=\"1920\" "
                "height=\"1080\"/>"
                "</tt:VideoSourceConfiguration>",
                element, token, token);
  if (audio_available)
    add(b, "<tt:AudioSourceConfiguration token=\"microphone\"><tt:Name>microphone</tt:Name>"
           "<tt:UseCount>2</tt:UseCount><tt:SourceToken>microphone</tt:SourceToken></"
           "tt:AudioSourceConfiguration>");
  strbuf_printf(
      b,
      "<tt:VideoEncoderConfiguration token=\"%s\"><tt:Name>%s</tt:Name><tt:UseCount>1</tt:UseCount>"
      "<tt:Encoding>H264</tt:Encoding><tt:Resolution><tt:Width>%d</tt:Width><tt:Height>%d</"
      "tt:Height>"
      "</tt:Resolution><tt:Quality>5</tt:Quality><tt:RateControl><tt:FrameRateLimit>%d</"
      "tt:FrameRateLimit>"
      "<tt:EncodingInterval>1</tt:EncodingInterval><tt:BitrateLimit>%d</tt:BitrateLimit></"
      "tt:RateControl>"
      "<tt:H264><tt:GovLength>%d</tt:GovLength><tt:H264Profile>High</tt:H264Profile></tt:H264>",
      token, token, 1920 >> halvings, 1080 >> halvings, fps, is_sub ? cfg.sub_kbps : cfg.main_kbps,
      fps * cfg.main_key_interval);
  add_stream_end(b);
  add(b, "</tt:VideoEncoderConfiguration>");
  if (audio_available) {
    add(b, "<tt:AudioEncoderConfiguration token=\"microphone\"><tt:Name>microphone</tt:Name>"
           "<tt:UseCount>2</tt:UseCount><tt:Encoding>G711</tt:Encoding><tt:Bitrate>64</tt:Bitrate>"
           "<tt:SampleRate>8</tt:SampleRate>");
    add_stream_end(b);
    add(b, "</tt:AudioEncoderConfiguration>");
  }
  strbuf_printf(b, "</trt:%s>", element);
}

static void get_profiles(struct call *c) {
  for (int stream = 0; stream < NUM_VIDEO_STREAMS; stream++)
    if (has_profile(stream))
      add_profile(c->b, "Profiles", stream);
}

static int wanted_profile(struct call *c) { /* -1 and an error if there is no such profile */
  char token[16];
  get_text(find_element(c->xml, "Body"), "ProfileToken", token, sizeof token);
  for (int stream = 0; stream < NUM_VIDEO_STREAMS; stream++)
    if (has_profile(stream) && !strcmp(token, profile_tokens[stream]))
      return stream;
  c->error = "No such profile";
  return -1;
}

static void get_profile(struct call *c) {
  int stream = wanted_profile(c);
  if (stream >= 0)
    add_profile(c->b, "Profile", stream);
}

static void add_uri_end(struct strbuf *b) {
  add(b, "</tt:Uri><tt:InvalidAfterConnect>false</tt:InvalidAfterConnect>"
         "<tt:InvalidAfterReboot>false</tt:InvalidAfterReboot><tt:Timeout>PT0S</tt:Timeout></"
         "trt:MediaUri>");
}

static void get_stream_uri(struct call *c) {
  int stream = wanted_profile(c);
  if (stream < 0)
    return;
  strbuf_printf(c->b, "<trt:MediaUri><tt:Uri>rtsp://%s:%d/%s", c->ip, cfg.rtsp_port,
                profile_tokens[stream]);
  add_uri_end(c->b);
}

static void get_snapshot_uri(struct call *c) {
  if (wanted_profile(c) < 0)
    return;
  strbuf_printf(c->b, "<trt:MediaUri><tt:Uri>http://%s:%d/snapshot.jpg", c->ip, c->port);
  add_uri_end(c->b);
}

enum { FOR_ALL = 1 }; /* asked before the login */

static const struct operation {
  const char *service, *name;
  void (*handler)(struct call *c);
  int flags;
} operations[] = {
  { "device", "GetSystemDateAndTime", get_time, FOR_ALL },
  { "device", "GetCapabilities", get_capabilities, FOR_ALL },
  { "device", "GetServices", get_services, FOR_ALL },
  { "device", "GetServiceCapabilities", get_device_service_capabilities, FOR_ALL },
  { "device", "GetDeviceInformation", get_device_information, 0 },
  { "device", "GetNetworkInterfaces", get_network_interfaces, 0 },
  { "device", "GetScopes", get_scopes, 0 },
  { "media", "GetServiceCapabilities", get_media_service_capabilities, FOR_ALL },
  { "media", "GetVideoSources", get_video_sources, 0 },
  { "media", "GetProfiles", get_profiles, 0 },
  { "media", "GetProfile", get_profile, 0 },
  { "media", "GetStreamUri", get_stream_uri, 0 },
  { "media", "GetSnapshotUri", get_snapshot_uri, 0 },
};

#define NUM_OPERATIONS (sizeof operations / sizeof *operations)

static const struct operation *find_operation(const char *service, const char *name) {
  for (const struct operation *o = operations; o < operations + NUM_OPERATIONS; o++)
    if (!strcmp(o->service, service) && !strcmp(o->name, name))
      return o;
  return 0;
}

static int has_right_user(const char *xml) {
  char user[200];
  struct strbuf expected = { 0 };
  get_text(xml, "Username", user, sizeof user);
  add_escaped(&expected, cfg.user);
  int right = expected.data && !strcmp(user, expected.data);
  free(expected.data);
  return right;
}

static void start_envelope(struct strbuf *b) {
  add(b, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
         "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" "
         "xmlns:tds=\"http://www.onvif.org/ver10/device/wsdl\" "
         "xmlns:trt=\"http://www.onvif.org/ver10/media/wsdl\" "
         "xmlns:tt=\"http://www.onvif.org/ver10/schema\" "
         "xmlns:ter=\"http://www.onvif.org/ver10/error\"><s:Body>");
}

static void reply(struct conn *c, int code, const struct strbuf *b) {
  http_reply(c, code, "application/soap+xml; charset=utf-8", 0, b->data, b->len);
}

static void reply_fault(struct conn *c, const char *reason_code, const char *text) {
  struct strbuf b = { 0 };
  start_envelope(&b);
  strbuf_printf(
      &b,
      "<s:Fault><s:Code><s:Value>s:Sender</s:Value><s:Subcode><s:Value>ter:%s</s:Value></s:Subcode>"
      "</s:Code><s:Reason><s:Text "
      "xml:lang=\"en\">%s</s:Text></s:Reason></s:Fault></s:Body></s:Envelope>",
      reason_code, text);
  reply(c, 400, &b);
  free(b.data);
}

/* service: "device" or "media". logged_in: the request had a right HTTP login. */
void onvif_request(struct conn *c, const char *service, const char *xml, int logged_in) {
  char name[48];
  const struct operation *o =
      get_operation(xml, name, sizeof name) ? find_operation(service, name) : 0;
  if (!o) {
    reply_fault(c, "ActionNotSupported", "Optional action not implemented");
    return;
  }
  if (!(o->flags & FOR_ALL) && !logged_in && !has_right_user(xml)) {
    reply_fault(c, "NotAuthorized", "Sender not authorized");
    return;
  }

  struct strbuf b = { 0 };
  struct call call = { .xml = xml, .b = &b };
  struct sockaddr_in here = { 0 };
  socklen_t here_len = sizeof here;
  getsockname(c->fd, (struct sockaddr *)&here, &here_len);
  snprintf(call.ip, sizeof call.ip, "%s", inet_ntoa(here.sin_addr));
  call.port = ntohs(here.sin_port);

  const char *prefix = !strcmp(service, "media") ? "trt" : "tds";
  start_envelope(&b);
  strbuf_printf(&b, "<%s:%sResponse>", prefix, o->name);
  o->handler(&call);
  strbuf_printf(&b, "</%s:%sResponse></s:Body></s:Envelope>", prefix, o->name);
  if (call.error)
    reply_fault(c, "InvalidArgVal", call.error);
  else
    reply(c, 200, &b);
  free(b.data);
}
