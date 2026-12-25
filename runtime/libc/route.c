/* The POSIX entry points of the Mac layer that call the Toolbox (files,
 * directories, the console, pipes, sockets, the resolver), as an MP task
 * calls them (mp.h): on the main thread each one is the real function; on a
 * task it is a request the main thread runs for it (__mac_blue_call), with
 * the task's errno going in and coming back. On 68k and without MP mode
 * nothing changes but one test of __mac_mp.
 *
 * The real functions are compiled with route.h, which renames them to
 * __mac_blue_NAME. routes.txt lists them, and marks the calls that may wait,
 * which a task's request has made by a proxy thread (mp.c); route.h and route-gen.inc are made
 * from it with the Python commands in the comment at the end of this file.
 * A function that the Mac layer adds and that may call the Toolbox belongs in
 * routes.txt, or a task that calls it does so on the wrong thread.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#if defined(__powerpc__)
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>
#include "macfile.h"
#include "macos.h"
#include "macspawn.h"
#include "mp.h"

#include "route-gen.inc"

int __mac_blue_open(const char *path, int flags, ...);
struct open_x {
  const char *path;
  int flags;
  mode_t mode;
  int r;
};
static void open_t(void *p) {
  struct open_x *x = p;
  x->r = __mac_blue_open(x->path, x->flags, x->mode);
}
/* open may wait (a FIFO's other end, unix.c), so a task's open goes to a
   proxy, unless the task makes its own File Manager calls (fd.c then
   routes the open of a FIFO itself: __mac_route_fifo_open). */
int open(const char *path, int flags, ...) {
  mode_t mode = 0;
  if (flags & O_CREAT) {
    va_list ap;
    va_start(ap, flags);
    mode = (mode_t)va_arg(ap, int);
    va_end(ap);
  }
  if (__mac_mp_on_task() && !__mac_mp_fm) {
    struct open_x x;
    x.path = path;
    x.flags = flags;
    x.mode = mode;
    __mac_blue_call_wait(open_t, &x);
    return x.r;
  }
  return __mac_blue_open(path, flags, mode);
}

/* openat (at.c) as open: the folder descriptor and the File Manager calls
   are the task's own with __mac_mp_fm. */
int __mac_blue_openat(int dirfd, const char *path, int flags, ...);
struct openat_x {
  int dirfd;
  const char *path;
  int flags;
  mode_t mode;
  int r;
};
static void openat_t(void *p) {
  struct openat_x *x = p;
  x->r = __mac_blue_openat(x->dirfd, x->path, x->flags, x->mode);
}
int openat(int dirfd, const char *path, int flags, ...) {
  mode_t mode = 0;
  if (flags & O_CREAT) {
    va_list ap;
    va_start(ap, flags);
    mode = (mode_t)va_arg(ap, int);
    va_end(ap);
  }
  if (__mac_mp_on_task() && !__mac_mp_fm) {
    struct openat_x x;
    x.dirfd = dirfd;
    x.path = path;
    x.flags = flags;
    x.mode = mode;
    __mac_blue_call_wait(openat_t, &x);
    return x.r;
  }
  return __mac_blue_openat(dirfd, path, flags, mode);
}

int __mac_blue_fcntl(int fd, int cmd, ...);
struct fcntl_x {
  int fd, cmd, arg, r;
};
static void fcntl_t(void *p) {
  struct fcntl_x *x = p;
  x->r = __mac_blue_fcntl(x->fd, x->cmd, x->arg);
}
int fcntl(int fd, int cmd, ...) {
  va_list ap;
  int arg;
  va_start(ap, cmd);
  arg = va_arg(ap, int);
  va_end(ap);
  if (__mac_mp_on_task() && !__mac_fd_direct(fd)) {
    struct fcntl_x x;
    x.fd = fd;
    x.cmd = cmd;
    x.arg = arg;
    __mac_blue_call(fcntl_t, &x);
    return x.r;
  }
  return __mac_blue_fcntl(fd, cmd, arg);
}

