/* HTTP/RTSP Digest (RFC 2617, MD5: what every NVR and browser speaks). Nonces carry their own time and a keyed
   hash, so nothing is stored per client. */
#include "fangd.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define NONCE_LIFE 3600
static char secret[33];

static void nonce_make(u32 t, char out[41]) {
  if (!secret[0]) { u8 r[16]; random_bytes(r, 16); for (int i = 0; i < 16; i++) sprintf(secret + 2 * i, "%02x", r[i]); }
  char h[33]; md5_hexf(h, "%08x:%s", t, secret);
  sprintf(out, "%08x%s", t, h);
}
static int nonce_ok(const char *n) {
  char want[41];
  if (strlen(n) != 40) return 0;
  char ts[9]; memcpy(ts, n, 8); ts[8] = 0;
  u32 t = strtoul(ts, 0, 16), now = now_ms() / 1000;
  nonce_make(t, want);
  return ct_equal(n, want) && now - t < NONCE_LIFE;
}
static int field(const char *s, const char *name, char *out, int cap) { /* name=value or name="value" */
  int n = strlen(name);
  while (*s) {
    while (*s == ' ' || *s == ',' || *s == '\t') s++;
    const char *k = s;
    while (*s && *s != '=' && *s != ',') s++;
    if (*s != '=') continue;
    int hit = s - k == n && !strncasecmp(k, name, n), i = 0, q = *++s == '"';
    if (q) s++;
    while (*s && (q ? *s != '"' : *s != ',' && *s != ' ')) { if (hit && i < cap - 1) out[i++] = *s; s++; }
    if (q && *s) s++;
    if (hit) { out[i] = 0; return 1; }
  }
  return 0;
}

void auth_challenge(struct sb *b, const char *extra) {
  char n[41]; nonce_make(now_ms() / 1000, n);
  sb_fmt(b, "WWW-Authenticate: Digest realm=\"%s\", nonce=\"%s\", algorithm=MD5%s\r\n", REALM, n, extra);
}

int auth_ok(const char *a, const char *method, const char *must_uri) {
  if (!config_auth_on()) return 1;
  if (!a || strncasecmp(a, "Digest ", 7)) return 0;
  a += 7;
  char user[64], nonce[64], uri[512], resp[40], qop[16] = "", nc[16] = "", cn[128] = "", ha2[33], want[33];
  if (!field(a, "username", user, sizeof user) || !field(a, "nonce", nonce, sizeof nonce) ||
      !field(a, "uri", uri, sizeof uri) || !field(a, "response", resp, sizeof resp)) return 0;
  if (must_uri && strcmp(uri, must_uri)) return 0;
  if (!nonce_ok(nonce) || !ct_equal(user, cfg.user)) return 0;
  md5_hexf(ha2, "%s:%s", method, uri);
  if (field(a, "qop", qop, sizeof qop)) {
    if (strcmp(qop, "auth") || !field(a, "nc", nc, sizeof nc) || !field(a, "cnonce", cn, sizeof cn)) return 0;
    md5_hexf(want, "%s:%s:%s:%s:%s:%s", cfg.ha1, nonce, nc, cn, qop, ha2);
  } else md5_hexf(want, "%s:%s:%s", cfg.ha1, nonce, ha2);
  for (char *p = resp; *p; p++) if (*p >= 'A' && *p <= 'F') *p |= 32;
  return ct_equal(resp, want);
}
