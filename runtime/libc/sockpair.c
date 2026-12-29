/* socketpair: two connected AF_UNIX sockets of this program. Each
 * direction is a ring of bytes in the program's heap, so no driver is in it
 * (unix.c needs the PPC Toolbox), and an MP task makes the calls itself.
 * A program that posix_spawn starts cannot have either end.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include "macos.h"
#include "socket.h"
#include <Events.h>
#if defined(__powerpc__)
#include "mp.h"
#include "proc.h"
#endif

#define RING 8192UL

struct ring {
  unsigned long head, len;
  int ended;                    /* nothing more is written */
  int unread;                   /* nobody reads any more */
  char buf[RING];
};

struct pair {
  volatile long lk;
  int open;
  struct ring to[2];            /* what the end with that number reads */
};

struct end {
  struct pair *p;
  int me;
};

#if defined(__powerpc__)
#define LOCK(p) __mac_ll_lock(&(p)->lk)
#define UNLOCK(p) __mac_ll_unlock(&(p)->lk)
#define CHANGED() __mac_changed()
#define PAUSE(t) __mac_ring_pause(t)
#define STOP() (__mac_canceled() || __mac_thread_signal())
#else
#define LOCK(p) ((void)(p))
#define UNLOCK(p) ((void)(p))
#define CHANGED() ((void)0)
#define PAUSE(t) ((void)(t), __mac_wait())
#define STOP() __mac_thread_signal()
#endif

static struct ring *mine(struct sock *k) {
  struct end *e = k->impl;
  return &e->p->to[e->me];
}

static struct ring *other(struct sock *k) {
  struct end *e = k->impl;
  return &e->p->to[!e->me];
}

/* A write that nobody can read. */
static long broken(void) {
#if defined(__powerpc__)
  __mac_sigpipe();
#else
  raise(SIGPIPE);
#endif
  errno = EPIPE;
  return -1;
}

static long pair_send(struct sock *k, const void *buf, size_t n, int nonblock, const struct sockaddr *to,
                      socklen_t tolen) {
  struct pair *p = ((struct end *)k->impl)->p;
  struct ring *r = other(k);
  size_t put = 0;
  int turns = 0;
  (void)tolen;
  if (to) {
    errno = EISCONN;
    return -1;
  }
  for (;;) {
    size_t before = put;
    int gone;
    LOCK(p);
    gone = r->ended || r->unread;
    while (!gone && put < n && r->len < RING) {
      size_t at = (r->head + r->len) % RING;
      size_t part = at >= r->head ? RING - at : r->head - at;
      if (part > n - put)
        part = n - put;
      memcpy(r->buf + at, (const char *)buf + put, part);
      r->len += part;
      put += part;
    }
    UNLOCK(p);
    if (put != before) {
      CHANGED();
      turns = 0;
    }
    if (put == n && !gone)
      return (long)put;
    if (gone)
      return put ? (long)put : broken();
    if (nonblock) {
      if (put)
        return (long)put;
      errno = EAGAIN;
      return -1;
    }
    PAUSE(&turns);
    if (k->aborted) {
      errno = EBADF;
      return put ? (long)put : -1;
    }
    if (STOP())
      return put ? (long)put : -1;
  }
}

static int pair_name(struct sock *k, int peer, struct sockaddr *a, socklen_t *len) {
  struct sockaddr_un un;
  (void)k;
  (void)peer;
  memset(&un, 0, sizeof un);    /* neither end has a name */
  un.sun_family = AF_UNIX;
  memcpy(a, &un, *len < sizeof un ? *len : sizeof un);
  *len = sizeof un;
  return 0;
}

