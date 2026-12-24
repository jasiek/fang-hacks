/* Digest login for HTTP and RTSP (RFC 2617 with MD5, which every browser and recorder supports). A
   nonce carries its own time and a keyed hash, so nothing has to be remembered per client. */
#include "fangd.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define NONCE_LIFETIME 3600 /* seconds */
#define NONCE_LEN      40   /* 8 hex digits of time, 32 of hash */

static char server_key[33]; /* made at start, never leaves the camera */

static void nonce_make(u32 time, char out[NONCE_LEN + 1]) {
  if (!server_key[0]) {
    u8 random[16];
    random_bytes(random, sizeof random);
    for (int i = 0; i < 16; i++)
      sprintf(server_key + 2 * i, "%02x", random[i]);
  }
  char hash[33];
  md5_hex_printf(hash, "%08x:%s", time, server_key);
  sprintf(out, "%08x%s", time, hash);
}

static int nonce_ok(const char *nonce) {
  if (strlen(nonce) != NONCE_LEN)
    return 0;
  char time_hex[9];
  memcpy(time_hex, nonce, 8);
  time_hex[8] = 0;
  u32 made = strtoul(time_hex, 0, 16), now = now_ms() / 1000;
  char expected[NONCE_LEN + 1];
  nonce_make(made, expected);
  return equal_const_time(nonce, expected) && now - made < NONCE_LIFETIME;
}

/* Finds name=value or name="value" in a comma-separated list. */
static int get_field(const char *list, const char *name, char *out, int cap) {
  const char *s = list;
  int name_len = strlen(name);
  while (*s) {
    while (*s == ' ' || *s == ',' || *s == '\t')
      s++;
    const char *key = s;
    while (*s && *s != '=' && *s != ',')
      s++;
    if (*s != '=')
      continue;
    int found = s - key == name_len && !strncasecmp(key, name, name_len);
    s++;

    int quoted = *s == '"', len = 0;
    if (quoted)
      s++;
    while (*s && (quoted ? *s != '"' : *s != ',' && *s != ' ')) {
      if (found && len < cap - 1)
        out[len++] = *s;
      s++;
    }
    if (quoted && *s)
      s++;
    if (found) {
      out[len] = 0;
      return 1;
    }
  }
  return 0;
}

void auth_challenge(struct strbuf *b, const char *extra) {
  char nonce[NONCE_LEN + 1];
  nonce_make(now_ms() / 1000, nonce);
  strbuf_printf(b, "WWW-Authenticate: Digest realm=\"%s\", nonce=\"%s\", algorithm=MD5%s\r\n",
                AUTH_REALM, nonce, extra);
}

int auth_ok(const char *authorization, const char *method, const char *uri) {
  if (!config_has_password())
    return 1;
  if (!authorization || strncasecmp(authorization, "Digest ", 7))
    return 0;
  const char *fields = authorization + 7;

  char user[64], nonce[64], signed_uri[512], response[40];
  if (!get_field(fields, "username", user, sizeof user) ||
      !get_field(fields, "nonce", nonce, sizeof nonce) ||
      !get_field(fields, "uri", signed_uri, sizeof signed_uri) ||
      !get_field(fields, "response", response, sizeof response))
    return 0;
  if (uri && strcmp(signed_uri, uri))
    return 0;
  if (!nonce_ok(nonce) || !equal_const_time(user, cfg.user))
    return 0;

  char request_hash[33], expected[33], qop[16];
  md5_hex_printf(request_hash, "%s:%s", method, signed_uri);
  if (get_field(fields, "qop", qop, sizeof qop)) {
    char count[16], client_nonce[128];
    if (strcmp(qop, "auth") || !get_field(fields, "nc", count, sizeof count) ||
        !get_field(fields, "cnonce", client_nonce, sizeof client_nonce))
      return 0;
    md5_hex_printf(expected, "%s:%s:%s:%s:%s:%s", cfg.password_hash, nonce, count, client_nonce,
                   qop, request_hash);
  } else { /* the older form, used by many RTSP clients */
    md5_hex_printf(expected, "%s:%s:%s", cfg.password_hash, nonce, request_hash);
  }

  for (char *p = response; *p; p++)
    if (*p >= 'A' && *p <= 'F')
      *p |= 0x20; /* lower case */
  return equal_const_time(response, expected);
}
