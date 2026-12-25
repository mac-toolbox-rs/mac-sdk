/* Pipes: pipe and pipe2. A read waits for data and a write waits for
 * space; meanwhile the other threads run (see __mac_wait).
 *
 * On PowerPC a pipe is a ring of bytes in the system heap, in the table that
 * programs share (proc.h), so a program that posix_spawn starts can have
 * either end. Its calls may be made by an MP task itself: the two ends of a
 * pipe run at the same time. Without that table, or when it is full, and on
 * 68k always, a pipe is in this program's heap and stays in this program.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "macos.h"
#if defined(__powerpc__)
#include <Events.h>
#include <MacMemory.h>
#include "mp.h"
#include "proc.h"
#endif

#if defined(__powerpc__)

#define SHARED_SIZE 65536UL
#define LOCAL_SIZE 4096UL

/* One end of a pipe: the object of its own descriptors. */
struct end {
  struct sh_pipe *p;
  int writer, local;
};

/* A ring is only touched between __mac_sh_enter and __mac_sh_leave
   (proc.c), so that a program does not end while it holds the lock. */
long __mac_ring_read(struct sh_pipe *p, void *buf, size_t n) {
  size_t got = 0;
  __mac_sh_enter();
  __mac_ll_lock(&p->lk);
  while (got < n && p->len) {
    size_t part = p->size - p->head;
    if (part > p->len)
      part = p->len;
    if (part > n - got)
      part = n - got;
    memcpy((char *)buf + got, p->buf + p->head, part);
    p->head = (p->head + part) % p->size;
    p->len -= part;
    got += part;
  }
  __mac_ll_unlock(&p->lk);
  __mac_sh_leave();
  if (got)
    __mac_changed();
  return (long)got;
}

long __mac_ring_write(struct sh_pipe *p, const void *buf, size_t n) {
  size_t put = 0;
  __mac_sh_enter();
  __mac_ll_lock(&p->lk);
  while (put < n && p->len < p->size) {
    size_t at = (p->head + p->len) % p->size;
    size_t part = at >= p->head ? p->size - at : p->head - at;
    if (part > n - put)
      part = n - put;
    memcpy(p->buf + at, (const char *)buf + put, part);
    p->len += part;
    put += part;
  }
  __mac_ll_unlock(&p->lk);
  __mac_sh_leave();
  if (put)
    __mac_changed();
  return (long)put;
}

/* One turn of a wait for a ring. A task sleeps, so that its waiting takes no
   processor time from the task at the other end; the main thread lets
   everything else run. *turns counts the turns since something moved. */
void __mac_ring_pause(int *turns) {
  int t = (*turns)++;
  if (__mac_mp_on_task()) {
    if (t < 8)
      MPYield();
    else
      __mac_mp_nap(t < 40 ? 1 : t < 200 ? 4 : 12);
  } else if (t >= 4 && (__mac_me || __mac_children) && __mac_on_main()) {
    __mac_idle();
  } else {
    __mac_wait_woken();
  }
}

static int is_reader(void *obj, void *p) {
  return ((struct end *)obj)->p == p && !((struct end *)obj)->writer;
}

static int is_writer(void *obj, void *p) {
  return ((struct end *)obj)->p == p && ((struct end *)obj)->writer;
}

/* In a child of fork the parent stands still (fork.c): a pipe that only this
   program has at the other end would never move. */
static int dead(struct sh_pipe *p, int reading) {
  if (!__mac_fork_pid || (reading ? p->writers > __mac_fd_count(&__mac_pipe_ops, is_writer, p)
                                  : p->readers > __mac_fd_count(&__mac_pipe_ops, is_reader, p)))
    return 0;
  errno = EDEADLK;
  return 1;
}

static long pipe_read(void *obj, void *buf, size_t n, int nonblock) {
  struct sh_pipe *p = ((struct end *)obj)->p;
  int turns = 0;
  if (n == 0)
    return 0;
  for (;;) {
    int last = p->writers == 0; /* before the look at the data */
    long got = __mac_ring_read(p, buf, n);
    if (got || last)
      return got;
    if (nonblock) {
      errno = EAGAIN;
      return -1;
    }
    if (dead(p, 1))
      return -1;
    __mac_ring_pause(&turns);
    if (__mac_canceled() || __mac_thread_signal())
      return -1;
  }
}

/* A write to a pipe with no reader raises SIGPIPE and fails with EPIPE. */
static long pipe_write(void *obj, const void *buf, size_t n, int nonblock) {
  struct sh_pipe *p = ((struct end *)obj)->p;
  size_t put = 0;
  int turns = 0;
  while (put < n) {
    long k;
    if (p->readers == 0) {
      if (put)
        break;
      __mac_sigpipe();
      errno = EPIPE;
      return -1;
    }
    k = __mac_ring_write(p, (const char *)buf + put, n - put);
    put += (size_t)k;
    if (put == n)
      break;
    if (nonblock) {
      if (put)
        break;
      errno = EAGAIN;
      return -1;
    }
    if (dead(p, 0))
      return put ? (long)put : -1;
    if (k)
      turns = 0;
    __mac_ring_pause(&turns);
    if (__mac_canceled() || __mac_thread_signal())
      return put ? (long)put : -1;
  }
  return (long)put;
}