static long pair_recv(struct sock *k, void *buf, size_t n, int nonblock, int peek, struct sockaddr *from,
                      socklen_t *fromlen) {
  struct pair *p = ((struct end *)k->impl)->p;
  struct ring *r = mine(k);
  unsigned long end = k->rcvtimeo ? TickCount() + (k->rcvtimeo * 60 + 999) / 1000 : 0;
  int turns = 0;
  if (n == 0)
    return 0;
  for (;;) {
    size_t got = 0, head, len;
    int last;
    LOCK(p);
    last = r->ended || k->rdshut;
    head = r->head;
    len = r->len;
    while (got < n && len) {
      size_t part = RING - head;
      if (part > len)
        part = len;
      if (part > n - got)
        part = n - got;
      memcpy((char *)buf + got, r->buf + head, part);
      head = (head + part) % RING;
      len -= part;
      got += part;
    }
    if (!peek) {
      r->head = head;
      r->len = len;
    }
    UNLOCK(p);
    if (got || last) {
      if (got && !peek)
        CHANGED();
      if (from && fromlen)
        pair_name(k, 1, from, fromlen);
      return (long)got;
    }
    if (nonblock || (end && (long)(end - TickCount()) <= 0)) {
      errno = EAGAIN;
      return -1;
    }
    PAUSE(&turns);
    if (k->aborted) {
      errno = EBADF;
      return -1;
    }
    if (STOP())
      return -1;
  }
}

static short pair_ready(struct sock *k) {
  struct pair *p = ((struct end *)k->impl)->p;
  struct ring *in = mine(k), *out = other(k);
  short ev = 0;
  LOCK(p);
  if (in->len || in->ended || k->rdshut)
    ev |= POLLIN;
  if (out->unread || out->ended || out->len < RING)
    ev |= POLLOUT;              /* a write comes back at once */
  if (in->ended && out->unread)
    ev |= POLLHUP;
  UNLOCK(p);
  return ev;
}

static long pair_nread(struct sock *k) { return (long)mine(k)->len; }

static int pair_shutdown(struct sock *k, int how) {
  struct pair *p = ((struct end *)k->impl)->p;
  LOCK(p);
  if (how != SHUT_WR) {
    k->rdshut = 1;
    mine(k)->unread = 1;
    mine(k)->len = 0;
  }
  if (how != SHUT_RD) {
    k->wrshut = 1;
    other(k)->ended = 1;
  }
  UNLOCK(p);
  CHANGED();
  return 0;
}

static void pair_close(struct sock *k) {
  struct end *e = k->impl;
  struct pair *p = e->p;
  int last;
  LOCK(p);
  mine(k)->unread = 1;
  other(k)->ended = 1;
  last = --p->open == 0;
  UNLOCK(p);
  CHANGED();
  if (last)
    free(p);
  free(e);
}

static int pair_bind(struct sock *k, const struct sockaddr *a, socklen_t len) {
  (void)k, (void)a, (void)len;
  errno = EINVAL;
  return -1;
}

static int pair_listen(struct sock *k, int backlog) {
  (void)k, (void)backlog;
  errno = EINVAL;
  return -1;
}

static int pair_accept(struct sock *k, struct sock *c, int nonblock) {
  (void)k, (void)c, (void)nonblock;
  errno = EINVAL;
  return -1;
}

static int pair_connect(struct sock *k, const struct sockaddr *a, socklen_t len, int nonblock) {
  (void)k, (void)a, (void)len, (void)nonblock;
  errno = EISCONN;
  return -1;
}

static const struct proto pair_proto = {pair_bind,  pair_listen, pair_accept,   pair_connect, pair_send, pair_recv,
                                        pair_ready, pair_nread,  pair_shutdown, pair_close,   pair_name};

int __mac_pair_new(struct sock *a, struct sock *b) {
  struct pair *p = calloc(1, sizeof *p);
  struct end *ea = malloc(sizeof *ea), *eb = malloc(sizeof *eb);
  if (!p || !ea || !eb) {
    free(p);
    free(ea);
    free(eb);
    errno = ENOBUFS;
    return -1;
  }
  p->open = 2;
  ea->p = eb->p = p;
  ea->me = 0;
  eb->me = 1;
  a->impl = ea;
  b->impl = eb;
  a->proto = b->proto = &pair_proto;
  a->connected = b->connected = 1;
  a->pair = b->pair = 1;
  return 0;
}
