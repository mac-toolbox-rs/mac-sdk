/* socketpair: two connected AF_UNIX sockets of this program. Each
 * direction is a ring of bytes in the program's heap, so no driver is in it
 * (unix.c needs the PPC Toolbox), and an MP task makes the calls itself.
 *
 * When posix_spawn gives an end to a program, the directions that it gives
 * become pipes in the table that programs share (proc.h), with what is in
 * their rings. From then on the readers and writers of a direction are
 * counted there, and shutdown is for this program's own copy of the end.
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
#include "mp.h"
#include "proc.h"

#define RING 8192UL

struct ring {
  unsigned long head, len;
  int ended;                    /* nothing more is written (sh: by this program) */
  int unread;                   /* nobody reads any more (the same) */
  struct sh_pipe *sh;           /* the bytes are there: a program we started has an end */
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

/* Whether r has readers and writers. With sh the caller holds the other side
   of it, so that it is still this pipe. */
static int no_reader(const struct ring *r) { return r->sh ? r->sh->readers == 0 : r->unread; }
static int no_writer(const struct ring *r) { return r->sh ? r->sh->writers == 0 : r->ended; }

/* This program reads (or writes) r no more. */
static void leave(struct ring *r, int writer) {
  struct sh_pipe *s = r->sh;
  int *left = writer ? &r->ended : &r->unread;
  if (*left)
    return;
  *left = 1;
  if (!writer)
    r->len = 0;
  if (!s)
    return;
  __mac_sh_unheld(s, writer ? SH_PIPE_W : SH_PIPE_R);
  __mac_sh_enter();
  __mac_ll_lock(&s->lk);
  if (writer)
    s->writers--;
  else
    s->readers--;
  if (s->readers == 0 && s->writers == 0)
    s->used = 0;
  __mac_ll_unlock(&s->lk);
  __mac_sh_leave();
}

/* Copies up to n bytes of a shared pipe, which stay in it. */
static size_t peek_at(struct sh_pipe *s, char *buf, size_t n) {
  size_t i;
  __mac_sh_enter();
  __mac_ll_lock(&s->lk);
  if (n > s->len)
    n = s->len;
  for (i = 0; i < n; i++)
    buf[i] = s->buf[(s->head + i) % s->size];
  __mac_ll_unlock(&s->lk);
  __mac_sh_leave();
  return n;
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
    struct sh_pipe *s;
    int gone;
    LOCK(p);
    s = r->sh;
    gone = r->ended || no_reader(r);
    while (!gone && !s && put < n && r->len < RING) {
      size_t at = (r->head + r->len) % RING;
      size_t part = at >= r->head ? RING - at : r->head - at;
      if (part > n - put)
        part = n - put;
      memcpy(r->buf + at, (const char *)buf + put, part);
      r->len += part;
      put += part;
    }
    UNLOCK(p);
    if (!gone && s)
      put += (size_t)__mac_ring_write(s, (const char *)buf + put, n - put);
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
    struct sh_pipe *s;
    int last;
    LOCK(p);
    s = r->unread ? NULL : r->sh;
    last = r->unread || no_writer(r);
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
    if (s)
      got = peek ? peek_at(s, buf, n) : (size_t)__mac_ring_read(s, buf, n);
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
  if (in->unread || no_writer(in) || (in->sh ? in->sh->len : in->len))
    ev |= POLLIN;
  if (out->ended || no_reader(out) || (out->sh ? out->sh->len < out->sh->size : out->len < RING))
    ev |= POLLOUT;              /* a write comes back at once */
  if ((in->unread || no_writer(in)) && (out->ended || no_reader(out)))
    ev |= POLLHUP;
  UNLOCK(p);
  return ev;
}

static long pair_nread(struct sock *k) {
  struct ring *r = mine(k);
  return r->unread ? 0 : (long)(r->sh ? r->sh->len : r->len);
}

static int pair_shutdown(struct sock *k, int how) {
  struct pair *p = ((struct end *)k->impl)->p;
  LOCK(p);
  if (how != SHUT_WR) {
    k->rdshut = 1;
    leave(mine(k), 0);
  }
  if (how != SHUT_RD) {
    k->wrshut = 1;
    leave(other(k), 1);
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
  leave(mine(k), 0);
  leave(other(k), 1);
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

/* Moves r to the table that programs share. */
static int share(struct ring *r) {
  struct sh_pipe *s;
  size_t part;
  if (r->sh)
    return 0;
  if (!(s = __mac_sh_new_pipe()))
    return ENOMEM;
  if (s->size < r->len) {
    s->used = 0;
    return ENOMEM;
  }
  s->readers = !r->unread;
  s->writers = !r->ended;
  part = RING - r->head < r->len ? RING - r->head : r->len;
  memcpy(s->buf, r->buf + r->head, part);
  memcpy(s->buf + part, r->buf, r->len - part);
  s->len = r->len;
  r->len = 0;
  r->sh = s;
  return 0;
}

/* __mac_pair_export: one more reader of what the end reads, one more writer
   of what it writes. */
static int pair_export(void *obj, struct sh_obj *in, struct sh_obj *out) {
  struct sock *k = obj;
  struct ring *r, *w;
  int e = 0;
  if (!k->pair)
    return ENOTSUP;
  r = mine(k);
  w = other(k);
  LOCK(((struct end *)k->impl)->p);
  if ((in && r->unread) || (out && w->ended))
    e = ENOTSUP;                /* it was shut down */
  if (!e && in)
    e = share(r);
  if (!e && out)
    e = share(w);
  if (!e && in) {
    __mac_ll_lock(&r->sh->lk);
    r->sh->readers++;
    __mac_ll_unlock(&r->sh->lk);
    in->kind = SH_PIPE_R;
    in->p = r->sh;
  }
  if (!e && out) {
    __mac_ll_lock(&w->sh->lk);
    w->sh->writers++;
    __mac_ll_unlock(&w->sh->lk);
    out->kind = SH_PIPE_W;
    out->p = w->sh;
  }
  UNLOCK(((struct end *)k->impl)->p);
  return e;
}

/* __mac_pair_exit. Without the pair's lock, which a task may have held when it
   was stopped. */
static void pair_exit(void *obj) {
  struct sock *k = obj;
  if (!k->pair)
    return;
  if (mine(k)->sh)
    leave(mine(k), 0);
  if (other(k)->sh)
    leave(other(k), 1);
}

int __mac_pair_join(struct sock *k, struct sh_pipe *in, struct sh_pipe *out) {
  struct pair *p = calloc(1, sizeof *p);
  struct end *e = malloc(sizeof *e);
  if (!p || !e) {
    free(p);
    free(e);
    return -1;
  }
  p->open = 1;
  p->to[0].sh = in;
  p->to[1].sh = out;
  e->p = p;
  e->me = 0;
  k->impl = e;
  k->proto = &pair_proto;
  k->connected = k->pair = 1;
  __mac_pair_export = pair_export;
  __mac_pair_exit = pair_exit;
  return 0;
}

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
  __mac_pair_export = pair_export;
  __mac_pair_exit = pair_exit;
  return 0;
}
