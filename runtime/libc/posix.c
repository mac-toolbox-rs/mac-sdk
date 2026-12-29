/* POSIX functions that a program ported from Unix calls, for the classic
 * Mac OS: chdir, realpath, readlink, uname, gethostname, the user IDs,
 * sysconf, chown, fchown, fchmod, getgroups, flock, poll, ioctl,
 * sigaction, the terminal functions, the process functions (fork,
 * waitpid, posix_spawn, pause). The dynamic loader functions are in dlfcn.c.
 *
 * The Mac has one user and no terminals, and only PowerPC programs start
 * others (spawn.c). The
 * functions for these things fail with the usual error, so that a
 * program can find out and continue (docs/posix.md).
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <Events.h>
#include <Gestalt.h>
#include "macos.h"
#include "mp.h"
#include "proc.h"

/* The ioctl request for the number of bytes that a read can get, as on
   Linux. */
#ifndef FIONBIO
#define FIONBIO 0x5421
#endif
#ifndef SIOCATMARK
#define SIOCATMARK 0x8905
#endif
#ifndef FIONREAD
#define FIONREAD 0x541B
#endif

/* The sysconf names for the processor count, with Linux's numbers:
   picolibc does not have them. */
#ifndef _SC_NPROCESSORS_ONLN
#define _SC_NPROCESSORS_CONF 83
#define _SC_NPROCESSORS_ONLN 84
#endif

#ifndef PATH_MAX
#define PATH_MAX 1024
#endif

/* Sets errno for a File Manager error and gives -1. */
static int fail(OSErr err) {
  errno = __mac_errno(err);
  return -1;
}

/* Makes the folder at path the current folder. */
int chdir(const char *path) {
  CInfoPBRec pb;
  WDPBRec wd;
  Str255 name;
  OSErr err;
  int is = __mac_is_root(path);
  if (is) {
    /* First what the program itself did to the default folder: found later,
       it would count as a change after this one. */
    __mac_cwd(&wd.ioVRefNum, &wd.ioWDDirID);
    __mac_at_root = is;
    return 0;
  }
  err = __mac_cat_info(path, &pb, name);
  if (err != noErr)
    return fail(err);
  if (!(pb.hFileInfo.ioFlAttrib & 0x10)) {
    errno = ENOTDIR;
    return -1;
  }
  if (__mac_user_folder(pb.dirInfo.ioVRefNum, pb.dirInfo.ioDrDirID) < 0)
    return -1;
  memset(&wd, 0, sizeof wd);
  wd.ioVRefNum = pb.dirInfo.ioVRefNum;
  wd.ioWDDirID = pb.dirInfo.ioDrDirID;
  err = PBHSetVolSync(&wd);
  if (err != noErr)
    return fail(err);
  __mac_cwd_set(wd.ioVRefNum, wd.ioWDDirID);
  __mac_at_root = 0;
  return 0;
}

/* Puts the absolute POSIX path of an item that exists in resolved (of
   PATH_MAX bytes), or in a new block from malloc when resolved is NULL.
   The path has no "." or ".." parts, and is in UTF-8, whatever path has. The Mac has no symbolic links, so
   nothing else changes, but with a Unix root (root.c) an item has one path:
   "/usr/bin/ls" for "/bin/ls". */
