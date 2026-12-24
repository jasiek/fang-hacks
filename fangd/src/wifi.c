/* Wi-Fi scan and join through wpa_cli, on a thread so the streams keep running.
   A new network is only written to the card after it has connected. A wrong password falls back by itself, and a
   power cycle always returns to the last network that worked. wpa_cli's own output is never passed on: this
   camera's version prints the passphrase in its status. */
#include "fangd.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

const char *wpa_conf = "/media/mmcblk0p2/data/etc/wpa_supplicant.conf"; /* fangd -w */
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static int busy;
static char state[96] = "idle";
static struct sb nets; /* JSON array from the last scan */
static char ssid[33], psk[64];

static int run(char *out, int cap, int secs, const char *const *argv) {
  int p[2];
  if (pipe(p)) return -1;
  fcntl(p[0], F_SETFD, FD_CLOEXEC);
  pid_t pid = fork();
  if (pid < 0) { close(p[0]); close(p[1]); return -1; }
  if (!pid) {
    int nul = open("/dev/null", O_RDWR);
    dup2(nul, 0); dup2(p[1], 1); dup2(nul, 2);
    for (int i = 3; i < 64; i++) close(i);
    execv(argv[0], (char *const *)argv);
    _exit(127);
  }
  close(p[1]);
  int n = 0, st = -1; u64 stop = now_ms() + secs * 1000;
  for (;;) {
    struct pollfd f = { p[0], POLLIN, 0 };
    int left = (int)(stop - now_ms());
    if (left <= 0 || poll(&f, 1, left) <= 0) { kill(pid, SIGKILL); break; }
    char junk[512]; int r = n < cap - 1 ? read(p[0], out + n, cap - 1 - n) : read(p[0], junk, sizeof junk);
    if (r <= 0) break;
    if (n < cap - 1) n += r;
  }
  close(p[0]);
  out[n] = 0;
  while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
  return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? n : -1;
}
#define WPA(out, ...) run(out, sizeof out, 10, (const char *const[]){ "/sbin/wpa_cli", "-iwlan0", __VA_ARGS__, 0 })
static int wpa_ok(const char *a, const char *b, const char *c, const char *d) {
  char out[256];
  const char *argv[] = { "/sbin/wpa_cli", "-iwlan0", a, b, c, d, 0 };
  int n = run(out, sizeof out, 10, argv);
  return n > 0 && strstr(out, "OK");
}

static void set_state(const char *s) { pthread_mutex_lock(&mu); snprintf(state, sizeof state, "%s", s); pthread_mutex_unlock(&mu); }
static void done(const char *s) { set_state(s); pthread_mutex_lock(&mu); busy = 0; pthread_mutex_unlock(&mu); }

static void *scan(void *arg) {
  (void)arg;
  static char out[8192];
  WPA(out, "scan");
  sleep(4);
  int n = WPA(out, "scan_results");
  struct sb j = { 0 };
  sb_fmt(&j, "[");
  int cnt = 0;
  char *save, *l = n > 0 ? strtok_r(out, "\n", &save) : 0;
  for (; l; l = strtok_r(0, "\n", &save)) { /* bssid \t freq \t signal \t flags \t ssid */
    char *f[5]; int k = 0;
    for (char *p = l; p && k < 5; k++) { f[k] = p; p = k < 4 ? strchr(p, '\t') : 0; if (p) *p++ = 0; }
    if (k < 5 || !f[4][0] || !strchr(f[0], ':') || cnt >= 30) continue;
    sb_fmt(&j, "%s{\"ssid\":", cnt++ ? "," : ""); sb_json(&j, f[4]);
    sb_fmt(&j, ",\"signal\":%d,\"secure\":%d}", atoi(f[2]), strstr(f[3], "WPA") != 0 || strstr(f[3], "WEP") != 0);
  }
  sb_fmt(&j, "]");
  pthread_mutex_lock(&mu); free(nets.p); nets = j; pthread_mutex_unlock(&mu);
  done(n > 0 ? "scan finished" : "scan failed");
  return 0;
}