int __mac_fifo_open(const char *path, int flags);
struct fifo_x {
  const char *path;
  int flags, r;
};
static void fifo_t(void *p) {
  struct fifo_x *x = p;
  x->r = __mac_fifo_open(x->path, x->flags);
}
/* The open of a FIFO that a task found itself (fd.c): the main thread's. */
int __mac_route_fifo_open(const char *path, int flags) {
  struct fifo_x x;
  x.path = path;
  x.flags = flags;
  __mac_blue_call_wait(fifo_t, &x);
  return x.r;
}

/* poll and select: a task's call is its own when every descriptor is one
   it may use itself (files with __mac_mp_fm, AF_INET sockets with
   __mac_mp_net; posix.c's task_poll), and routed otherwise. */
static int all_direct(const int *fd, int n) {
  int i;
  if (n > 64)
    return 0;
  for (i = 0; i < n; i++)
    if (fd[i] >= 0 && !__mac_fd_direct(fd[i]))
      return 0;
  return 1;
}

int __mac_blue_poll(struct pollfd *fds, nfds_t n, int timeout);
struct poll_x {
  struct pollfd *fds;
  nfds_t n;
  int timeout, r;
};
static void poll_t(void *p) {
  struct poll_x *x = p;
  x->r = __mac_blue_poll(x->fds, x->n, x->timeout);
}
int poll(struct pollfd *fds, nfds_t n, int timeout) {
  if (__mac_mp_on_task()) {
    int fd[64], direct = n <= 64;
    nfds_t i;
    for (i = 0; direct && i < n; i++)
      fd[i] = fds[i].fd;
    if (!direct || !all_direct(fd, (int)n)) {
      struct poll_x x;
      x.fds = fds;
      x.n = n;
      x.timeout = timeout;
      __mac_blue_call_wait(poll_t, &x);
      return x.r;
    }
  }
  return __mac_blue_poll(fds, n, timeout);
}

int __mac_blue_select(int n, fd_set *rd, fd_set *wr, fd_set *ex, struct timeval *tv);
struct select_x {
  int n;
  fd_set *rd, *wr, *ex;
  struct timeval *tv;
  int r;
};
static void select_t(void *p) {
  struct select_x *x = p;
  x->r = __mac_blue_select(x->n, x->rd, x->wr, x->ex, x->tv);
}
int select(int n, fd_set *rd, fd_set *wr, fd_set *ex, struct timeval *tv) {
  if (__mac_mp_on_task()) {
    int fd[64], c = 0, i, direct = 1;
    for (i = 0; i < n && direct; i++)
      if ((rd && FD_ISSET(i, rd)) || (wr && FD_ISSET(i, wr)) || (ex && FD_ISSET(i, ex))) {
        if (c == 64)
          direct = 0;
        else
          fd[c++] = i;
      }
    if (!direct || !all_direct(fd, c)) {
      struct select_x x;
      x.n = n;
      x.rd = rd;
      x.wr = wr;
      x.ex = ex;
      x.tv = tv;
      __mac_blue_call_wait(select_t, &x);
      return x.r;
    }
  }
  return __mac_blue_select(n, rd, wr, ex, tv);
}

/* socket: an AF_INET socket is the task's own with __mac_mp_net (but the
   first one opens the .IPP driver on the main thread, socket.c). */
int __mac_blue_socket(int domain, int type, int protocol);
struct socket_x {
  int domain, type, protocol, r;
};
static void socket_t(void *p) {
  struct socket_x *x = p;
  x->r = __mac_blue_socket(x->domain, x->type, x->protocol);
}
int socket(int domain, int type, int protocol) {
  if (__mac_mp_on_task() && !(__mac_mp_net && domain == AF_INET)) {
    struct socket_x x;
    x.domain = domain;
    x.type = type;
    x.protocol = protocol;
    __mac_blue_call_wait(socket_t, &x);
    return x.r;
  }
  return __mac_blue_socket(domain, type, protocol);
}
#endif

/* Regenerating route.h and route-gen.inc from routes.txt: see
   runtime/libc/gen-routes.py. */
