/* Finding and joining Wi-Fi networks, by running wpa_cli on a thread so that the streams go on.

   A new network is written to the card only after the camera has connected to it. So
   a wrong password falls back by itself, and a power cycle always returns to the
   last network that worked.

   Never pass on what wpa_cli prints: this camera's version shows the Wi-Fi
   password in its status. */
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

#define MAX_NETWORKS    30
#define CONNECT_SECONDS 30

const char *wifi_conf_path = "/media/mmcblk0p2/data/etc/wpa_supplicant.conf";

/* One job runs at a time. `busy` hands ssid and password from the network thread to
   the job and back. */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int busy;
static char state[96] = "idle";
static struct strbuf networks_json; /* from the last scan */
static char ssid[33], password[64];

/* ---- running programs ---- */

static void run_child(int output_fd, const char *const *argv) {
  int null_fd = open("/dev/null", O_RDWR);
  dup2(null_fd, STDIN_FILENO);
  dup2(output_fd, STDOUT_FILENO);
  dup2(null_fd, STDERR_FILENO);
  for (int fd = 3; fd < 64; fd++)
    close(fd);
  execv(argv[0], (char *const *)argv);
  _exit(127);
}

/* Reads until the program closes its output. Returns 0 when it took too long. */
static int read_output(int fd, char *out, int cap, int *len, int seconds) {
  u64 deadline = now_ms() + seconds * 1000;
  *len = 0;
  for (;;) {
    int left = (int)(deadline - now_ms());
    struct pollfd p = { fd, POLLIN, 0 };
    if (left <= 0 || poll(&p, 1, left) <= 0)
      return 0;
    char discard[512];
    int room = cap - 1 - *len;
    int got = room > 0 ? read(fd, out + *len, room) : read(fd, discard, sizeof discard);
    if (got <= 0)
      return 1;
    if (room > 0)
      *len += got;
  }
}

/* Runs a program and collects what it prints. Returns the length, or -1 if it failed
   or took too long. */
static int run(char *out, int cap, int seconds, const char *const *argv) {
  int fds[2];
  if (pipe(fds))
    return -1;
  fcntl(fds[0], F_SETFD, FD_CLOEXEC);
  pid_t pid = fork();
  if (pid < 0) {
    close(fds[0]);
    close(fds[1]);
    return -1;
  }
  if (pid == 0)
    run_child(fds[1], argv);
  close(fds[1]);

  int len;
  if (!read_output(fds[0], out, cap, &len, seconds))
    kill(pid, SIGKILL);
  close(fds[0]);
  out[len] = 0;

  int status = -1;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? len : -1;
}

/* wpa_cli with a command and up to three arguments; stops at the first null. */
static int wpa_cli(char *out, int cap, const char *command, const char *arg1, const char *arg2,
                   const char *arg3) {
  const char *argv[] = { "/sbin/wpa_cli", "-iwlan0", command, arg1, arg2, arg3, 0 };
  return run(out, cap, 10, argv);
}

static int wpa_command(const char *command, const char *arg1, const char *arg2, const char *arg3) {
  char out[256];
  return wpa_cli(out, sizeof out, command, arg1, arg2, arg3) > 0 && strstr(out, "OK");
}

/* ---- jobs ---- */

static void set_state(const char *text) {
  pthread_mutex_lock(&lock);
  snprintf(state, sizeof state, "%s", text);
  pthread_mutex_unlock(&lock);
}

static void job_done(const char *text) {
  set_state(text);
  pthread_mutex_lock(&lock);
  busy = 0;
  pthread_mutex_unlock(&lock);
}

static int job_reserve(void) {
  pthread_mutex_lock(&lock);
  int was_busy = busy;
  busy = 1;
  pthread_mutex_unlock(&lock);
  return !was_busy;
}

static int job_start(void *(*job)(void *), const char *text) {
  pthread_t thread;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 64 * 1024);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  set_state(text);
  if (pthread_create(&thread, &attr, job, 0)) {
    job_done("could not start");
    return WIFI_BUSY;
  }
  return WIFI_STARTED;
}

