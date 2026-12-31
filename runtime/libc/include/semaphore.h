/* POSIX's unnamed semaphores for the classic Mac OS, for the threads of one
 * program (runtime/libc/sync.c).
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#ifndef _SEMAPHORE_H
#define _SEMAPHORE_H
#include <pthread.h>
#include <time.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  pthread_mutex_t __m;
  pthread_cond_t __c;
  unsigned __value;
} sem_t;

#define SEM_VALUE_MAX 0x7FFFFFFF

int sem_init(sem_t *s, int shared, unsigned value);
int sem_destroy(sem_t *s);
int sem_wait(sem_t *s);
int sem_trywait(sem_t *s);
int sem_timedwait(sem_t *s, const struct timespec *until);
int sem_post(sem_t *s);
int sem_getvalue(sem_t *s, int *value);
#ifdef __cplusplus
}
#endif
#endif