char *realpath(const char *restrict path, char *restrict resolved) {
  char *out = resolved;
  size_t n = 0;
  const char *p = path;
  struct stat st;
  if (!path) {
    errno = EINVAL;
    return NULL;
  }
  if (!*path) {
    errno = ENOENT;
    return NULL;
  }
  if (stat(path, &st) != 0)
    return NULL;
  if (__mac_root()) {
    CInfoPBRec pb;
    Str255 name;
    const char *last;
    size_t len = strlen(path);
    OSErr err;
    if (!S_ISDIR(st.st_mode)) { /* a file: its folder's path and its name */
      last = strrchr(path, '/');
      last = last ? last + 1 : strchr(path, ':') ? NULL : path;
    } else {
      last = "";
    }
    err = last ? __mac_cat_info(path, &pb, name) : fnfErr;
    if (err == noErr && !out && !(out = malloc(PATH_MAX))) {
      errno = ENOMEM;
      return NULL;
    }
    if (err == noErr && __mac_folder_path(pb.hFileInfo.ioVRefNum,
                                          *last ? pb.hFileInfo.ioFlParID : pb.dirInfo.ioDrDirID, out, PATH_MAX)) {
      len = strlen(out);
      if (*last) {
        if (len > 1 && len < PATH_MAX - 1)
          out[len++] = '/';
        if (__mac_utf8_name(last, strlen(last), out + len, PATH_MAX - len) >= PATH_MAX - len) {
          errno = ENAMETOOLONG;
          goto failed;
        }
      }
      return out;
    }
  }
  if (!out && !(out = malloc(PATH_MAX))) {
    errno = ENOMEM;
    return NULL;
  }
  if (*p != '/') {
    if (!getcwd(out, PATH_MAX))
      goto failed;
    n = strlen(out);
    if (n == 1)
      n = 0;                    /* "/" */
  }
  while (*p) {
    size_t len = 0;
    while (*p == '/')
      p++;
    while (p[len] && p[len] != '/')
      len++;
    if (len == 0 || (len == 1 && p[0] == '.')) {
      /* nothing */
    } else if (len == 2 && p[0] == '.' && p[1] == '.') {
      /* Up one level; "/" is its own parent. */
      while (n > 0 && out[--n] != '/')
        ;
    } else {
      size_t k = n + 1 < PATH_MAX ? __mac_utf8_name(p, len, out + n + 1, PATH_MAX - n - 1) : 0;
      if (n + 1 + k + 1 > PATH_MAX) {
        errno = ENAMETOOLONG;
        goto failed;
      }
      out[n] = '/';
      n += 1 + k;
    }
    p += len;
  }
  if (n == 0)
    out[n++] = '/';
  out[n] = 0;
  return out;
failed:
  if (!resolved)
    free(out);
  return NULL;
}

/* The Mac has no symbolic links: an alias file is a file. Thus no path
   is a link. */
ssize_t readlink(const char *restrict path, char *restrict buf, size_t size) {
  struct stat st;
  (void)buf;
  (void)size;
  if (stat(path, &st) == 0)
    errno = EINVAL;
  return -1;
}

/* The one user of the Mac is user 0. */
uid_t getuid(void) { return 0; }

/* The program that started this one with posix_spawn, or else 1. */
pid_t getppid(void) {
#if defined(__powerpc__)
  struct sh_proc *me = __mac_me;
  if (me)
    return (pid_t)me->parent;
#endif
  return 1;
}

/* Each program is the only one of its process group. */
pid_t getpgrp(void) { return getpid(); }
pid_t getpgid(pid_t pid) {
  if (pid == 0 || pid == getpid())
    return getpid();
  return kill(pid, 0) == 0 ? pid : -1;
}

/* The one user of the Mac is user 0. */
uid_t geteuid(void) { return 0; }

/* The one user of the Mac is in group 0. */
gid_t getgid(void) { return 0; }

/* The one user of the Mac is in group 0. */
gid_t getegid(void) { return 0; }

/* Gives the name of the computer: "Macintosh". */
int gethostname(char *name, size_t len) {
  static const char host[] = "Macintosh";
  if (len < sizeof host) {
    errno = ENAMETOOLONG;
    return -1;
  }
  memcpy(name, host, sizeof host);
  return 0;
}

/* Fills in the system names: "MacOS", the host name, the System's
   version from Gestalt ("7.5.3"), and the CPU ("m68k" or "powerpc"). */
int uname(struct utsname *u) {
  long v = 0;
  if (__mac_gestalt(gestaltSystemVersion, &v) != noErr)
    v = 0;                      /* no Gestalt before System 6.0.4: "0.0.0" */
  memset(u, 0, sizeof *u);
  strcpy(u->sysname, "MacOS");
  gethostname(u->nodename, sizeof u->nodename);
  snprintf(u->release, sizeof u->release, "%lx.%lx.%lx", (v >> 8) & 0xFF,
           (v >> 4) & 0xF, v & 0xF);
  strcpy(u->version, u->release);
#ifdef __m68k__
  strcpy(u->machine, "m68k");
#else
  strcpy(u->machine, "powerpc");
#endif
  return 0;
}

