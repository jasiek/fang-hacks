/* fangd [-c config] [-w wpa_supplicant.conf] [-l logfile] [-p pidfile] [-d]
   The parent only supervises: it restarts the child after a crash or a settings change. If the child cannot even
   die, the vendor driver is wedged (a thread stuck in the kernel) and only a reboot helps. */
#include "fangd.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/wait.h>
#include <unistd.h>

volatile u32 *net_beat; /* shared with the child */
static volatile sig_atomic_t quit;
static void on_quit(int s) { (void)s; quit = 1; }

static void child(void) {
  signal(SIGTERM, SIG_DFL); signal(SIGINT, SIG_DFL);
  signal(SIGPIPE, SIG_IGN);
  isp_init();
  net_run();
}

int main(int argc, char **argv) {
  const char *conf = "/media/mmcblk0p2/data/etc/fangd.conf", *pidfile = 0;
  int c, daemonize = 0;
  while ((c = getopt(argc, argv, "c:w:l:p:dv")) != -1) {
    if (c == 'c') conf = optarg;
    else if (c == 'w') wpa_conf = optarg;
    else if (c == 'l') log_path = optarg;
    else if (c == 'p') pidfile = optarg;
    else if (c == 'd') daemonize = 1;
    else if (c == 'v') { puts("fangd " VERSION); return 0; }
    else { fprintf(stderr, "usage: fangd [-c config] [-w wpa_supplicant.conf] [-l logfile] [-p pidfile] [-d] [-v]\n"); return 2; }
  }
  config_load(conf);
  tz_init();
  if (daemonize) {
    if (fork() > 0) _exit(0);
    setsid();
    int n = open("/dev/null", O_RDWR);
    dup2(n, 0); dup2(n, 1); dup2(n, 2);
    if (n > 2) close(n);
  }
  if (pidfile) { FILE *f = fopen(pidfile, "we"); if (f) { fprintf(f, "%d\n", getpid()); fclose(f); } }
  struct sigaction sa = { .sa_handler = on_quit };
  sigaction(SIGTERM, &sa, 0); sigaction(SIGINT, &sa, 0);

  net_beat = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (net_beat == MAP_FAILED) fatal("mmap: %s", strerror(errno));

  int wait_s = 1;
  while (!quit) {
    u64 t0 = now_ms();
    pid_t pid = fork();
    if (pid < 0) { sleep(2); continue; }
    if (!pid) { child(); _exit(1); }
    int st = 0, killed = 0;
    *net_beat = (u32)now_ms();
    while (waitpid(pid, &st, WNOHANG) == 0) {
      usleep(200000);
      u32 beat = *net_beat; /* read first: the child may move it on meanwhile */
      int silent = (int)((u32)now_ms() - beat);
      if (!killed && (quit || silent > 30000)) {
        if (!quit) logf_("child %d is not responding, killing it", pid);
        kill(pid, SIGKILL);
        killed = 1; *net_beat = (u32)now_ms();
      } else if (killed && silent > 10000) {
        logf_("child %d does not die: the video driver is stuck", pid);
        if (quit) return 1;
        if (now_ms() > 300000) { sync(); reboot(RB_AUTOBOOT); } /* not in the first 5 minutes: never a boot loop */
        *net_beat = (u32)now_ms();
      }
    }
    if (quit) break;
    if (WIFEXITED(st) && WEXITSTATUS(st) == EXIT_RESTART) { wait_s = 1; config_load(conf); tz_init(); continue; }
    logf_("child ended (%s %d), restarting in %d s", WIFSIGNALED(st) ? "signal" : "exit", WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st), wait_s);
    if (now_ms() - t0 > 60000) wait_s = 1;
    for (int i = 0; i < wait_s * 10 && !quit; i++) usleep(100000);
    if (wait_s < 30) wait_s *= 2;
    config_load(conf);
    tz_init();
  }
  if (pidfile) unlink(pidfile);
  return 0;
}