/* ---- scan ---- */

/* Adds one line of "wpa_cli scan_results": bssid, frequency, signal, flags and
   ssid, separated by tabs. */
static int add_network(struct strbuf *json, char *line, int is_first) {
  char *fields[5];
  int count = 0;
  for (char *p = line; p && count < 5; count++) {
    fields[count] = p;
    p = count < 4 ? strchr(p, '\t') : 0; /* the name comes last and may hold anything */
    if (p)
      *p++ = 0;
  }
  if (count < 5)
    return 0;
  const char *bssid = fields[0], *signal = fields[2], *flags = fields[3], *name = fields[4];
  if (!name[0] || !strchr(bssid, ':')) /* hidden network, or the heading */
    return 0;
  strbuf_printf(json, "%s{\"ssid\":", is_first ? "" : ",");
  strbuf_json(json, name);
  strbuf_printf(json, ",\"signal\":%d,\"secure\":%d}", atoi(signal),
                strstr(flags, "WPA") != 0 || strstr(flags, "WEP") != 0);
  return 1;
}

static void *scan_job(void *unused) {
  (void)unused;
  static char out[8192];
  wpa_cli(out, sizeof out, "scan", 0, 0, 0);
  sleep(4);
  int len = wpa_cli(out, sizeof out, "scan_results", 0, 0, 0);

  struct strbuf json = { 0 };
  int count = 0;
  strbuf_printf(&json, "[");
  char *rest, *line = len > 0 ? strtok_r(out, "\n", &rest) : 0;
  for (; line && count < MAX_NETWORKS; line = strtok_r(0, "\n", &rest))
    count += add_network(&json, line, count == 0);
  strbuf_printf(&json, "]");

  pthread_mutex_lock(&lock);
  free(networks_json.data);
  networks_json = json;
  pthread_mutex_unlock(&lock);
  job_done(len > 0 ? "scan finished" : "scan failed");
  return 0;
}

int wifi_start_scan(void) {
  if (!job_reserve())
    return WIFI_BUSY;
  return job_start(scan_job, "scanning");
}

/* ---- join ---- */

static int connected_network(void) { /* its number in wpa_supplicant, or -1 */
  char out[1024];
  if (wpa_cli(out, sizeof out, "status", 0, 0, 0) <= 0 || !strstr(out, "wpa_state=COMPLETED"))
    return -1;
  const char *id = strncmp(out, "id=", 3) ? strstr(out, "\nid=") : out;
  return id ? atoi(strchr(id, '=') + 1) : -1;
}

static int new_network(void) { /* its number, or -1 */
  char out[256], *end = out;
  if (wpa_cli(out, sizeof out, "add_network", 0, 0, 0) <= 0)
    return -1;
  long number = strtol(out, &end, 10);
  if (end == out) /* "FAIL" must not pass for network 0, which is the saved one */
    return -1;
  return number;
}

static void ssid_as_hex(char out[65]) { /* this form can hold any character */
  out[0] = 0;
  for (int i = 0; ssid[i]; i++)
    sprintf(out + 2 * i, "%02x", (u8)ssid[i]);
}

static int describe_network(const char *id) {
  char ssid_hex[65], quoted_password[70];
  ssid_as_hex(ssid_hex);
  if (!wpa_command("set_network", id, "ssid", ssid_hex) ||
      !wpa_command("set_network", id, "scan_ssid", "1"))
    return 0;
  if (!password[0])
    return wpa_command("set_network", id, "key_mgmt", "NONE");
  snprintf(quoted_password, sizeof quoted_password, "\"%s\"", password);
  int ok = wpa_command("set_network", id, "key_mgmt", "WPA-PSK") &&
           wpa_command("set_network", id, "psk", quoted_password);
  memset(quoted_password, 0, sizeof quoted_password);
  return ok;
}