/* The values of the system: one processor, and the C library's values
   for the rest. */
long sysconf(int name) {
  switch (name) {
  case _SC_NPROCESSORS_ONLN:
  case _SC_NPROCESSORS_CONF:
#if defined(__powerpc__)
    if (__mac_mp) {
      extern long __mac_mp_processors(void);
      return __mac_mp_processors();  /* MPProcessorsScheduled */
    }
#endif
    return 1;
  default:
    return __fallback_sysconf(name);
  }
}

/* Gives the poll events of one descriptor that are true now. Files and
   the console are always ready: a read of the console waits for a
   line. Pipes and sockets tell for themselves. */
#if defined(__powerpc__)
/* The terminal (openpty) that a descriptor of either side names, or NULL:
   the console of a program that the Finder started, and that program's
   children, is not one. */
static struct sh_pty *terminal(int fd) {
  const struct __mac_fd_ops *ops;
  void *obj, *h;
  struct sh_pty *p = NULL;
  if (fd < 0 || !(h = __mac_fd_hold(fd, &ops, &obj)))
    return NULL;
  if (ops == &__mac_rcon_ops)
    p = __mac_pty_of(obj);
  else if (ops && ops == __mac_pty_ops)
    p = *(struct sh_pty **)obj;
  __mac_fd_put(h);
  return p;
}
#else
struct sh_pty;
#define terminal(fd) ((struct sh_pty *)NULL)
#endif

static short ready_events(int fd, short events) {
  const struct __mac_fd_ops *ops;
  void *obj, *h;
  short r;
  if (__mac_fd_console(fd) && !terminal(fd))
    return events & (POLLIN | POLLOUT);
  if (!(h = __mac_fd_hold(fd, &ops, &obj)))
    return POLLNVAL;
  r = ops ? ops->ready(obj) & (events | POLLHUP | POLLERR | POLLNVAL) : events & (POLLIN | POLLOUT);
  __mac_fd_put(h);
  return r;
}

#if defined(__powerpc__)
static volatile unsigned long poll_moved; /* when a task's poll last found something (microseconds) */

/* poll on an MP task (route.c sends it here only when every descriptor is
   one the task may use itself: files and AF_INET sockets in MP mode with
   __mac_mp_net). The task puts its semaphore among each socket's waiters
   and sleeps on it, until a socket's state changes or the time is up: the
   wait needs nothing from the main thread (it may be slow while the main
   thread computes: socket.c, "Stalls"). */
#define TASK_POLL_MAX MAC_NFD
static int task_poll(struct pollfd *fds, nfds_t n, int timeout) {
  void *h[TASK_POLL_MAX], *obj[TASK_POLL_MAX];
  const struct __mac_fd_ops *ops[TASK_POLL_MAX];
  char listed[TASK_POLL_MAX];
  unsigned long sem = __mac_mp_self_sem();
  unsigned long long deadline = timeout > 0 ? __mac_microseconds() + (unsigned long long)timeout * 1000 : 0;
  int ready = 0, all_listed = 1;
  nfds_t i;
  if (n > TASK_POLL_MAX) {
    errno = EINVAL;
    return -1;
  }
  for (i = 0; i < n; i++) {
    h[i] = NULL;
    listed[i] = 0;
    if (fds[i].fd < 0)
      continue;
    h[i] = __mac_fd_hold(fds[i].fd, &ops[i], &obj[i]);
    if (h[i] && ops[i]) {
      listed[i] = ops[i]->watch && ops[i]->watch(obj[i], sem, 1);
      if (!listed[i])
        all_listed = 0;
    }
  }
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  for (;;) {
    ready = 0;
    for (i = 0; i < n; i++) {
      short ev = fds[i].events;
      if (fds[i].fd < 0)
        fds[i].revents = 0;
      else if (!h[i])
        fds[i].revents = POLLNVAL;
      else if (!ops[i])
        fds[i].revents = ev & (POLLIN | POLLOUT);
      else
        fds[i].revents = ops[i]->ready(obj[i]) & (ev | POLLHUP | POLLERR | POLLNVAL);
      if (fds[i].revents)
        ready++;
    }
    if (ready)
      poll_moved = (unsigned long)__mac_microseconds();
    if (ready || timeout == 0 || (deadline && __mac_microseconds() >= deadline))
      break;
    if (__mac_thread_signal() || __mac_winched()) {
      ready = -1;
      break;
    }
    {
      unsigned long long d = __mac_microseconds() + 100000; /* nothing wakes the task for a signal */
      if (deadline && deadline < d)
        d = deadline;
      if (!all_listed) {
        /* A pipe or a terminal cannot wake a task, so it looks: often soon
           after something was ready, because in a copy one end waits for the
           other all the time. */
        unsigned long long p = __mac_microseconds();
        unsigned long quiet = (unsigned long)p - poll_moved;
        p += quiet < 20000 ? 500 : quiet < 200000 ? 4000 : 10000;
        if (!d || p < d)
          d = p;
      }
      for (i = 0; i < n; i++) {
        unsigned long long p = listed[i] && ops[i]->again ? ops[i]->again(obj[i]) : 0;
        if (p && (!d || p < d))
          d = p;
      }
      __mac_mp_block(d);
    }
  }
  for (i = 0; i < n; i++) {
    if (listed[i])
      ops[i]->watch(obj[i], sem, 0);
    if (h[i])
      __mac_fd_put(h[i]);
  }
  return ready;
}
#endif

