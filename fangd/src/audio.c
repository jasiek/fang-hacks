/* Microphone to G.711 A-law, the 8 kHz telephone format that RTSP players and browsers can take.
   Uses the kernel's ALSA interface directly, so no alsa-lib is needed. Reading only whole 20 ms
   blocks and slowly following the clock come from xiaofang-free (MIT, see THIRD_PARTY.md). */
#include "fangd.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sound/asound.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define SAMPLE_RATE   8000
#define US_PER_SAMPLE 125
#define BLOCK         160 /* samples: 20 ms */

volatile int audio_available;

/* ---- opening the microphone ---- */

static void set_volume(int control_fd, const char *name, int percent) {
  struct snd_ctl_elem_info info;
  memset(&info, 0, sizeof info);
  info.id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
  snprintf((char *)info.id.name, sizeof info.id.name, "%s", name);
  if (ioctl(control_fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info) < 0)
    return;

  long min = info.value.integer.min, max = info.value.integer.max;
  struct snd_ctl_elem_value value;
  memset(&value, 0, sizeof value);
  value.id = info.id;
  for (u32 channel = 0; channel < info.count && channel < 8; channel++)
    value.value.integer.value[channel] = min + (max - min) * percent / 100;
  ioctl(control_fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &value);
}

/* ALSA wants every parameter as a set of allowed values. First allow
   everything, then narrow down. */
static void allow_everything(struct snd_pcm_hw_params *p) {
  memset(p, 0, sizeof *p);
  for (int i = 0; i <= SNDRV_PCM_HW_PARAM_LAST_MASK - SNDRV_PCM_HW_PARAM_FIRST_MASK; i++)
    memset(&p->masks[i], 0xff, sizeof p->masks[i]);
  for (int i = 0; i <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; i++)
    p->intervals[i].max = ~0u;
  p->rmask = ~0u;
}

static void require_option(struct snd_pcm_hw_params *p, int parameter, u32 option) {
  struct snd_mask *mask = &p->masks[parameter - SNDRV_PCM_HW_PARAM_FIRST_MASK];
  memset(mask, 0, sizeof *mask);
  mask->bits[option / 32] = 1u << (option % 32);
}

static void require_number(struct snd_pcm_hw_params *p, int parameter, u32 number) {
  struct snd_interval *interval = &p->intervals[parameter - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
  memset(interval, 0, sizeof *interval);
  interval->min = interval->max = number;
  interval->integer = 1;
}

static int microphone_open(void) {
  int control_fd = open("/dev/snd/controlC0", O_RDWR | O_CLOEXEC);
  if (control_fd >= 0) {
    set_volume(control_fd, "PCM Capture Channel0 Gain-Switch", 100);
    set_volume(control_fd, "PCM Capture Channel0 Gain", cfg.audio_gain);
    close(control_fd);
  }

  int fd = open("/dev/snd/pcmC0D0c", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0)
    return -1;
  struct snd_pcm_hw_params params;
  allow_everything(&params);
  require_option(&params, SNDRV_PCM_HW_PARAM_ACCESS, (u32)SNDRV_PCM_ACCESS_RW_INTERLEAVED);
  require_option(&params, SNDRV_PCM_HW_PARAM_FORMAT, (u32)SNDRV_PCM_FORMAT_S16_LE);
  require_number(&params, SNDRV_PCM_HW_PARAM_CHANNELS, 1);
  require_number(&params, SNDRV_PCM_HW_PARAM_RATE, SAMPLE_RATE);
  if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &params) < 0 || ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0 ||
      ioctl(fd, SNDRV_PCM_IOCTL_START) < 0) {
    int reason = errno;
    close(fd);
    errno = reason;
    return -1;
  }
  return fd;
}

/* ---- reading ---- */

static void microphone_restart(int fd) {
  ioctl(fd, SNDRV_PCM_IOCTL_PREPARE);
  ioctl(fd, SNDRV_PCM_IOCTL_START);
}

