/* Linux's epoll and eventfd, for programs whose event loop is made for them.
 *
 * A preemptive task that waits sleeps on its semaphore, which it puts among
 * the waiters of each descriptor of the set (watch): sockets and eventfds
 * signal it when they change. Pipes and terminals signal nothing: with one of
 * these in the set the task looks often, as posix.c's task_poll does. The
 * main thread waits as poll does.
 *
 * docs/posix.md tells what is different from Linux.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include "macos.h"
#include "mp.h"
#include "proc.h"
#include <Events.h>
#if defined(__powerpc__)
#include <Multiprocessing.h>
#endif

/* ---- waiters ---- */

/* The semaphores of the tasks that wait for an object (0: free). */
#define WAITERS 4
struct waiters {
  volatile unsigned long sem[WAITERS];
};

/* Adds or removes a semaphore. Gives 0 when there is no room. */
static int waiter(struct waiters *w, unsigned long sem, int on) {
  int i;
  for (i = 0; i < WAITERS; i++) {
    unsigned long old = on ? 0 : sem;
    if (__atomic_compare_exchange_n(&w->sem[i], &old, on ? sem : 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
      return 1;
  }
  return 0;
}

static void wake(struct waiters *w) {
#if defined(__powerpc__)
  int i;
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  for (i = 0; i < WAITERS; i++) {
    unsigned long s = __atomic_load_n(&w->sem[i], __ATOMIC_ACQUIRE);
    if (s)
      MPSignalSemaphore((MPSemaphoreID)s);
  }
#else
  (void)w;
#endif
}

static int is_direct(void *obj) {
  (void)obj;
  return 1;
}

static long no_bytes(void *obj) {
  (void)obj;
  return 0;
}

/* ---- eventfd ---- */

struct event {
  struct waiters w;
  volatile long lk;
  uint64_t count;
  unsigned long writes;         /* for EPOLLET */
  int one;                      /* EFD_SEMAPHORE */
};

static long event_read(void *obj, void *buf, size_t n, int nonblock) {
  struct event *e = obj;
  uint64_t v;
  if (n < sizeof v) {
    errno = EINVAL;
    return -1;
  }
  for (;;) {
    __mac_ll_lock(&e->lk);
    v = e->count;
    if (v)
      e->count = e->one ? v - 1 : 0;
    __mac_ll_unlock(&e->lk);
    if (v)
      break;
    if (nonblock) {
      errno = EAGAIN;
      return -1;
    }
    if (__mac_thread_signal())
      return -1;
    usleep(1000);
  }
  if (e->one)
    v = 1;
  memcpy(buf, &v, sizeof v);
  return sizeof v;
}

/* A count that is full gives EAGAIN also without O_NONBLOCK. */
static long event_write(void *obj, const void *buf, size_t n, int nonblock) {
  struct event *e = obj;
  uint64_t v;
  int full;
  (void)nonblock;
  if (n >= sizeof v)
    memcpy(&v, buf, sizeof v);
  if (n < sizeof v || v == UINT64_MAX) {
    errno = EINVAL;
    return -1;
  }
  __mac_ll_lock(&e->lk);
  full = e->count > UINT64_MAX - 1 - v;
  if (!full) {
    e->count += v;
    e->writes++;
  }
  __mac_ll_unlock(&e->lk);
  if (full) {
    errno = EAGAIN;
    return -1;
  }
  wake(&e->w);
  return sizeof v;
}

static short event_ready(void *obj) {
  struct event *e = obj;
  short r;
  __mac_ll_lock(&e->lk);
  r = (short)((e->count ? POLLIN : 0) | (e->count < UINT64_MAX - 1 ? POLLOUT : 0));
  __mac_ll_unlock(&e->lk);
  return r;
}

static int event_close(void *obj) {
  free(obj);
  return 0;
}

static int event_watch(void *obj, unsigned long sem, int on) {
  return waiter(&((struct event *)obj)->w, sem, on);
}

static const struct __mac_fd_ops event_ops = {event_read, event_write, event_ready, event_close, no_bytes, 0,
                                              is_direct,  NULL,        event_watch, NULL};

int eventfd(unsigned initial, int flags) {
  struct event *e;
  int fd;
  if (flags & ~(EFD_SEMAPHORE | EFD_CLOEXEC | EFD_NONBLOCK)) {
    errno = EINVAL;
    return -1;
  }
  e = calloc(1, sizeof *e);
  if (!e) {
    errno = ENOMEM;
    return -1;
  }
  e->count = initial;
  e->one = flags & EFD_SEMAPHORE;
  fd = __mac_fd_new(&event_ops, e, O_RDWR | (flags & O_NONBLOCK));
  if (fd < 0) {
    int err = errno;
    free(e);
    errno = err;
    return -1;
  }
  if (flags & EFD_CLOEXEC)
    fcntl(fd, F_SETFD, FD_CLOEXEC);
  return fd;
}

int eventfd_read(int fd, eventfd_t *value) {
  return read(fd, value, sizeof *value) == sizeof *value ? 0 : -1;
}

int eventfd_write(int fd, eventfd_t value) {
  return write(fd, &value, sizeof value) == sizeof value ? 0 : -1;
}

/* ---- the set ---- */

struct entry {
  int fd;
  uint32_t events;
  uint64_t data;
  int off;                      /* EPOLLONESHOT gave its event */
  unsigned long writes;         /* the eventfd's, at its last event (EPOLLET) */
};

struct set {
  struct waiters w;             /* the tasks in epoll_wait */
  volatile long lk;
  volatile unsigned long change; /* goes up when the entries change */
  struct set *next;
  int n;
  int first;                    /* where the next wait starts to look */
  struct entry e[MAC_NFD];
};

/* All sets, for closed(). Its lock comes before a set's. */
static struct set *sets;
static volatile long sets_lk;

static struct entry *find(struct set *s, int fd) {
  int i;
  for (i = 0; i < s->n; i++)
    if (s->e[i].fd == fd)
      return &s->e[i];
  return NULL;
}

/* __mac_fd_closed: descriptor fd is about to close. */
static void closed(int fd) {
  struct set *s;
  __mac_ll_lock(&sets_lk);
  for (s = sets; s; s = s->next) {
    struct entry *e;
    int had;
    __mac_ll_lock(&s->lk);
    e = find(s, fd);
    had = e != NULL;
    if (had) {
      *e = s->e[--s->n];
      s->change++;
    }
    __mac_ll_unlock(&s->lk);
    if (had)
      wake(&s->w);              /* a wait holds the descriptor's object */
  }
  __mac_ll_unlock(&sets_lk);
}

static long set_read(void *obj, void *buf, size_t n, int nonblock) {
  (void)obj;
  (void)buf;
  (void)n;
  (void)nonblock;
  errno = EINVAL;
  return -1;
}

static long set_write(void *obj, const void *buf, size_t n, int nonblock) {
  return set_read(obj, (void *)buf, n, nonblock);
}

static int set_close(void *obj) {
  struct set **p;
  __mac_ll_lock(&sets_lk);
  for (p = &sets; *p != obj; p = &(*p)->next)
    ;
  *p = (*p)->next;
  __mac_ll_unlock(&sets_lk);
  free(obj);
  return 0;
}

/* ---- what is ready ---- */

/* A descriptor, kept during a wait. h is NULL when only the main thread may
   look at it, and for the console. */
struct held {
  void *h, *obj;
  const struct __mac_fd_ops *ops;
  int fd;
  int listed;                   /* it wakes the task */
};

static void hold(struct held *x, int fd, unsigned long sem) {
  memset(x, 0, sizeof *x);
  x->fd = fd;
  if (__mac_fd_console(fd) || (__mac_mp_on_task() && !__mac_fd_direct(fd)))
    return;
  x->h = __mac_fd_hold(fd, &x->ops, &x->obj);
  if (x->h && x->ops && x->ops->watch && sem)
    x->listed = x->ops->watch(x->obj, sem, 1);
}

static void release(struct held *x, unsigned long sem) {
  if (x->listed)
    x->ops->watch(x->obj, sem, 0);
  if (x->h)
    __mac_fd_put(x->h);
}

static void poll_now(void *p) {
  poll(p, 1, 0);
}

/* The events of x that are true now. A look that the main thread has to make
   costs a task a turn of that thread: *routed tells that one is needed, and
   it is made when may_route. */
static uint32_t look(const struct held *x, uint32_t events, int may_route, int *routed) {
  int r;
  uint32_t now;
  if (x->h && x->ops) {
    r = x->ops->ready(x->obj);
  } else {
    struct pollfd p;
    p.fd = x->fd;
    p.events = (short)((events & EPOLLIN ? POLLIN : 0) | (events & EPOLLOUT ? POLLOUT : 0));
    p.revents = 0;
    if (__mac_mp_on_task()) {
      *routed = 1;
      if (!may_route)
        return 0;
    }
#if defined(__powerpc__)
    if (__mac_mp_on_task())
      __mac_blue_call_wait(poll_now, &p);
    else
#endif
      poll_now(&p);
    r = p.revents;
  }
  now = (r & POLLIN ? EPOLLIN : 0) | (r & POLLOUT ? EPOLLOUT : 0) | (r & POLLPRI ? EPOLLPRI : 0) |
        (r & POLLERR ? EPOLLERR : 0) | (r & POLLHUP ? EPOLLHUP : 0);
  return now & (events | EPOLLERR | EPOLLHUP);
}

/* The events to give for x, whose entry was e. */
static uint32_t due(struct set *s, struct held *x, const struct entry *entry, int may_route, int *routed) {
  struct entry e = *entry;
  uint32_t r;
  int edge = (e.events & EPOLLET) && x->ops == &event_ops;
  struct event *v = x->obj;
  unsigned long writes = edge ? __atomic_load_n(&v->writes, __ATOMIC_ACQUIRE) : 0;
  if (e.off || (edge && writes == e.writes))
    return 0;
  r = look(x, e.events, may_route, routed);
  if (r && (edge || (e.events & EPOLLONESHOT))) {
    struct entry *now;
    __mac_ll_lock(&s->lk);
    now = find(s, x->fd);
    if (now) {
      now->writes = writes;
      now->off = (e.events & EPOLLONESHOT) != 0;
    }
    __mac_ll_unlock(&s->lk);
  }
  return r;
}

/* A set in another set or in poll is ready when one of its own is. */
static short set_ready(void *obj) {
  struct set *s = obj;
  struct entry e;
  int i, more = 1, routed;
  for (i = 0; more; i++) {
    struct held x;
    uint32_t r;
    __mac_ll_lock(&s->lk);
    more = i < s->n;
    if (more)
      e = s->e[i];
    __mac_ll_unlock(&s->lk);
    if (!more || e.off)
      continue;
    hold(&x, e.fd, 0);
    r = look(&x, e.events, 1, &routed);
    if (r && (e.events & EPOLLET) && x.ops == &event_ops && ((struct event *)x.obj)->writes == e.writes)
      r = 0;
    release(&x, 0);
    if (r)
      return POLLIN;
  }
  return 0;
}

/* No watch: who waits for a set as a descriptor looks at it often. */
static const struct __mac_fd_ops set_ops = {set_read,  set_write, set_ready, set_close, no_bytes, 0,
                                            is_direct, NULL,      NULL,      NULL};

/* ---- the calls ---- */

int epoll_create1(int flags) {
  struct set *s;
  int fd;
  if (flags & ~EPOLL_CLOEXEC) {
    errno = EINVAL;
    return -1;
  }
  s = calloc(1, sizeof *s);
  if (!s) {
    errno = ENOMEM;
    return -1;
  }
  __mac_ll_lock(&sets_lk);
  __mac_fd_closed = closed;
  s->next = sets;
  sets = s;
  __mac_ll_unlock(&sets_lk);
  fd = __mac_fd_new(&set_ops, s, O_RDWR);
  if (fd < 0) {
    int err = errno;
    set_close(s);
    errno = err;
    return -1;
  }
  if (flags & EPOLL_CLOEXEC)
    fcntl(fd, F_SETFD, FD_CLOEXEC);
  return fd;
}

int epoll_create(int size) {
  if (size <= 0) {
    errno = EINVAL;
    return -1;
  }
  return epoll_create1(0);
}

/* 0, or why fd cannot be in a set. */
static int refused(int fd) {
  const struct __mac_fd_ops *ops = __mac_fd_ops(fd);
  if (fcntl(fd, F_GETFD) < 0)
    return EBADF;
  if (ops ? ops->mode == S_IFDIR : !__mac_fd_console(fd))
    return EPERM;
  return 0;
}

int epoll_ctl(int ep, int op, int fd, struct epoll_event *event) {
  void *h;
  struct set *s;
  struct entry *e;
  int err = refused(fd);
  if (err) {
    errno = err;
    return -1;
  }
  s = __mac_fd_get(ep, &set_ops, NULL, &h);
  if (!s) {
    if (errno == ENOTSOCK)
      errno = EINVAL;
    return -1;
  }
  __mac_ll_lock(&s->lk);
  e = find(s, fd);
  if (ep == fd || op < EPOLL_CTL_ADD || op > EPOLL_CTL_MOD)
    err = EINVAL;
  else if (op != EPOLL_CTL_ADD && !e)
    err = ENOENT;
  else if (op == EPOLL_CTL_ADD && e)
    err = EEXIST;
  else if (op == EPOLL_CTL_DEL)
    *e = s->e[--s->n];
  else {
    if (!e)
      e = &s->e[s->n++];        /* there is room for every descriptor */
    memset(e, 0, sizeof *e);
    e->fd = fd;
    e->events = event->events;
    e->data = event->data.u64;
  }
  if (!err)
    s->change++;
  __mac_ll_unlock(&s->lk);
  if (!err)
    wake(&s->w);
  __mac_fd_put(h);
  if (!err)
    return 0;
  errno = err;
  return -1;
}

#if defined(__powerpc__)
/* When a wait last found something (__mac_microseconds): soon after that the
   next look is, at what wakes nobody. */
static volatile unsigned long moved;

/* The task's sleep between two looks, until end (0: for ever). */
static void sleep_on(struct held *x, int n, int all_listed, unsigned long long end) {
  unsigned long long now = __mac_microseconds(), till = now + 100000; /* nothing wakes the task for a signal */
  int i;
  if (!all_listed) {
    unsigned long quiet = (unsigned long)now - moved;
    till = now + (quiet < 20000 ? 500 : quiet < 200000 ? 4000 : 10000);
  }
  for (i = 0; i < n; i++) {
    unsigned long long again = x[i].listed && x[i].ops->again ? x[i].ops->again(x[i].obj) : 0;
    if (again && again < till)
      till = again;
  }
  __mac_mp_block(end && end < till ? end : till);
}
#endif

int epoll_wait(int ep, struct epoll_event *out, int max, int timeout) {
  void *h;
  struct set *s;
  struct held *held;
  struct entry *copy;
  unsigned long seen = 0, sem = 0;
  unsigned long end_tick = TickCount() + (timeout > 0 ? ((unsigned long)timeout * 60 + 999) / 1000 : 0);
  unsigned long long end = timeout > 0 ? __mac_microseconds() + (unsigned long long)timeout * 1000 : 0;
  int n = 0, found = 0, first = 1, err = 0, i;
#if defined(__powerpc__)
  int all_listed = 1;
  unsigned long long route_at = 0;
#endif
  if (max <= 0) {
    errno = EINVAL;
    return -1;
  }
  s = __mac_fd_get(ep, &set_ops, NULL, &h);
  if (!s) {
    if (errno == ENOTSOCK)
      errno = EINVAL;
    return -1;
  }
  held = malloc(MAC_NFD * (sizeof *held + sizeof *copy));
  if (!held) {
    __mac_fd_put(h);
    errno = ENOMEM;
    return -1;
  }
  copy = (struct entry *)(held + MAC_NFD);
#if defined(__powerpc__)
  if (__mac_mp_on_task()) {
    sem = __mac_mp_self_sem();
    waiter(&s->w, sem, 1);
  }
#endif
  for (;;) {
    int routed = 0, may_route = 1, start, stale;
    stale = first || __atomic_load_n(&s->change, __ATOMIC_ACQUIRE) != seen;
    if (stale) {
      for (i = 0; i < n; i++)
        release(&held[i], sem);
      first = 0;
      __mac_ll_lock(&s->lk);
      seen = s->change;
      n = s->n;
      memcpy(copy, s->e, (size_t)n * sizeof *copy);
      __mac_ll_unlock(&s->lk);
#if defined(__powerpc__)
      all_listed = 1;
#endif
      for (i = 0; i < n; i++) {
        hold(&held[i], copy[i].fd, sem);
#if defined(__powerpc__)
        if (!held[i].listed)
          all_listed = 0;
#endif
      }
      __atomic_thread_fence(__ATOMIC_SEQ_CST);
    }
#if defined(__powerpc__)
    if (sem)
      may_route = __mac_microseconds() >= route_at;
#endif
    start = n ? s->first++ % n : 0;
    for (i = 0; i < n && found < max; i++) {
      int at = (start + i) % n;
      uint32_t r = due(s, &held[at], &copy[at], may_route, &routed);
      if (!r)
        continue;
      out[found].events = r;
      out[found].data.u64 = copy[at].data;
      found++;
    }
    if (found || timeout == 0)
      break;
    if (__mac_thread_signal() || __mac_winched()) {
      err = EINTR;
      break;
    }
    if (end && __mac_microseconds() >= end)
      break;
#if defined(__powerpc__)
    if (sem) {
      if (routed && may_route)
        route_at = __mac_microseconds() + 10000;
      sleep_on(held, n, all_listed, end);
      continue;
    }
#endif
    __mac_wait_till(timeout > 0 ? end_tick | !end_tick : 0);
    __mac_wait();
  }
  for (i = 0; i < n; i++)
    release(&held[i], sem);
  free(held);
#if defined(__powerpc__)
  if (found)
    moved = (unsigned long)__mac_microseconds();
  if (sem)
    waiter(&s->w, sem, 0);
#endif
  if (!sem) {
    __mac_wait_till(0);
    if (found)
      __mac_wait_over();
  }
  __mac_fd_put(h);
  if (err) {
    errno = err;
    return -1;
  }
  return found;
}

int epoll_pwait(int ep, struct epoll_event *out, int max, int timeout, const sigset_t *mask) {
  sigset_t old;
  int r, err;
  if (!mask)
    return epoll_wait(ep, out, max, timeout);
  sigprocmask(SIG_SETMASK, mask, &old);
  r = epoll_wait(ep, out, max, timeout);
  err = errno;
  sigprocmask(SIG_SETMASK, &old, NULL);
  errno = err;
  return r;
}