/* Tells which descriptors are ready. It waits up to timeout
   milliseconds (for ever when it is negative) for one to become ready,
   and lets the other threads and programs run meanwhile. */
int poll(struct pollfd *fds, nfds_t n, int timeout) {
  unsigned long end;
#if defined(__powerpc__)
  if (__mac_mp_on_task())
    return task_poll(fds, n, timeout);
#endif
  end = TickCount() + (timeout > 0 ? ((unsigned long)timeout * 60 + 999) / 1000 : 0);
#if defined(__powerpc__)
  __mac_wait_till(timeout > 0 ? end | !end : 0);
#endif
  for (;;) {
    nfds_t i;
    int ready = 0;
    for (i = 0; i < n; i++) {
      fds[i].revents = fds[i].fd < 0 ? 0 : ready_events(fds[i].fd, fds[i].events);
      if (fds[i].revents)
        ready++;
    }
#if defined(__powerpc__)
    if (!ready && timeout && __mac_winched()) {
      __mac_wait_till(0);
      return -1;
    }
#endif
    if (ready || timeout == 0 || (timeout > 0 && (long)(end - TickCount()) <= 0)) {
#if defined(__powerpc__)
      __mac_wait_till(0);
      if (ready)                /* polls that find nothing are one wait */
        __mac_wait_over();
#endif
      return ready;
    }
    if (__mac_thread_signal()) {
#if defined(__powerpc__)
      __mac_wait_till(0);
#endif
      return -1;
    }
    __mac_wait();
  }
}

/* Tells which descriptors are ready to read, ready to write or have an
   error, over poll. */
int select(int n, fd_set *rd, fd_set *wr, fd_set *ex, struct timeval *tv) {
  struct pollfd p[FD_SETSIZE];
  int count = 0, i, got, timeout;
  size_t bytes;
  if (n < 0 || n > FD_SETSIZE) {
    errno = EINVAL;
    return -1;
  }
  for (i = 0; i < n; i++) {
    short ev = 0;
    if (rd && FD_ISSET(i, rd))
      ev |= POLLIN;
    if (wr && FD_ISSET(i, wr))
      ev |= POLLOUT;
    if (ex && FD_ISSET(i, ex))
      ev |= POLLPRI;
    if (ev) {
      p[count].fd = i;
      p[count].events = ev;
      count++;
    }
  }
  timeout = tv ? (int)(tv->tv_sec * 1000 + tv->tv_usec / 1000) : -1;
  got = poll(p, (nfds_t)count, timeout);
  if (got < 0)
    return -1;
  /* Only the words that n names: a program or a library built with another
     FD_SETSIZE has smaller sets. */
  bytes = (size_t)(n + (int)sizeof(fd_mask) * 8 - 1) / (sizeof(fd_mask) * 8) * sizeof(fd_mask);
  if (rd)
    memset(rd, 0, bytes);
  if (wr)
    memset(wr, 0, bytes);
  if (ex)
    memset(ex, 0, bytes);
  got = 0;
  for (i = 0; i < count; i++) {
    if (p[i].revents & POLLNVAL) {
      errno = EBADF;
      return -1;
    }
    if (rd && (p[i].revents & (POLLIN | POLLHUP | POLLERR)) && (p[i].events & POLLIN)) {
      FD_SET(p[i].fd, rd);
      got++;
    }
    if (wr && (p[i].revents & (POLLOUT | POLLERR)) && (p[i].events & POLLOUT)) {
      FD_SET(p[i].fd, wr);
      got++;
    }
    if (ex && (p[i].revents & POLLPRI)) {
      FD_SET(p[i].fd, ex);
      got++;
    }
  }
  return got;
}