static int connected_id(void) { /* id of the network in use, or -1 */
  char out[1024];
  if (WPA(out, "status") <= 0 || !strstr(out, "wpa_state=COMPLETED")) return -1;
  char *p = !strncmp(out, "id=", 3) ? out : strstr(out, "\nid=");
  return p ? atoi(strchr(p, '=') + 1) : -1;
}
static int save_conf(void) {
  char tmp[220];
  snprintf(tmp, sizeof tmp, "%s.new", wpa_conf);
  FILE *f = fopen(tmp, "we");
  if (!f) return -1;
  fprintf(f, "ctrl_interface=/var/run/wpa_supplicant\nctrl_interface_group=0\nap_scan=1\n\nnetwork={\n\tssid=");
  for (const u8 *p = (u8 *)ssid; *p; p++) fprintf(f, "%02x", *p); /* hex form: any character is safe */
  if (psk[0]) fprintf(f, "\n\tkey_mgmt=WPA-PSK\n\tpsk=\"%s\"\n", psk); else fprintf(f, "\n\tkey_mgmt=NONE\n");
  fprintf(f, "\tscan_ssid=1\n\tpriority=2\n}\n");
  int bad = fflush(f) || fsync(fileno(f));
  if (fclose(f) || bad) { unlink(tmp); return -1; }
  return rename(tmp, wpa_conf);
}
static void *join(void *arg) {
  (void)arg;
  char out[256], id[12], hex[65] = "", q[70];
  int old = connected_id(), ok = 0;
  char *end = out;
  int nid = WPA(out, "add_network") > 0 ? (int)strtol(out, &end, 10) : -1;
  if (end == out || nid < 0) { /* "FAIL" must not pass for network 0, which is the saved one */
    memset(psk, 0, sizeof psk);
    done("could not reach wpa_supplicant");
    return 0;
  }
  snprintf(id, sizeof id, "%d", nid);
  for (int i = 0; ssid[i]; i++) sprintf(hex + 2 * i, "%02x", (u8)ssid[i]);
  snprintf(q, sizeof q, "\"%s\"", psk);
  ok = wpa_ok("set_network", id, "ssid", hex) && wpa_ok("set_network", id, "scan_ssid", "1") &&
       (psk[0] ? wpa_ok("set_network", id, "key_mgmt", "WPA-PSK") && wpa_ok("set_network", id, "psk", q)
               : wpa_ok("set_network", id, "key_mgmt", "NONE"));
  memset(q, 0, sizeof q);
  if (ok) {
    sleep(1); /* let the reply that says "connecting" leave first */
    ok = wpa_ok("select_network", id, 0, 0);
    for (int i = 0; ok && i < 30 && connected_id() != nid; i++) sleep(1);
    ok = ok && connected_id() == nid;
  }
  if (ok) {
    run(out, sizeof out, 5, (const char *const[]){ "/bin/killall", "-USR1", "udhcpc", 0 });
    if (access("/bin/killall", X_OK)) run(out, sizeof out, 5, (const char *const[]){ "/usr/bin/killall", "-USR1", "udhcpc", 0 });
    logf_("wifi: joined the new network");
    int bad = save_conf();
    memset(psk, 0, sizeof psk); /* before done(): from then on a new job may fill it */
    done(bad ? "connected, but the card could not be written" : "connected and saved");
  } else {
    wpa_ok("remove_network", id, 0, 0);
    if (old >= 0) { snprintf(id, sizeof id, "%d", old); wpa_ok("select_network", id, 0, 0); }
    wpa_ok("enable_network", "all", 0, 0);
    wpa_ok("reassociate", 0, 0, 0);
    logf_("wifi: could not join the new network, went back");
    memset(psk, 0, sizeof psk);
    done("could not connect, went back to the previous network");
  }
  return 0;
}

static int start(void *(*fn)(void *), const char *what) {
  pthread_t t; pthread_attr_t a;
  pthread_attr_init(&a);
  pthread_attr_setstacksize(&a, 64 * 1024);
  pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
  set_state(what);
  if (pthread_create(&t, &a, fn, 0)) { done("no thread"); return -1; }
  return 0;
}
static int take(void) { pthread_mutex_lock(&mu); int was = busy; busy = 1; pthread_mutex_unlock(&mu); return !was; }
int wifi_start_scan(void) { return take() ? start(scan, "scanning") : -1; }
int wifi_start_join(const char *s, const char *p) {
  int ns = strlen(s), np = strlen(p);
  if (ns < 1 || ns > 32 || (np && (np < 8 || np > 63))) return -2;
  if (!take()) return -1;
  strcpy(ssid, s); strcpy(psk, p);
  return start(join, "connecting");
}
void wifi_json(struct sb *b) {
  pthread_mutex_lock(&mu);
  sb_fmt(b, "{\"busy\":%d,\"state\":", busy); sb_json(b, state);
  sb_fmt(b, ",\"networks\":");
  if (nets.p) sb_add(b, nets.p, nets.len); else sb_fmt(b, "[]");
  sb_fmt(b, "}");
  pthread_mutex_unlock(&mu);
}
