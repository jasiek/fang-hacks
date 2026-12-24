/* Hands frames from the capture threads to the network thread: a locked list, and a pipe
   to wake up poll(). */
#include "fangd.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WAITING_BYTES_MAX                                                                          \
  (2 * 1024 * 1024) /* if the network thread hangs, drop frames, not the camera */

volatile int hub_viewers[NUM_STREAMS], hub_need_key[NUM_VIDEO_STREAMS], hub_need_snapshot;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct frame *oldest, *newest;
static int waiting_bytes;
static int wake_read = -1, wake_write = -1;

int hub_init(void) {
  int fds[2];
  if (pipe(fds))
    fatal("pipe: %s", strerror(errno));
  for (int i = 0; i < 2; i++) {
    fcntl(fds[i], F_SETFD, FD_CLOEXEC);
    fcntl(fds[i], F_SETFL, O_NONBLOCK);
  }
  wake_read = fds[0];
  wake_write = fds[1];
  return wake_read;
}

struct frame *frame_new(int cap) {
  struct frame *f = malloc(sizeof *f + cap);
  if (f) {
    memset(f, 0, sizeof *f);
    f->refs = 1;
  }
  return f;
}

void frame_unref(struct frame *f) {
  if (f && --f->refs == 0)
    free(f);
}

void hub_push(struct frame *f) {
  pthread_mutex_lock(&lock);
  if (waiting_bytes + f->len > WAITING_BYTES_MAX) {
    pthread_mutex_unlock(&lock);
    if (f->stream < NUM_VIDEO_STREAMS)
      hub_need_key[f->stream] = 1; /* the frames after a gap cannot be decoded */
    free(f);
    return;
  }
  int was_empty = !oldest;
  f->next = 0;
  if (was_empty)
    oldest = f;
  else
    newest->next = f;
  newest = f;
  waiting_bytes += f->len;
  pthread_mutex_unlock(&lock);

  if (was_empty && write(wake_write, "", 1) < 0) {
    /* the pipe is full, so the network thread is awake already */
  }
}

struct frame *hub_take_all(void) {
  char discard[64];
  while (read(wake_read, discard, sizeof discard) > 0) {
  }
  pthread_mutex_lock(&lock);
  struct frame *list = oldest;
  oldest = newest = 0;
  waiting_bytes = 0;
  pthread_mutex_unlock(&lock);
  return list;
}