/* Does the ioctl request FIONREAD (the bytes after the mark of an open
   file, or the bytes a pipe or a socket has to read), and FIONBIO and
   SIOCATMARK for pipes and sockets, and TIOCGWINSZ and TIOCSWINSZ for a
   terminal. The other requests fail with ENOTTY. */
int ioctl(int fd, unsigned long op, void *param) {
  short ref = __mac_fd_ref(fd);
  const struct __mac_fd_ops *ops = __mac_fd_ops(fd);
  if (op == TIOCGWINSZ)
    return tcgetwinsize(fd, param);
  if (op == TIOCSWINSZ)
    return tcsetwinsize(fd, param);
  if (__mac_fd_console(fd) && !terminal(fd)) {
    errno = ENOTTY;
    return -1;
  }
  if (ops) {
    void *obj = __mac_fd_obj(fd, ops, NULL);
    if (op == FIONREAD) {
      *(int *)param = (int)ops->nread(obj);
      return 0;
    }
    if (op == FIONBIO) {
      int fl = fcntl(fd, F_GETFL);
      return fcntl(fd, F_SETFL, *(int *)param ? fl | O_NONBLOCK : fl & ~O_NONBLOCK);
    }
    if (op == SIOCATMARK) {
      *(int *)param = 0;        /* MacTCP gives no urgent data */
      return 0;
    }
    errno = ENOTTY;
    return -1;
  }
  if (!ref) {
    errno = EBADF;
    return -1;
  }
  if (op == FIONREAD) {
    long eof, pos = __mac_fd_tell(fd);
    OSErr err = GetEOF(ref, &eof);
    if (err != noErr)
      return fail(err);
    *(int *)param = (int)(eof - pos);
    return 0;
  }
  errno = ENOTTY;
  return -1;
}

/* Sets or gets the action for a signal, over signal(). Only sa_handler
   is used: a signal handler gets only the signal number. */
int sigaction(int sig, const struct sigaction *restrict act,
              struct sigaction *restrict old) {
  _sig_func_ptr was;
  if (act)
    was = signal(sig, act->sa_handler);
  else if ((was = signal(sig, SIG_DFL)) != SIG_ERR)
    signal(sig, was);
  if (was == SIG_ERR)
    return -1;
  if (old) {
    memset(old, 0, sizeof *old);
    old->sa_handler = was;
  }
  return 0;
}

/* The settings of a terminal that openpty made, on either side (pty.c). The
   console window has none: these fail with ENOTTY there, and always on 68k. */
static int no_terminal(void) {
  errno = ENOTTY;
  return -1;
}

int tcgetattr(int fd, struct termios *t) {
#if defined(__powerpc__)
  struct sh_pty *p = terminal(fd);
  if (p) {
    *t = p->t;
    return 0;
  }
#endif
  (void)fd;
  (void)t;
  return no_terminal();
}

/* The other side makes \r\n of \n when it reads. So a change of that waits,
   with TCSADRAIN and TCSAFLUSH, until it has read what was written before:
   else the last lines come without their \r. The program that made the
   terminal does not wait: it would wait for itself. */