/* The poll events of one end. */
static short pipe_ready(void *obj) {
  struct end *e = obj;
  struct sh_pipe *p = e->p;
  if (e->writer)
    return p->readers == 0 ? POLLERR : p->len < p->size ? POLLOUT : 0;
  return (p->len ? POLLIN : 0) | (p->writers == 0 ? POLLHUP : 0);
}

/* Closes one end; the pipe goes when nobody has an end any more. */
static int pipe_close(void *obj) {
  struct end *e = obj;
  struct sh_pipe *p = e->p;
  int none;
  if (!e->local)
    __mac_sh_unheld(p, e->writer ? SH_PIPE_W : SH_PIPE_R);
  __mac_sh_enter();
  __mac_ll_lock(&p->lk);
  if (e->writer)
    p->writers--;
  else
    p->readers--;
  none = p->readers == 0 && p->writers == 0;
  if (none && !e->local)
    p->used = 0;                /* the ring's memory stays for the next pipe */
  __mac_ll_unlock(&p->lk);
  __mac_sh_leave();
  __mac_changed();
  if (none && e->local)
    free(p);
  free(e);
  return 0;
}

/* The bytes a read gives now. */
static long pipe_nread(void *obj) {
  struct end *e = obj;
  return e->writer ? 0 : (long)e->p->len;
}

static int pipe_direct(void *obj) {
  (void)obj;
  return 1;
}

const struct __mac_fd_ops __mac_pipe_ops = {pipe_read, pipe_write,  pipe_ready, pipe_close, pipe_nread,
                                            S_IFIFO,   pipe_direct, NULL,       NULL,       NULL};
#define pipe_ops __mac_pipe_ops

/* A ring of the shared table with no ends yet, or NULL (main thread). */
struct sh_pipe *__mac_sh_new_pipe(void) {
  struct sh_table *t = __mac_sh_table(1);
  int i;
  for (i = 0; t && i < SH_PIPES; i++) {
    struct sh_pipe *p = &t->pipes[i];
    if (__atomic_exchange_n(&p->used, 1, __ATOMIC_ACQ_REL))
      continue;
    /* a program with an earlier library made them smaller */
    if (p->buf && (unsigned long)GetPtrSize((Ptr)p->buf) < SHARED_SIZE) {
      DisposePtr((Ptr)p->buf);
      p->buf = NULL;
    }
    if (!p->buf && !(p->buf = NewPtrSys(SHARED_SIZE))) {
      p->used = 0;
      return NULL;
    }
    p->size = SHARED_SIZE;
    p->head = p->len = 0;
    p->readers = p->writers = 0;
    p->lk = 0;
    return p;
  }
  return NULL;
}

int __mac_pipe_export(void *obj, struct sh_obj *out) {
  struct end *e = obj;
  if (e->local)
    return ENOTSUP;
  __mac_ll_lock(&e->p->lk);
  if (e->writer)
    e->p->writers++;
  else
    e->p->readers++;
  __mac_ll_unlock(&e->p->lk);
  out->kind = e->writer ? SH_PIPE_W : SH_PIPE_R;
  out->p = e->p;
  return 0;
}

void *__mac_pipe_import(const struct sh_obj *obj) {
  struct end *e = malloc(sizeof *e);
  if (e) {
    e->p = obj->p;
    e->writer = obj->kind == SH_PIPE_W;
    e->local = 0;
  }
  return e;
}

/* Makes a pipe: fds[0] reads what fds[1] writes. flags may have O_NONBLOCK
   and O_CLOEXEC. */
int pipe2(int fds[2], int flags) {
  struct end *r = malloc(sizeof *r), *w = malloc(sizeof *w);
  struct sh_pipe *p = __mac_sh_new_pipe();
  int local = !p, fl = flags & (O_NONBLOCK | O_CLOEXEC);
  if (!p && (p = calloc(1, sizeof *p + LOCAL_SIZE)) != NULL) {
    p->buf = (char *)(p + 1);
    p->size = LOCAL_SIZE;
  }
  if (!p || !r || !w) {
    free(r);
    free(w);
    if (p && local)
      free(p);
    else if (p)
      p->used = 0;
    errno = ENOMEM;
    return -1;
  }
  r->p = w->p = p;
  r->local = w->local = local;
  r->writer = 0;
  w->writer = 1;
  p->readers = p->writers = 1;
  fds[0] = __mac_fd_new(&pipe_ops, r, O_RDONLY | fl);
  if (fds[0] < 0) {
    int e = errno;
    p->writers = 0;
    pipe_close(r);
    free(w);
    errno = e;
    return -1;
  }
  fds[1] = __mac_fd_new(&pipe_ops, w, O_WRONLY | fl);
  if (fds[1] < 0) {
    int e = errno;
    p->writers = 0;
    close(fds[0]);
    free(w);
    errno = e;
    return -1;
  }
  return 0;
}

