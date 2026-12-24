/* The supervisor. The camera work happens in a child process, which is started again after a crash
   or a change of settings. If the child cannot even be killed, the vendor's video driver has a
   thread stuck in the kernel, and only a reboot helps. */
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

#define SILENCE_MAX_MS   30000  /* without a heartbeat, then the child is killed */
#define DYING_MAX_MS     10000  /* for the child to be gone after that */
#define REBOOT_UPTIME_MS 300000 /* never reboot before this, so it can never become a boot loop */
#define RETRY_MAX_S      30

volatile u32 *net_heartbeat; /* in memory shared with the child */

static const char *config_path = "/media/mmcblk0p2/data/etc/fangd.conf";
static const char *pid_path;
static volatile sig_atomic_t quit;

static void on_quit_signal(int signal) {
  (void)signal;
  quit = 1;
}

static void load_settings(void) {
  config_load(config_path);
  timezone_init();
}

static void heartbeat_reset(void) {
  *net_heartbeat = (u32)now_ms();
}

static int ms_since_heartbeat(void) {
  u32 heartbeat = *net_heartbeat; /* read before the clock: the child may move it on in between */
  return (int)((u32)now_ms() - heartbeat);
}

static void run_child(void) {
  signal(SIGTERM, SIG_DFL);
  signal(SIGINT, SIG_DFL);
  signal(SIGPIPE, SIG_IGN);
  isp_init();
  net_run();
}

/* Watches the child until it has ended, and kills it when it hangs or fangd must stop. Returns its
   wait status, or -1 if it does not die. */
static int watch_child(pid_t pid) {
  int status = 0, killed = 0;
  heartbeat_reset();
  while (waitpid(pid, &status, WNOHANG) == 0) {
    usleep(200000);
    int silence = ms_since_heartbeat();
    if (!killed && (quit || silence > SILENCE_MAX_MS)) {
      if (!quit)
        log_msg("child %d is not responding, killing it", pid);
      kill(pid, SIGKILL);
      killed = 1;
      heartbeat_reset();
    } else if (killed && silence > DYING_MAX_MS) {
      log_msg("child %d does not die: the video driver is stuck", pid);
      if (quit)
        return -1;
      if (now_ms() > REBOOT_UPTIME_MS) {
        sync();
        reboot(RB_AUTOBOOT);
      }
      heartbeat_reset();
    }
  }
  return status;
}

static void log_child_end(int status, int retry_seconds) {
  if (WIFSIGNALED(status))
    log_msg("child ended (signal %d), restarting in %d s", WTERMSIG(status), retry_seconds);
  else
    log_msg("child ended (exit %d), restarting in %d s", WEXITSTATUS(status), retry_seconds);
}

static void wait_seconds(int seconds) {
  for (int i = 0; i < seconds * 10 && !quit; i++)
    usleep(100000);
}

static int supervise(void) {
  int retry_seconds = 1;
  while (!quit) {
    u64 started = now_ms();
    pid_t pid = fork();
    if (pid < 0) {
      sleep(2);
      continue;
    }
    if (pid == 0)
      run_child();

    int status = watch_child(pid);
    if (status == -1)
      return 1;
    if (quit)
      break;
    if (WIFEXITED(status) && WEXITSTATUS(status) == EXIT_RESTART) {
      retry_seconds = 1;
    } else {
      log_child_end(status, retry_seconds);
      if (now_ms() - started > 60000) /* it had been running well */
        retry_seconds = 1;
      wait_seconds(retry_seconds);
      if (retry_seconds < RETRY_MAX_S)
        retry_seconds *= 2;
    }
    load_settings();
  }
  return 0;
}

static void go_to_background(void) {
  if (fork() > 0)
    _exit(0);
  setsid();
  int null_fd = open("/dev/null", O_RDWR);
  dup2(null_fd, STDIN_FILENO);
  dup2(null_fd, STDOUT_FILENO);
  dup2(null_fd, STDERR_FILENO);
  if (null_fd > STDERR_FILENO)
    close(null_fd);
}

static void write_pid_file(void) {
  FILE *f = fopen(pid_path, "we");
  if (!f)
    return;
  fprintf(f, "%d\n", getpid());
  fclose(f);
}

int main(int argc, char **argv) {
  int option, background = 0;
  while ((option = getopt(argc, argv, "c:w:l:p:dv")) != -1) {
    switch (option) {
    case 'c':
      config_path = optarg;
      break;
    case 'w':
      wifi_conf_path = optarg;
      break;
    case 'l':
      log_path = optarg;
      break;
    case 'p':
      pid_path = optarg;
      break;
    case 'd':
      background = 1;
      break;
    case 'v':
      puts("fangd " VERSION);
      return 0;
    default:
      fprintf(stderr, "usage: fangd [-c config] [-w wpa_supplicant.conf] [-l log file] "
                      "[-p pid file] [-d (background)] [-v (version)]\n");
      return 2;
    }
  }

  load_settings();
  if (background)
    go_to_background();
  if (pid_path)
    write_pid_file();
  struct sigaction action = { .sa_handler = on_quit_signal };
  sigaction(SIGTERM, &action, 0);
  sigaction(SIGINT, &action, 0);

  net_heartbeat = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (net_heartbeat == MAP_FAILED)
    fatal("mmap: %s", strerror(errno));

  int result = supervise();
  if (pid_path && result == 0)
    unlink(pid_path);
  return result;
}