int tcsetattr(int fd, int when, const struct termios *t) {
#if defined(__powerpc__)
  struct sh_pty *p = terminal(fd);
  if (p) {
    if (when != TCSANOW && ((p->t.c_oflag ^ t->c_oflag) & (OPOST | ONLCR)) && p->owner != __mac_pid)
      while (p->con && p->con->owner && p->con->out->len && !__mac_thread_signal())
        __mac_wait();
    if (when == TCSAFLUSH)
      tcflush(fd, TCIFLUSH);
    p->t = *t;
    return 0;
  }
#endif
  (void)fd;
  (void)when;
  (void)t;
  return no_terminal();
}

int tcgetwinsize(int fd, struct winsize *size) {
#if defined(__powerpc__)
  struct sh_pty *p = terminal(fd);
  if (p) {
    *size = p->size;
    return 0;
  }
#endif
  (void)fd;
  (void)size;
  return no_terminal();
}

/* A new size that the program with the master sets gives the programs on the
   terminal SIGWINCH. */
int tcsetwinsize(int fd, const struct winsize *size) {
#if defined(__powerpc__)
  struct sh_pty *p = terminal(fd);
  if (p) {
    int same = p->size.ws_row == size->ws_row && p->size.ws_col == size->ws_col;
    p->size = *size;
    if (!same && __mac_pty_resized)
      __mac_pty_resized(p);
    return 0;
  }
#endif
  (void)fd;
  (void)size;
  return no_terminal();
}

/* Waits until the other side has read the output. */
int tcdrain(int fd) {
#if defined(__powerpc__)
  struct sh_pty *p = terminal(fd);
  if (p) {
    while (p->con && p->con->owner && p->con->out->len)
      __mac_wait();
    return 0;
  }
#endif
  (void)fd;
  return no_terminal();
}

/* Not for a terminal of openpty either: fails with ENOTTY. */
int tcflow(int fd, int action) {
  (void)fd;
  (void)action;
  errno = ENOTTY;
  return -1;
}

/* Drops what was typed and not read (TCIFLUSH), or the output that was not
   read (TCOFLUSH). */
int tcflush(int fd, int queue) {
#if defined(__powerpc__)
  struct sh_pty *p = terminal(fd);
  if (p && p->con) {
    char buf[128];
    if (queue != TCOFLUSH) {
      p->flush = 1;             /* what waits on the other side */
      while (__mac_ring_read(p->con->in, buf, sizeof buf) > 0)
        ;
    }
    while (queue != TCIFLUSH && __mac_ring_read(p->con->out, buf, sizeof buf) > 0)
      ;
    return 0;
  }
#endif
  (void)fd;
  (void)queue;
  return no_terminal();
}

/* Not for a terminal of openpty either: fails with ENOTTY. */
int tcsendbreak(int fd, int duration) {
  (void)fd;
  (void)duration;
  errno = ENOTTY;
  return -1;
}

/* No terminal has a process group or a session: these fail with ENOTTY. */
pid_t tcgetpgrp(int fd) {
  (void)fd;
  errno = ENOTTY;
  return -1;
}

int tcsetpgrp(int fd, pid_t group) {
  (void)fd;
  (void)group;
  errno = ENOTTY;
  return -1;
}

pid_t tcgetsid(int fd) {
  (void)fd;
  errno = ENOTTY;
  return -1;
}

/* Gives an error number: ENODEV for the console, which has no path, and
   ENOTTY for the other descriptors. */
int ttyname_r(int fd, char *buf, size_t size) {
  (void)buf;
  (void)size;
  return isatty(fd) ? ENODEV : ENOTTY;
}

/* No terminal has a name: gives NULL with errno set, as ttyname_r. */
char *ttyname(int fd) {
  errno = ttyname_r(fd, NULL, 0);
  return NULL;
}

/* Gives the input speed in t. */
speed_t cfgetispeed(const struct termios *t) { return t->c_ispeed; }

/* Gives the output speed in t. */
speed_t cfgetospeed(const struct termios *t) { return t->c_ospeed; }

/* Sets the input speed in t. */
int cfsetispeed(struct termios *t, speed_t speed) {
  t->c_ispeed = speed;
  return 0;
}

/* Sets the output speed in t. */
int cfsetospeed(struct termios *t, speed_t speed) {
  t->c_ospeed = speed;
  return 0;
}