#else /* 68k */

#define PIPE_SIZE 4096

struct pipe {
  char buf[PIPE_SIZE];
  size_t head, len;     /* the first byte to read, and how many there are */
  int readers, writers; /* the ends that are open */
};

/* One end of a pipe: each end is the object of its own descriptors. */
struct end {
  struct pipe *p;
  int writer;
};

/* Reads up to n bytes; waits while the pipe is empty and a writer is
   open. Gives 0 at the end (no writer and no data). */
static long pipe_read(void *obj, void *buf, size_t n, int nonblock) {
  struct pipe *p = ((struct end *)obj)->p;
  size_t got = 0;
  while (p->len == 0) {
    if (p->writers == 0 || n == 0)
      return 0;
    if (nonblock) {
      errno = EAGAIN;
      return -1;
    }
    __mac_wait();
  }
  while (got < n && p->len) {
    size_t part = PIPE_SIZE - p->head;
    if (part > p->len)
      part = p->len;
    if (part > n - got)
      part = n - got;
    memcpy((char *)buf + got, p->buf + p->head, part);
    p->head = (p->head + part) % PIPE_SIZE;
    p->len -= part;
    got += part;
  }
  return (long)got;
}

/* Writes n bytes; waits for space while a reader is open. A write to a
   pipe with no reader raises SIGPIPE and fails with EPIPE. */
static long pipe_write(void *obj, const void *buf, size_t n, int nonblock) {
  struct pipe *p = ((struct end *)obj)->p;
  size_t put = 0;
  while (put < n) {
    size_t at, part;
    if (p->readers == 0) {
      if (put)
        return (long)put;
      raise(SIGPIPE);
      errno = EPIPE;
      return -1;
    }
    if (p->len == PIPE_SIZE) {
      if (nonblock) {
        if (put)
          return (long)put;
        errno = EAGAIN;
        return -1;
      }
      __mac_wait();
      continue;
    }
    at = (p->head + p->len) % PIPE_SIZE;
    /* The free bytes from at to the end of the buffer or to head. */
    part = at >= p->head ? PIPE_SIZE - at : p->head - at;
    if (part > n - put)
      part = n - put;
    memcpy(p->buf + at, (const char *)buf + put, part);
    p->len += part;
    put += part;
  }
  return (long)put;
}

/* The poll events of one end. */
static short pipe_ready(void *obj) {
  struct end *e = obj;
  struct pipe *p = e->p;
  if (e->writer)
    return p->readers == 0 ? POLLERR : p->len < PIPE_SIZE ? POLLOUT : 0;
  return (p->len ? POLLIN : 0) | (p->writers == 0 ? POLLHUP : 0);
}

/* Closes one end; the pipe goes when both ends are closed. */
static int pipe_close(void *obj) {
  struct end *e = obj;
  struct pipe *p = e->p;
  if (e->writer)
    p->writers--;
  else
    p->readers--;
  free(e);
  if (p->readers == 0 && p->writers == 0)
    free(p);
  return 0;
}

/* The bytes a read gives now. */
static long pipe_nread(void *obj) {
  struct end *e = obj;
  return e->writer ? 0 : (long)e->p->len;
}

static const struct __mac_fd_ops pipe_ops = {
    pipe_read, pipe_write, pipe_ready, pipe_close, pipe_nread, S_IFIFO, NULL, NULL, NULL, NULL};

/* Makes a pipe: fds[0] reads what fds[1] writes. flags may have
   O_NONBLOCK and O_CLOEXEC (which changes nothing). */
int pipe2(int fds[2], int flags) {
  struct pipe *p = calloc(1, sizeof *p);
  struct end *r = malloc(sizeof *r), *w = malloc(sizeof *w);
  int nb = flags & O_NONBLOCK;
  if (!p || !r || !w) {
    free(p);
    free(r);
    free(w);
    errno = ENOMEM;
    return -1;
  }
  r->p = w->p = p;
  r->writer = 0;
  w->writer = 1;
  p->readers = p->writers = 1;
  fds[0] = __mac_fd_new(&pipe_ops, r, O_RDONLY | nb);
  if (fds[0] < 0) {
    free(p);
    free(r);
    free(w);
    return -1;
  }
  fds[1] = __mac_fd_new(&pipe_ops, w, O_WRONLY | nb);
  if (fds[1] < 0) {
    close(fds[0]);
    p->writers = 0;
    free(w);
    return -1;
  }
  return 0;
}

#endif

/* Makes a pipe: fds[0] reads what fds[1] writes. */
int pipe(int fds[2]) { return pipe2(fds, 0); }
