/* Checks the calls for event loops (epoll, eventfd), semaphores, read-write
 * locks, preadv and pwritev, and the network's interfaces. tests/run.sh runs
 * it in tools/sim68k.py and tools/simppc.py; on Mac OS 9 its threads are
 * preemptive, and one that sleeps in epoll_wait is woken by another. The lines
 * are in "epoll Output"; "all ok" is the last.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

static int bad;

static void check(const char *what, int ok) {
  printf("%s %s\n", ok ? "ok" : "FAILED", what);
  fflush(stdout);
  if (!ok)
    bad++;
}

static struct epoll_event got[8];

static int add(int ep, int op, int fd, uint32_t events, uint64_t data) {
  struct epoll_event e;
  e.events = events;
  e.data.u64 = data;
  return epoll_ctl(ep, op, fd, &e);
}

/* One event, of data with these bits. */
static int one(int ep, uint64_t data, uint32_t events) {
  memset(got, 0, sizeof got);
  return epoll_wait(ep, got, 8, 0) == 1 && got[0].data.u64 == data && got[0].events == events;
}

static int none(int ep) {
  return epoll_wait(ep, got, 8, 0) == 0;
}

static long ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void set(void) {
  uint64_t big = 0x123456789ABCDEF0ULL, v;
  int ep = epoll_create1(EPOLL_CLOEXEC), p[2], s[2], e, f, copy;
  long t;
  check("epoll_create1", ep >= 0 && fcntl(ep, F_GETFD) == FD_CLOEXEC);
  check("epoll_create", epoll_create(0) == -1 && errno == EINVAL);
  check("pipe", pipe(p) == 0);
  check("add", add(ep, EPOLL_CTL_ADD, p[0], EPOLLIN, big) == 0);
  check("add again", add(ep, EPOLL_CTL_ADD, p[0], EPOLLIN, 1) == -1 && errno == EEXIST);
  check("change what is not there", add(ep, EPOLL_CTL_MOD, p[1], EPOLLOUT, 1) == -1 && errno == ENOENT);
  check("a set in itself", add(ep, EPOLL_CTL_ADD, ep, EPOLLIN, 1) == -1 && errno == EINVAL);
  check("no set", add(p[0], EPOLL_CTL_ADD, p[1], EPOLLIN, 1) == -1 && errno == EINVAL);
  check("nothing yet", none(ep));
  t = ms();
  check("time-out", epoll_wait(ep, got, 8, 100) == 0 && ms() - t >= 80);
  check("write", write(p[1], "ab", 2) == 2);
  check("readable", one(ep, big, EPOLLIN));
  check("still readable", one(ep, big, EPOLLIN));
  check("one shot", add(ep, EPOLL_CTL_MOD, p[0], EPOLLIN | EPOLLONESHOT, 7) == 0 && one(ep, 7, EPOLLIN) && none(ep));
  check("armed again", add(ep, EPOLL_CTL_MOD, p[0], EPOLLIN | EPOLLONESHOT, 8) == 0 && one(ep, 8, EPOLLIN));
  add(ep, EPOLL_CTL_MOD, p[0], EPOLLIN, 9);
  copy = dup(p[0]);
  close(p[0]);
  check("closed", none(ep) && epoll_ctl(ep, EPOLL_CTL_DEL, p[0], NULL) == -1 && errno == EBADF);
  close(copy);
  close(p[1]);
  f = open("epoll.txt", O_RDWR | O_CREAT | O_TRUNC, 0666);
  check("no file", f >= 0 && add(ep, EPOLL_CTL_ADD, f, EPOLLIN, 1) == -1 && errno == EPERM);
  {
    char a[3], b[3];
    struct iovec w[2] = {{"abc", 3}, {"def", 3}}, r[2] = {{a, 3}, {b, 3}};
    check("pwritev", pwritev(f, w, 2, 2) == 6 && lseek(f, 0, SEEK_CUR) == 0);
    check("preadv", preadv(f, r, 2, 3) == 5 && memcmp(a, "bcd", 3) == 0 && memcmp(b, "ef", 2) == 0);
  }
  close(f);
  unlink("epoll.txt");

  check("socketpair", socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0);
  check("writable", add(ep, EPOLL_CTL_ADD, s[0], EPOLLIN | EPOLLOUT, 3) == 0 && one(ep, 3, EPOLLOUT));
  check("both", write(s[1], "x", 1) == 1 && one(ep, 3, EPOLLIN | EPOLLOUT));
  check("delete", epoll_ctl(ep, EPOLL_CTL_DEL, s[0], NULL) == 0 && none(ep));
  close(s[0]);
  close(s[1]);

  e = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  check("eventfd", e >= 0 && read(e, &v, 8) == -1 && errno == EAGAIN);
  check("edge", add(ep, EPOLL_CTL_ADD, e, EPOLLIN | EPOLLET, 4) == 0 && none(ep) && eventfd_write(e, 2) == 0 &&
                    one(ep, 4, EPOLLIN) && none(ep));
  check("next edge", eventfd_write(e, 3) == 0 && one(ep, 4, EPOLLIN) && none(ep));
  check("count", eventfd_read(e, &v) == 0 && v == 5);
  check("short", read(e, &v, 4) == -1 && errno == EINVAL);
  check("level", add(ep, EPOLL_CTL_MOD, e, EPOLLIN, 5) == 0 && none(ep) && eventfd_write(e, 1) == 0 &&
                     one(ep, 5, EPOLLIN) && one(ep, 5, EPOLLIN));
  f = epoll_create1(0);
  check("a set in a set", add(f, EPOLL_CTL_ADD, ep, EPOLLIN, 6) == 0 && one(f, 6, EPOLLIN));
  close(f);
  close(e);
  e = eventfd(2, EFD_SEMAPHORE | EFD_NONBLOCK);
  check("semaphore", eventfd_read(e, &v) == 0 && v == 1 && eventfd_read(e, &v) == 0 && v == 1 &&
                         eventfd_read(e, &v) == -1);
  close(e);
  close(ep);
}