/* Sets t to raw mode: no line editing, no echo, 8-bit characters. */
void cfmakeraw(struct termios *t) {
  t->c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
  t->c_oflag &= ~OPOST;
  t->c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
  t->c_cflag &= ~(CSIZE | PARENB);
  t->c_cflag |= CS8;
}

/* Gives the owner of the item at path to the one user: it succeeds when
   the item exists. */
int chown(const char *path, uid_t owner, gid_t group) {
  struct stat st;
  (void)owner;
  (void)group;
  return stat(path, &st);
}

/* The same for a link itself. */
int lchown(const char *path, uid_t owner, gid_t group) {
  struct stat st;
  (void)owner;
  (void)group;
  return lstat(path, &st);
}

/* Gives the owner of an open file to the one user: it succeeds when fd
   is open. */
int fchown(int fd, uid_t owner, gid_t group) {
  struct stat st;
  (void)owner;
  (void)group;
  return fstat(fd, &st);
}

/* Locks an open file when mode has no write permission, and unlocks it
   otherwise (as chmod). */
int fchmod(int fd, mode_t mode) {
  FCBPBRec fcb;
  HParamBlockRec hp;
  Str255 name;
  OSErr err;
  short ref = __mac_fd_ref(fd);
  if (!ref) {
    if (__mac_fd_console(fd))
      return 0;
    errno = EBADF;
    return -1;
  }
  err = __mac_fcb_info(ref, &fcb, name);
  if (err != noErr)
    return fail(err);
  memset(&hp, 0, sizeof hp);
  hp.fileParam.ioNamePtr = name;
  hp.fileParam.ioVRefNum = fcb.ioFCBVRefNum;
  hp.fileParam.ioDirID = fcb.ioFCBParID;
  if (FMPB(PBHGetFInfoSync, &hp) == noErr && hp.fileParam.ioFlFndrInfo.fdType != 'APPL' &&
      hp.fileParam.ioFlFndrInfo.fdType != 'appe' &&
      !(hp.fileParam.ioFlFndrInfo.fdFlags & MAC_EXEC) != !(mode & 0111)) {
    HParamBlockRec un = hp;
    un.fileParam.ioDirID = fcb.ioFCBParID;
    if (hp.fileParam.ioFlAttrib & 1)
      FMPB(PBHRstFLockSync, &un);
    hp.fileParam.ioFlFndrInfo.fdFlags ^= MAC_EXEC;
    hp.fileParam.ioDirID = fcb.ioFCBParID;
    FMPB(PBHSetFInfoSync, &hp);
  }
  hp.fileParam.ioDirID = fcb.ioFCBParID;
  err = (mode & 0222) ? FMPB(PBHRstFLockSync, &hp) : FMPB(PBHSetFLockSync, &hp);
  return err == noErr ? 0 : fail(err);
}

/* Keeps the mask for the next umask, and gives the last one. Files on the
   Mac have no permission bits, so it changes nothing else. */
mode_t umask(mode_t mask) {
  static mode_t cur = 022;
  mode_t was = cur;
  cur = mask & 0777;
  return was;
}

/* A path always starts at the list of volumes: fails with ENOSYS. */
int chroot(const char *path) {
  (void)path;
  errno = ENOSYS;
  return -1;
}

/* The one user is in no other group. */
int getgroups(int size, gid_t list[]) {
  (void)size;
  (void)list;
  return 0;
}

/* The program is the only process of its session. */
pid_t getsid(pid_t pid) {
  (void)pid;
  return getpid();
}

volatile unsigned long __mac_signals;

/* <signal.h> has these as macros only; a program in another language, or one
   that takes their address, needs the functions. */
#undef sigemptyset
#undef sigfillset
#undef sigaddset
#undef sigdelset
#undef sigismember

int sigemptyset(sigset_t *set) {
  return __sigemptyset(set);
}

int sigfillset(sigset_t *set) {
  return __sigfillset(set);
}

static int bad_signal(int sig) {
  if (sig > 0 && sig < _NSIG)
    return 0;
  errno = EINVAL;
  return 1;
}

int sigaddset(sigset_t *set, int sig) {
  return bad_signal(sig) ? -1 : __sigaddset(set, sig);
}

int sigdelset(sigset_t *set, int sig) {
  return bad_signal(sig) ? -1 : __sigdelset(set, sig);
}