/* Waits for a block of samples. Returns how many there are, or 0 after a problem:
   just call it again. */
static int microphone_read(int fd, short samples[BLOCK]) {
  snd_pcm_sframes_t ready = 0;
  if (ioctl(fd, SNDRV_PCM_IOCTL_DELAY, &ready) < 0) {
    if (errno != EPIPE) /* EPIPE: we were too slow and samples were lost */
      usleep(100000);
    microphone_restart(fd);
    return 0;
  }
  if (ready < BLOCK) {
    usleep((BLOCK - ready) * US_PER_SAMPLE + 1000);
    return 0;
  }
  struct snd_xferi transfer = { .buf = samples, .frames = BLOCK };
  if (ioctl(fd, SNDRV_PCM_IOCTL_READI_FRAMES, &transfer) < 0) {
    if (errno == EPIPE)
      microphone_restart(fd);
    else
      usleep(10000);
    return 0;
  }
  return transfer.result > 0 ? transfer.result : 0;
}

/* ---- sound processing ---- */

/* Takes out the constant offset and rumble below about 30 Hz. */
static int remove_offset(int sample) {
  static int previous_in, previous_out;
  int out = sample - previous_in + ((previous_out * 251 + 128) >> 8);
  previous_in = sample;
  previous_out = out;
  return out;
}

static int clamp16(int value) {
  if (value > 32767)
    return 32767;
  if (value < -32768)
    return -32768;
  return value;
}

/* G.711: a sign, 3 bits for the size of the number, and its 4 highest bits after that. */
static u8 to_alaw(int sample) {
  int invert = 0xd5, size = 0;
  sample >>= 3;
  if (sample < 0) {
    invert = 0x55;
    sample = -sample - 1;
  }
  while (size < 8 && sample > (0x20 << size) - 1)
    size++;
  if (size == 8)
    return 0x7f ^ invert;
  int digits = (size < 2 ? sample >> 1 : sample >> size) & 15;
  return (size << 4 | digits) ^ invert;
}

/* The sound chip's clock runs a little differently from the one that stamps the video. Follow the
   video's: one sample at a time for small differences, at once after a real gap. */
static u32 follow_clock(u32 timestamp, int block_len) {
  u32 clock = now_8k() - block_len;
  int behind = (int)(clock - timestamp);
  if (behind > SAMPLE_RATE / 2 || behind < -SAMPLE_RATE / 2)
    return clock;
  if (behind > SAMPLE_RATE / 20)
    return timestamp + 1;
  if (behind < -SAMPLE_RATE / 20)
    return timestamp - 1;
  return timestamp;
}

static void *audio_thread(void *unused) {
  (void)unused;
  int fd = microphone_open();
  if (fd < 0) {
    log_msg("audio: microphone unavailable: %s", strerror(errno));
    return 0;
  }
  audio_available = 1;

  u32 timestamp = 0;
  for (;;) {
    short samples[BLOCK];
    int count = microphone_read(fd, samples);
    if (!count)
      continue;
    timestamp = follow_clock(timestamp, count);

    struct frame *f = hub_viewers[STREAM_AUDIO] ? frame_new(count) : 0;
    for (int i = 0; i < count; i++) { /* without listeners too: the filter needs every sample */
      int sample = remove_offset(samples[i]) * cfg.audio_boost;
      if (f)
        f->data[i] = to_alaw(clamp16(sample));
    }
    if (f) {
      f->len = count;
      f->stream = STREAM_AUDIO;
      f->timestamp = timestamp;
      f->is_key = 1;
      hub_push(f);
    }
    timestamp += count;
  }
}

void audio_start(void) {
  if (!cfg.audio)
    return;
  pthread_t thread;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, 32 * 1024);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  if (pthread_create(&thread, &attr, audio_thread, 0))
    log_msg("audio: could not start the thread");
}