static int wake_ep, wake_fd, wakes;
static volatile long sent;

static void *waker(void *arg) {
  int i;
  (void)arg;
  for (i = 0; i < wakes; i++) {
    usleep(20000);
    sent = ms();
    eventfd_write(wake_fd, 1);
  }
  return NULL;
}

static void wake(void) {
  pthread_t t;
  int i, good = 1;
  long worst = 0;
  wakes = 10;
  wake_ep = epoll_create1(0);
  wake_fd = eventfd(0, EFD_NONBLOCK);
  add(wake_ep, EPOLL_CTL_ADD, wake_fd, EPOLLIN | EPOLLET, 1);
  check("thread", pthread_create(&t, NULL, waker, NULL) == 0);
  for (i = 0; i < wakes; i++) {
    good &= epoll_wait(wake_ep, got, 8, 5000) == 1;
    if (ms() - sent > worst)
      worst = ms() - sent;
  }
  pthread_join(t, NULL);
  check("woken by a thread", good);
  printf("the longest wait for a wake: %ld ms\n", worst);
  close(wake_fd);
  close(wake_ep);
}

static sem_t sem;
static pthread_rwlock_t rw = PTHREAD_RWLOCK_INITIALIZER;
static long counted;

static void *counter(void *arg) {
  int i;
  for (i = 0; i < 500; i++) {
    pthread_rwlock_wrlock(&rw);
    counted++;
    pthread_rwlock_unlock(&rw);
    pthread_rwlock_rdlock(&rw);
    if (counted < i)
      *(int *)arg = 1;
    pthread_rwlock_unlock(&rw);
  }
  sem_post(&sem);
  return NULL;
}

static void locks(void) {
  pthread_t t[3];
  struct timespec until;
  int i, wrong = 0, v;
  sigset_t s, old;
  check("sem_init", sem_init(&sem, 0, 0) == 0 && sem_trywait(&sem) == -1 && errno == EAGAIN);
  clock_gettime(CLOCK_REALTIME, &until);
  check("sem_timedwait", sem_timedwait(&sem, &until) == -1 && errno == ETIMEDOUT);
  for (i = 0; i < 3; i++)
    pthread_create(&t[i], NULL, counter, &wrong);
  for (i = 0; i < 3; i++)
    sem_wait(&sem);
  for (i = 0; i < 3; i++)
    pthread_join(t[i], NULL);
  check("rwlock", counted == 1500 && !wrong);
  check("sem_getvalue", sem_getvalue(&sem, &v) == 0 && v == 0);
  check("tryrdlock", pthread_rwlock_rdlock(&rw) == 0 && pthread_rwlock_tryrdlock(&rw) == 0 &&
                         pthread_rwlock_trywrlock(&rw) == EBUSY && pthread_rwlock_unlock(&rw) == 0 &&
                         pthread_rwlock_unlock(&rw) == 0 && pthread_rwlock_unlock(&rw) == EPERM);
  check("trywrlock", pthread_rwlock_trywrlock(&rw) == 0 && pthread_rwlock_tryrdlock(&rw) == EBUSY &&
                         pthread_rwlock_unlock(&rw) == 0);
  sigemptyset(&s);
  sigaddset(&s, SIGUSR1);
  check("pthread_sigmask", pthread_sigmask(SIG_BLOCK, &s, NULL) == 0 && pthread_sigmask(SIG_SETMASK, NULL, &old) == 0 &&
                               sigismember(&old, SIGUSR1) && pthread_sigmask(SIG_UNBLOCK, &s, NULL) == 0);
}

static void interfaces(void) {
  struct ifaddrs *list, *i;
  char name[IF_NAMESIZE], text[INET_ADDRSTRLEN], mask[INET_ADDRSTRLEN];
  int n = 0;
  check("getifaddrs", getifaddrs(&list) == 0);
  for (i = list; i; i = i->ifa_next, n++) {
    inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, text, sizeof text);
    inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_netmask)->sin_addr, mask, sizeof mask);
    printf("%s %s mask %s\n", i->ifa_name, text, mask);
  }
  check("loopback", list->ifa_flags & IFF_LOOPBACK && !strcmp(list->ifa_name, "lo0") && n <= 2);
  freeifaddrs(list);
  check("names", if_nametoindex("lo0") == 1 && !strcmp(if_indextoname(2, name), "en0") && !if_nametoindex("x"));
}

int main(void) {
  set();
  locks();
  wake();
  interfaces();
  puts(bad ? "FAILED" : "all ok");
  return bad != 0;
}