int sigismember(const sigset_t *set, int sig) {
  return bad_signal(sig) ? -1 : __sigismember(set, sig);
}

/* Waits until a handler has run for a signal from another program or for
   the end of a child; other threads continue to run. */
int pause(void) {
  struct timespec ts = {0, 20000000};
  unsigned long before = __mac_signals;
  while (__mac_signals == before && !__mac_thread_signal() && nanosleep(&ts, NULL) == 0)
    ;
  errno = EINTR;
  return -1;
}

#if !defined(__powerpc__)       /* PowerPC: fork.c, spawn.c */
/* A program cannot make a copy of itself: fails with ENOSYS. */
pid_t fork(void) {
  errno = ENOSYS;
  return -1;
}

/* A program cannot run another in its place: fails with ENOSYS. */
int execve(const char *path, char *const argv[], char *const envp[]) {
  (void)path;
  (void)argv;
  (void)envp;
  errno = ENOSYS;
  return -1;
}

/* No program has child processes: fails with ECHILD. */
pid_t waitpid(pid_t pid, int *status, int options) {
  (void)pid;
  (void)status;
  (void)options;
  errno = ECHILD;
  return -1;
}

/* A program cannot start another program here: gives ENOSYS. */
int posix_spawn(pid_t *restrict pid, const char *restrict path,
                const posix_spawn_file_actions_t *actions,
                const posix_spawnattr_t *restrict attr,
                char *const argv[restrict], char *const envp[restrict]) {
  (void)pid;
  (void)path;
  (void)actions;
  (void)attr;
  (void)argv;
  (void)envp;
  return ENOSYS;
}

/* A program cannot start another program here: gives ENOSYS. */
int posix_spawnp(pid_t *restrict pid, const char *restrict file,
                 const posix_spawn_file_actions_t *actions,
                 const posix_spawnattr_t *restrict attr,
                 char *const argv[restrict], char *const envp[restrict]) {
  return posix_spawn(pid, file, actions, attr, argv, envp);
}

/* Starts an empty list of file actions for posix_spawn. */
int posix_spawn_file_actions_init(posix_spawn_file_actions_t *actions) {
  *actions = NULL;
  return 0;
}

/* Releases a list of file actions: it holds nothing. */
int posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *actions) {
  (void)actions;
  return 0;
}

/* Adds an open action. posix_spawn fails, so nothing is kept. */
int posix_spawn_file_actions_addopen(posix_spawn_file_actions_t *restrict actions,
                                     int fd, const char *restrict path,
                                     int flags, mode_t mode) {
  (void)actions;
  (void)fd;
  (void)path;
  (void)flags;
  (void)mode;
  return 0;
}

/* Adds a dup2 action. posix_spawn fails, so nothing is kept. */
int posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t *actions,
                                     int fd, int to) {
  (void)actions;
  (void)fd;
  (void)to;
  return 0;
}

/* Adds a close action. posix_spawn fails, so nothing is kept. */
int posix_spawn_file_actions_addclose(posix_spawn_file_actions_t *actions,
                                      int fd) {
  (void)actions;
  (void)fd;
  return 0;
}

#endif

/* Makes a new folder from a template that ends in "XXXXXX", which it
   changes to the name it used. Gives the template, or NULL with errno
   set. picolibc has mkstemp but not this. */
char *mkdtemp(char *tmpl) {
  static const char digits[] = "abcdefghijklmnopqrstuvwxyz0123456789";
  size_t n = strlen(tmpl);
  if (n < 6 || strcmp(tmpl + n - 6, "XXXXXX") != 0) {
    errno = EINVAL;
    return NULL;
  }
  unsigned long seed = (unsigned long)time(NULL) ^ (unsigned long)(size_t)tmpl;
  for (int tries = 0; tries < 100; tries++) {
    unsigned long v = seed + (unsigned long)tries * 7919UL;
    for (int i = 0; i < 6; i++) {
      tmpl[n - 6 + i] = digits[v % 36];
      v /= 36;
    }
    if (mkdir(tmpl, 0700) == 0) return tmpl;
    if (errno != EEXIST) return NULL;
  }
  errno = EEXIST;
  return NULL;
}
