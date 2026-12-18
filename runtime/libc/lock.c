/* picolibc's locks (sys/lock.h, "retargetable locking"): the locks of its
 * stdio FILEs (flockfile, and every stdio call on a FILE) and its global
 * lock (__LIBC_LOCK: atexit, getenv and setenv, the time zone), over the
 * library's recursive pthread mutexes, which work in every thread mode
 * (mp.h). build-libc.sh builds picolibc with them on PowerPC, where the
 * threads may be preemptive MP tasks; on 68k (cooperative threads, a thread
 * switch only where a call waits) picolibc is built single-threaded and
 * nothing calls these.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <pthread.h>
#include <stdlib.h>

struct __lock {
  pthread_mutex_t m;
};
typedef struct __lock *_LOCK_T;

/* picolibc's global lock (sys/lock.h names it). */
struct __lock __lock___libc_recursive_mutex = {PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP};

void __retarget_lock_init(_LOCK_T *lock);
void __retarget_lock_init_recursive(_LOCK_T *lock);
void __retarget_lock_close(_LOCK_T lock);
void __retarget_lock_close_recursive(_LOCK_T lock);
void __retarget_lock_acquire(_LOCK_T lock);
void __retarget_lock_acquire_recursive(_LOCK_T lock);
void __retarget_lock_release(_LOCK_T lock);
void __retarget_lock_release_recursive(_LOCK_T lock);

/* Makes a lock (a FILE's, at its first stdio call, under the global lock).
   Every lock is recursive: a plain one is only ever taken once by a thread,
   so that changes nothing. Without memory the lock stays NULL, and is not
   taken (the FILE is used without a lock, as before). */
void __retarget_lock_init_recursive(_LOCK_T *lock) {
  struct __lock *l = malloc(sizeof *l);
  if (l) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&l->m, &a);
    pthread_mutexattr_destroy(&a);
  }
  *lock = l;
}

void __retarget_lock_init(_LOCK_T *lock) {
  __retarget_lock_init_recursive(lock);
}

void __retarget_lock_close_recursive(_LOCK_T lock) {
  if (lock && lock != &__lock___libc_recursive_mutex) {
    pthread_mutex_destroy(&lock->m);
    free(lock);
  }
}

void __retarget_lock_close(_LOCK_T lock) {
  __retarget_lock_close_recursive(lock);
}

void __retarget_lock_acquire_recursive(_LOCK_T lock) {
  if (lock)
    pthread_mutex_lock(&lock->m);
}

void __retarget_lock_acquire(_LOCK_T lock) {
  __retarget_lock_acquire_recursive(lock);
}

void __retarget_lock_release_recursive(_LOCK_T lock) {
  if (lock)
    pthread_mutex_unlock(&lock->m);
}

void __retarget_lock_release(_LOCK_T lock) {
  __retarget_lock_release_recursive(lock);
}
