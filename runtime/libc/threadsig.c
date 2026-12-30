/* pthread_kill: a signal for one thread. Mac OS cannot interrupt a thread
 * from outside, so the signal waits here until the thread itself comes by:
 * at its next read or write, and inside a wait for a pipe, a terminal, a file
 * lock, a time or poll, which then ends with EINTR. That is what programs use
 * it for (cargo and rustc end a thread that waits for a token of the
 * jobserver this way). A thread that computes gets it at its next such call.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include "macos.h"

enum { WAITING = 16 };
static struct {
  volatile pthread_t to;        /* NULL: free */
  volatile unsigned long sigs;  /* a bit for each signal */
} waiting[WAITING];
volatile long __mac_thread_sigs; /* entries in use */

#if defined(__powerpc__)
#include "mp.h"
static volatile long lk;
#define LOCK() __mac_ll_lock(&lk)
#define UNLOCK() __mac_ll_unlock(&lk)
#else
#define LOCK() ((void)0)
#define UNLOCK() ((void)0)
#endif

int pthread_kill(pthread_t thread, int sig) {
  int i, at = -1;
  if (sig < 0 || sig >= 32 || !thread)
    return EINVAL;
  if (sig == 0)
    return 0;
  if (pthread_equal(thread, pthread_self())) {
    raise(sig);
    return 0;
  }
  LOCK();
  for (i = 0; i < WAITING; i++) {
    if (waiting[i].to == thread) {
      at = i;
      break;
    }
    if (!waiting[i].to && at < 0)
      at = i;
  }
  if (at >= 0) {
    if (!waiting[at].to) {
      waiting[at].to = thread;
      waiting[at].sigs = 0;
      __mac_thread_sigs++;
    }
    waiting[at].sigs |= 1UL << sig;
  }
  UNLOCK();
  return at < 0 ? EAGAIN : 0;
}

static unsigned long take(pthread_t me) {
  unsigned long sigs = 0;
  int i;
  LOCK();
  for (i = 0; i < WAITING; i++)
    if (waiting[i].to == me) {
      sigs = waiting[i].sigs;
      waiting[i].to = 0;
      __mac_thread_sigs--;
    }
  UNLOCK();
  return sigs;
}

int __mac_thread_signal(void) {
  unsigned long sigs;
  int sig;
  if (!__mac_thread_sigs || !(sigs = take(pthread_self())))
    return 0;
  for (sig = 1; sig < 32; sig++)
    if (sigs & (1UL << sig))
      raise(sig);
  errno = EINTR;
  return 1;
}

void __mac_thread_ended(void *thread) {
  if (__mac_thread_sigs)
    take((pthread_t)thread);
}

/* The program has one mask, for all its threads. */
int pthread_sigmask(int how, const sigset_t *restrict set, sigset_t *restrict old) {
  int e = errno, r = sigprocmask(how, set, old) ? errno : 0;
  errno = e;
  return r;
}
