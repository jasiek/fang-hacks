/* Microphone -> G.711 A-law, straight on the ALSA ioctls so no alsa-lib is needed.
   Reading only whole 20 ms blocks and slewing the clock follow xiaofang-free (MIT, see THIRD_PARTY.md). */
#include "fangd.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <sound/asound.h>

#define BLOCK 160 /* 20 ms at 8 kHz */
volatile int audio_ok;

static void mask_set(struct snd_pcm_hw_params *p, int var, u32 val) {
  struct snd_mask *m = &p->masks[var - SNDRV_PCM_HW_PARAM_FIRST_MASK];
  memset(m, 0, sizeof *m);
  m->bits[val >> 5] = 1u << (val & 31);
}
static void int_set(struct snd_pcm_hw_params *p, int var, u32 val) {
  struct snd_interval *i = &p->intervals[var - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
  memset(i, 0, sizeof *i);
  i->min = i->max = val; i->integer = 1;
}
static void mixer(int fd, const char *name, int percent) {
  struct snd_ctl_elem_info in; memset(&in, 0, sizeof in);
  in.id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
  snprintf((char *)in.id.name, sizeof in.id.name, "%s", name);
  if (ioctl(fd, SNDRV_CTL_IOCTL_ELEM_INFO, &in) < 0) return;
  struct snd_ctl_elem_value v; memset(&v, 0, sizeof v);
  v.id = in.id;
  long lo = in.value.integer.min, hi = in.value.integer.max;
  for (u32 i = 0; i < in.count && i < 8; i++) v.value.integer.value[i] = lo + (hi - lo) * percent / 100;
  ioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &v);
}

static u8 alaw(int v) {
  int mask = 0xd5, seg = 0;
  v >>= 3;
  if (v < 0) { mask = 0x55; v = -v - 1; }
  while (seg < 8 && v > (0x20 << seg) - 1) seg++;
  if (seg == 8) return 0x7f ^ mask;
  return ((seg << 4) | ((seg < 2 ? v >> 1 : v >> seg) & 15)) ^ mask;
}

static int mic_open(void) {
  int c = open("/dev/snd/controlC0", O_RDWR | O_CLOEXEC);
  if (c >= 0) {
    mixer(c, "PCM Capture Channel0 Gain-Switch", 100);
    mixer(c, "PCM Capture Channel0 Gain", cfg.audio_gain);
    close(c);
  }
  int fd = open("/dev/snd/pcmC0D0c", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return -1;
  struct snd_pcm_hw_params p; memset(&p, 0, sizeof p);
  for (int i = 0; i <= SNDRV_PCM_HW_PARAM_LAST_MASK - SNDRV_PCM_HW_PARAM_FIRST_MASK; i++) memset(&p.masks[i], 255, sizeof p.masks[i]);
  for (int i = 0; i <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; i++) p.intervals[i].max = ~0u;
  p.rmask = ~0u;
  mask_set(&p, SNDRV_PCM_HW_PARAM_ACCESS, (u32)SNDRV_PCM_ACCESS_RW_INTERLEAVED);
  mask_set(&p, SNDRV_PCM_HW_PARAM_FORMAT, (u32)SNDRV_PCM_FORMAT_S16_LE);
  int_set(&p, SNDRV_PCM_HW_PARAM_CHANNELS, 1);
  int_set(&p, SNDRV_PCM_HW_PARAM_RATE, 8000);
  if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &p) < 0 || ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0 || ioctl(fd, SNDRV_PCM_IOCTL_START) < 0) {
    int e = errno; close(fd); errno = e;
    return -1;
  }
  return fd;
}

static void *audio_main(void *arg) {
  (void)arg;
  int fd = mic_open();
  if (fd < 0) { logf_("audio: microphone unavailable: %s", strerror(errno)); return 0; }
  audio_ok = 1;
  u32 ts = 0; int xp = 0, yp = 0;
  for (;;) {
    snd_pcm_sframes_t ready = 0;
    if (ioctl(fd, SNDRV_PCM_IOCTL_DELAY, &ready) < 0) {
      if (errno != EPIPE) usleep(100000);
      ioctl(fd, SNDRV_PCM_IOCTL_PREPARE); ioctl(fd, SNDRV_PCM_IOCTL_START);
      continue;
    }
    if (ready < BLOCK) { usleep((BLOCK - ready) * 125 + 1000); continue; }
    short in[BLOCK];
    struct snd_xferi x = { .buf = in, .frames = BLOCK };
    if (ioctl(fd, SNDRV_PCM_IOCTL_READI_FRAMES, &x) < 0) {
      if (errno == EPIPE) { ioctl(fd, SNDRV_PCM_IOCTL_PREPARE); ioctl(fd, SNDRV_PCM_IOCTL_START); }
      else usleep(10000);
      continue;
    }
    int n = x.result;
    if (n <= 0) continue;
    /* Follow the clock the video uses: small drift is slewed a sample at a time, a real loss jumps. */
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    u32 clock = (u32)t.tv_sec * 8000u + (u32)(t.tv_nsec / 125000) - n;
    int off = (int)(clock - ts);
    if (off > 4000 || off < -4000) ts = clock;
    else if (off > 400) ts++;
    else if (off < -400) ts--;
    struct frame *f = hub_want[ST_AUDIO] ? frame_new(n) : 0;
    for (int i = 0; i < n; i++) { /* DC blocker near 30 Hz, then digital gain */
      int y = in[i] - xp + ((yp * 251 + 128) >> 8);
      xp = in[i]; yp = y;
      int v = y * cfg.audio_boost;
      if (f) f->data[i] = alaw(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
    if (f) { f->len = n; f->stream = ST_AUDIO; f->ts = ts; f->key = 1; hub_push(f); }
    ts += n;
  }
}
void audio_start(void) {
  if (!cfg.audio) return;
  pthread_t t; pthread_attr_t a;
  pthread_attr_init(&a);
  pthread_attr_setstacksize(&a, 32 * 1024);
  pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
  if (pthread_create(&t, &a, audio_main, 0)) logf_("audio: no thread");
}
