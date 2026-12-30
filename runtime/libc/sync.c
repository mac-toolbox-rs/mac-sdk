/* Semaphores and read-write locks, over the library's mutexes and conditions,
 * which work in every thread mode (mp.h).
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>

int sem_init(sem_t *s, int shared, unsigned value) {
  if (shared || value > SEM_VALUE_MAX) {
    errno = shared ? ENOSYS : EINVAL;
    return -1;
  }
  pthread_mutex_init(&s->__m, NULL);
  pthread_cond_init(&s->__c, NULL);
  s->__value = value;
  return 0;
}

int sem_destroy(sem_t *s) {
  pthread_cond_destroy(&s->__c);
  pthread_mutex_destroy(&s->__m);
  return 0;
}

int sem_wait(sem_t *s) {
  pthread_mutex_lock(&s->__m);
  while (!s->__value)
    pthread_cond_wait(&s->__c, &s->__m);
  s->__value--;
  pthread_mutex_unlock(&s->__m);
  return 0;
}

int sem_trywait(sem_t *s) {
  int got;
  pthread_mutex_lock(&s->__m);
  got = s->__value != 0;
  if (got)
    s->__value--;
  pthread_mutex_unlock(&s->__m);
  if (got)
    return 0;
  errno = EAGAIN;
  return -1;
}

int sem_timedwait(sem_t *s, const struct timespec *until) {
  int e = 0, got;
  pthread_mutex_lock(&s->__m);
  while (!s->__value && !e)
    e = pthread_cond_timedwait(&s->__c, &s->__m, until);
  got = s->__value != 0;
  if (got)
    s->__value--;
  pthread_mutex_unlock(&s->__m);
  if (got)
    return 0;
  errno = e;
  return -1;
}

int sem_post(sem_t *s) {
  int full;
  pthread_mutex_lock(&s->__m);
  full = s->__value == SEM_VALUE_MAX;
  if (!full) {
    s->__value++;
    pthread_cond_signal(&s->__c);
  }
  pthread_mutex_unlock(&s->__m);
  if (!full)
    return 0;
  errno = EOVERFLOW;
  return -1;
}

int sem_getvalue(sem_t *s, int *value) {
  *value = (int)s->__value;
  return 0;
}

int pthread_rwlockattr_init(pthread_rwlockattr_t *a) {
  *a = 0;
  return 0;
}

int pthread_rwlockattr_destroy(pthread_rwlockattr_t *a) {
  (void)a;
  return 0;
}

int pthread_rwlock_init(pthread_rwlock_t *l, const pthread_rwlockattr_t *a) {
  (void)a;
  pthread_mutex_init(&l->__m, NULL);
  pthread_cond_init(&l->__c, NULL);
  l->__state = 0;
  return 0;
}

int pthread_rwlock_destroy(pthread_rwlock_t *l) {
  pthread_cond_destroy(&l->__c);
  pthread_mutex_destroy(&l->__m);
  return 0;
}

/* A writer that waits does not stop new readers, so a thread may lock for
   reading twice. */
static int take(pthread_rwlock_t *l, int write, int wait) {
  int free;
  pthread_mutex_lock(&l->__m);
  while (!(free = write ? !l->__state : l->__state >= 0) && wait)
    pthread_cond_wait(&l->__c, &l->__m);
  if (free)
    l->__state = write ? -1 : l->__state + 1;
  pthread_mutex_unlock(&l->__m);
  return free ? 0 : EBUSY;
}

int pthread_rwlock_rdlock(pthread_rwlock_t *l) {
  return take(l, 0, 1);
}

int pthread_rwlock_tryrdlock(pthread_rwlock_t *l) {
  return take(l, 0, 0);
}

int pthread_rwlock_wrlock(pthread_rwlock_t *l) {
  return take(l, 1, 1);
}

int pthread_rwlock_trywrlock(pthread_rwlock_t *l) {
  return take(l, 1, 0);
}

int pthread_rwlock_unlock(pthread_rwlock_t *l) {
  int held;
  pthread_mutex_lock(&l->__m);
  held = l->__state != 0;
  if (held)
    l->__state = l->__state < 0 ? 0 : l->__state - 1;
  if (!l->__state)
    pthread_cond_broadcast(&l->__c);
  pthread_mutex_unlock(&l->__m);
  return held ? 0 : EPERM;
}