static int connect_to(int network, const char *id) {
  sleep(1); /* lets the answer "connecting" reach the browser first */
  if (!wpa_command("select_network", id, 0, 0))
    return 0;
  for (int second = 0; second < CONNECT_SECONDS; second++) {
    if (connected_network() == network)
      return 1;
    sleep(1);
  }
  return 0;
}

static void go_back(int old_network, const char *failed_id) {
  wpa_command("remove_network", failed_id, 0, 0);
  if (old_network >= 0) {
    char id[12];
    snprintf(id, sizeof id, "%d", old_network);
    wpa_command("select_network", id, 0, 0);
  }
  wpa_command("enable_network", "all", 0, 0);
  wpa_command("reassociate", 0, 0, 0);
}

static void ask_for_new_address(void) {
  char out[64];
  const char *killall = access("/bin/killall", X_OK) ? "/usr/bin/killall" : "/bin/killall";
  const char *argv[] = { killall, "-USR1", "udhcpc", 0 };
  run(out, sizeof out, 5, argv);
}

static int save_network(void) {
  char temporary[220], ssid_hex[65];
  snprintf(temporary, sizeof temporary, "%s.new", wifi_conf_path);
  FILE *f = fopen(temporary, "we");
  if (!f)
    return -1;
  ssid_as_hex(ssid_hex);
  fprintf(f, "ctrl_interface=/var/run/wpa_supplicant\n"
             "ctrl_interface_group=0\n"
             "ap_scan=1\n"
             "\n"
             "network={\n");
  fprintf(f, "\tssid=%s\n", ssid_hex);
  if (password[0])
    fprintf(f, "\tkey_mgmt=WPA-PSK\n\tpsk=\"%s\"\n", password);
  else
    fprintf(f, "\tkey_mgmt=NONE\n");
  fprintf(f, "\tscan_ssid=1\n"
             "\tpriority=2\n"
             "}\n");
  int failed = fflush(f) || fsync(fileno(f));
  if (fclose(f) || failed) {
    unlink(temporary);
    return -1;
  }
  return rename(temporary, wifi_conf_path);
}

static const char *join_network(void) { /* returns what to tell the user */
  int old_network = connected_network(), network = new_network();
  if (network < 0)
    return "could not reach wpa_supplicant";
  char id[12];
  snprintf(id, sizeof id, "%d", network);

  if (!describe_network(id) || !connect_to(network, id)) {
    go_back(old_network, id);
    log_msg("wifi: could not join the new network, went back");
    return "could not connect, went back to the previous network";
  }
  ask_for_new_address();
  log_msg("wifi: joined the new network");
  return save_network() ? "connected, but the card could not be written" : "connected and saved";
}

static void *join_job(void *unused) {
  (void)unused;
  const char *result = join_network();
  memset(password, 0,
         sizeof password); /* before job_done(): from then on the next job may fill it */
  job_done(result);
  return 0;
}

int wifi_start_join(const char *new_ssid, const char *new_password) {
  int ssid_len = strlen(new_ssid), password_len = strlen(new_password);
  if (ssid_len < 1 || ssid_len > 32)
    return WIFI_BAD_INPUT;
  if (password_len && (password_len < 8 || password_len > 63))
    return WIFI_BAD_INPUT;
  if (!job_reserve())
    return WIFI_BUSY;
  strcpy(ssid, new_ssid);
  strcpy(password, new_password);
  return job_start(join_job, "connecting");
}

void wifi_json(struct strbuf *b) {
  pthread_mutex_lock(&lock);
  strbuf_printf(b, "{\"busy\":%d,\"state\":", busy);
  strbuf_json(b, state);
  strbuf_printf(b, ",\"networks\":");
  if (networks_json.data)
    strbuf_add(b, networks_json.data, networks_json.len);
  else
    strbuf_printf(b, "[]");
  strbuf_printf(b, "}");
  pthread_mutex_unlock(&lock);
}
