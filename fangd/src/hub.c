#include "fangd.h"
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

volatile int hub_want[NSTREAM], hub_key[2], hub_snap;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static struct frame *head, *tail;
static int pending, wake[2] = { -1, -1 };
#define PENDING_MAX (2 * 1024 * 1024) /* the network thread is stuck: drop, do not eat the RAM */

int hub_init(void) {
  if (pipe(wake)) fatal("pipe: %s", strerror(errno));
  for (int i = 0; i < 2; i++) { fcntl(wake[i], F_SETFD, FD_CLOEXEC); fcntl(wake[i], F_SETFL, O_NONBLOCK); }
  return wake[0];
}
struct frame *frame_new(int cap) {
  struct frame *f = malloc(sizeof *f + cap);
  if (f) { memset(f, 0, sizeof *f); f->ref = 1; }
  return f;
}
void hub_push(struct frame *f) {
  pthread_mutex_lock(&mu);
  if (pending + f->len > PENDING_MAX) {
    pthread_mutex_unlock(&mu);
    if (f->stream < 2) hub_key[f->stream] = 1;
    free(f);
    return;
  }
  f->next = 0;
  int was_empty = !head;
  if (tail) tail->next = f; else head = f;
  tail = f; pending += f->len;
  pthread_mutex_unlock(&mu);
  if (was_empty && write(wake[1], "", 1) < 0) { /* pipe full: it is awake already */ }
}
struct frame *hub_take(void) {
  char junk[64];
  while (read(wake[0], junk, sizeof junk) > 0) {}
  pthread_mutex_lock(&mu);
  struct frame *f = head;
  head = tail = 0; pending = 0;
  pthread_mutex_unlock(&mu);
  return f;
}
void frame_unref(struct frame *f) { if (f && --f->ref == 0) free(f); }
