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
#include <stdarg.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>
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
   proxy. */
int open(const char *path, int flags, ...) {
  mode_t mode = 0;
  if (flags & O_CREAT) {
    va_list ap;
    va_start(ap, flags);
    mode = (mode_t)va_arg(ap, int);
    va_end(ap);
  }
  if (__mac_mp_on_task()) {
    struct open_x x;
    x.path = path;
    x.flags = flags;
    x.mode = mode;
    __mac_blue_call_wait(open_t, &x);
    return x.r;
  }
  return __mac_blue_open(path, flags, mode);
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
  if (__mac_mp_on_task()) {
    struct fcntl_x x;
    x.fd = fd;
    x.cmd = cmd;
    x.arg = arg;
    __mac_blue_call(fcntl_t, &x);
    return x.r;
  }
  return __mac_blue_fcntl(fd, cmd, arg);
}
#endif

/* Regenerating route.h and route-gen.inc from routes.txt: see
   runtime/libc/gen-routes.py. */
