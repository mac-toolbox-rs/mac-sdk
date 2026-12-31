/* File descriptors over the File Manager: open, close, read, write,
 * lseek, pread, pwrite, dup, dup2, fcntl and fsync. Descriptors 0, 1 and
 * 2 are the console (stdin reads from input.c, stdout and stderr write to
 * console.c) until dup2 puts something else there; the others are open
 * data forks, folders, pipes, sockets (see __mac_fd_new) or copies of a
 * console descriptor.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <macfile.h>
#include <poll.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include "macos.h"
#include "mp.h"
#include "proc.h"

/* The file type and creator that open(..., O_CREAT) gives a new file, as
   in MPW's C library: a TEXT file that SimpleText opens. A program may
   change them before it creates a file. */
OSType _ftype = 'TEXT';
OSType _fcreator = 'ttxt';

#define NFD MAC_NFD

/* An open file description: what dup'd descriptors share (the file and its
   offset, or the pipe or socket). The offset is the library's own: every
   read and write gives the File Manager its position (fsFromStart), so pread
   and pwrite never move it (a call is one File Manager request, or a
   thread's pieces of a large one: file_io). */
struct ofd {
  short ref;            /* the File Manager's reference number of a file */
  int flags;            /* the open() flags */
  long pos;             /* a file's offset */
  const struct __mac_fd_ops *ops; /* a pipe's or a socket's, or NULL */
  void *obj;            /* the pipe or the socket */
  int nfds;             /* descriptors that name it */
  int calls;            /* calls in progress on it */
  char used;            /* 0 when the slot is free */
  volatile long lk;     /* a file's offset (read, write, lseek) */
  volatile long ek;     /* a file's length, while a write makes it longer */
  struct sh_file *sh;   /* a file that another program has too (proc.h), or NULL */
};

static struct ofd ofds[NFD];
/* Descriptors 0 to 2 with no description are the console. */
static struct {
  struct ofd *o;
  char cloexec;
} fds[NFD];

/* In MP mode the table is shared by the main thread and the tasks (which
   make their file calls themselves when the system allows it, route.c):
   tab guards fds[], the slots of ofds[] and the counts, and is held only
   around those (never across a call). A file's own lock is held across its
   one File Manager call. A thread that holds either never waits for
   another thread: the File Manager runs a task's call without the main
   thread, and a proxy (a Thread Manager thread) never yields inside a
   synchronous call. */
static volatile long tab;
#define TLOCK() (__mac_mp ? __mac_ll_lock(&tab) : (void)0)
#define TUNLOCK() (__mac_mp ? __mac_ll_unlock(&tab) : (void)0)
/* A shared file's position is in the shared table, with a lock that the
   other programs' tasks take too. The description's own lock comes first:
   sh changes under it (__mac_fd_export). */
static __inline__ void OLOCK(struct ofd *o) {
  if (__mac_mp)
    __mac_ll_lock(&o->lk);
  if (o->sh) {
    __mac_sh_enter();
    __mac_ll_lock(&o->sh->lk);
  }
}
static __inline__ void OUNLOCK(struct ofd *o) {
  if (o->sh) {
    __mac_ll_unlock(&o->sh->lk);
    __mac_sh_leave();
  }
  if (__mac_mp)
    __mac_ll_unlock(&o->lk);
}
#define POS(o) (*((o)->sh ? &(o)->sh->pos : &(o)->pos))
#define ELOCK(o) (__mac_mp ? __mac_ll_lock(&(o)->ek) : (void)0)
#define EUNLOCK(o) (__mac_mp ? __mac_ll_unlock(&(o)->ek) : (void)0)

/* Sets errno for a File Manager error and gives -1. */
static int fail(OSErr err) {
  errno = __mac_errno(err);
  return -1;
}

/* Tells if the caller may use o: on an MP task only a file (when the tasks
   make File Manager calls) or an object that says so. */
static int allowed(struct ofd *o) {
  if (__mac_mp && __mac_mp_on_task())
    return o->ops ? (o->ops->direct && o->ops->direct(o->obj)) : __mac_mp_fm;
  (void)o;
  return 1;
}

/* The file of a description, for its locks (filelock.c). */
static int identity(struct ofd *o, struct __mac_file_id *id) {
  FCBPBRec fcb;
  if (o->ops)
    return -1;
  memset(&fcb, 0, sizeof fcb);
  fcb.ioRefNum = o->ref;
  if (FMPB(PBGetFCBInfoSync, &fcb) != noErr)
    return -1;
  id->vref = fcb.ioFCBVRefNum;
  id->num = fcb.ioFCBFlNm;
  return 0;
}

/* The locks that a close takes away: the program's own on the file, and,
   when nobody has the description any more, the description's. */
static void let_go(struct ofd *o) {
  struct __mac_file_id id;
  if (identity(o, &id) == 0)
    __mac_lock_closed(&id);
  if (!o->sh)
    __mac_lock_drop(o);
}

/* Closes the file or the object of a description nobody uses any more, and
   frees the slot. */
static int final(struct ofd *o) {
  int r = 0;
  if (__mac_locks_used)
    let_go(o);
  if (o->ops) {
    r = o->ops->close(o->obj);
  } else if (o->sh && (__mac_sh_unheld(o->sh, SH_FILE),
                       __atomic_sub_fetch(&o->sh->refs, 1, __ATOMIC_ACQ_REL) > 0)) {
    /* another program still has the file */
  } else {
    ParamBlockRec pb;
    OSErr err;
    if (o->sh)
      __mac_lock_drop(o->sh);   /* a lock that another program asked for */
    memset(&pb, 0, sizeof pb);
    pb.ioParam.ioRefNum = o->ref;
    err = FMPB(PBCloseSync, &pb);
    if (err != noErr)
      r = fail(err);
    if (__mac_away)
      __mac_away_delete();
  }
  TLOCK();
  o->ops = NULL;
  o->obj = NULL;
  o->used = 0;
  TUNLOCK();
  return r;
}

/* Tells if fd is 0, 1 or 2 and still the console it was at the start. */
static int std_console(int fd) {
  int r;
  if (fd < 0 || fd > 2)
    return 0;
  TLOCK();
  r = !fds[fd].o;
  TUNLOCK();
  return r;
}

void (*__mac_fd_closed)(int fd);

/* Takes a call reference on the description of fd: it stays (and so does
   its object) until put, also when fd is closed meanwhile. */
static struct ofd *get(int fd) {
  struct ofd *o = NULL;
  TLOCK();
  if (fd >= 0 && fd < NFD && (o = fds[fd].o) != NULL)
    o->calls++;
  TUNLOCK();
  if (!o) {
    errno = EBADF;
    return NULL;
  }
  return o;
}

static void put(struct ofd *o) {
  int last;
  TLOCK();
  last = --o->calls == 0 && o->nfds == 0;
  TUNLOCK();
  if (last)
    final(o);
}

/* get, for a call that the caller may make itself (allowed); EBADF when
   fd changed under a task's call to something it may not touch. */
static struct ofd *use(int fd) {
  struct ofd *o = get(fd);
  if (o && !allowed(o)) {
    put(o);
    errno = EBADF;
    return NULL;
  }
  return o;
}

/* Drops a descriptor's hold on o (the table lock held): gives 1 when o must
   be closed now (final), 2 when other threads are in its calls and must be
   woken (the caller then holds a call reference: abort, then put). */
static int drop(struct ofd *o) {
  if (--o->nfds > 0)
    return 0;
  if (o->calls == 0)
    return 1;
  if (o->ops && o->ops->abort) {
    o->calls++;
    return 2;
  }
  return 0;
}

static int after_drop(struct ofd *o, int what) {
  if (what == 1)
    return final(o);
  if (what == 2) {
    o->ops->abort(o->obj);
    put(o);
  }
  return 0;
}

/* A free description slot (the table lock held), or NULL. */
static struct ofd *new_ofd(void) {
  int i;
  for (i = 0; i < NFD; i++)
    if (!ofds[i].used) {
      struct ofd *o = &ofds[i];
      memset(o, 0, sizeof *o);
      o->used = 1;
      o->nfds = 1;
      return o;
    }
  return NULL;
}

/* The lowest free descriptor that is min or more (the table lock held), or
   -1. */
static int free_slot(int min) {
  int fd;
  for (fd = min < 3 ? 3 : min; fd < NFD; fd++)
    if (!fds[fd].o)
      return fd;
  return -1;
}

/* Reads from the console. */
static long console_in(void *buf, size_t n) {
  long count;
  if (!__mac_host_read(buf, n, &count))
    count = __mac_console_read(buf, n);
  if (count < 0)
    errno = EIO;
  return count;
}

/* Writes to the console as descriptor fd (1 or 2). */
static long console_out(int fd, const void *buf, size_t n) {
  if (!__mac_host_write(fd, buf, n))
    __mac_console_write(buf, n);
  return (long)n;
}

/* The functions of a copy of a console descriptor (dup, dup2). The object
   is the number of the first descriptor, 0 to 2: stdout and stderr stay
   apart for a host that reads them (hostcon.c). */
static long con_read(void *obj, void *buf, size_t n, int nonblock) {
  (void)obj, (void)nonblock;
  return console_in(buf, n);
}

static long con_write(void *obj, const void *buf, size_t n, int nonblock) {
  (void)nonblock;
  return console_out((int)(long)obj, buf, n);
}

static short con_ready(void *obj) {
  (void)obj;
  return POLLIN | POLLOUT;
}

static int con_close(void *obj) {
  (void)obj;
  return 0;
}

static long con_nread(void *obj) {
  (void)obj;
  return 0;
}

static const struct __mac_fd_ops con_ops = {
  con_read, con_write, con_ready, con_close, con_nread, S_IFCHR,
  NULL, NULL, NULL, NULL,
};

/* The null device: /dev/null, and a standard descriptor that the parent of
   this program had closed. */
static long null_read(void *obj, void *buf, size_t n, int nonblock) {
  (void)obj, (void)buf, (void)n, (void)nonblock;
  return 0;
}

static long null_write(void *obj, const void *buf, size_t n, int nonblock) {
  (void)obj, (void)buf, (void)nonblock;
  return (long)n;
}

static int null_direct(void *obj) {
  (void)obj;
  return 1;
}

static const struct __mac_fd_ops null_ops = {
  null_read, null_write, con_ready, con_close, con_nread, S_IFCHR,
  null_direct, NULL, NULL, NULL,
};

/* The description of fd for a new descriptor (the table lock held), with
   one more descriptor counted. A console descriptor that has none gets a
   new one, which only the copy names. NULL when fd is not open (*err gets
   EBADF) or there is no free description (EMFILE). */
static struct ofd *share(int fd, int *err) {
  struct ofd *o = fd >= 0 && fd < NFD ? fds[fd].o : NULL;
  if (o) {
    o->nfds++;
    return o;
  }
  *err = EBADF;
  if (fd < 0 || fd > 2)
    return NULL;
  *err = EMFILE;
  o = new_ofd();
  if (o) {
    o->flags = fd == 0 ? O_RDONLY : O_WRONLY;
    o->ops = &con_ops;
    o->obj = (void *)(long)fd;
  }
  return o;
}

/* Gives a descriptor for a file or an object, or -1 with EMFILE. It is fd,
   or the first free one when fd is negative. */
static int install(short ref, const struct __mac_fd_ops *ops, void *obj, int flags, int fd) {
  struct ofd *o;
  TLOCK();
  if (fd < 0)
    fd = free_slot(3);
  o = fd < 0 ? NULL : new_ofd();
  if (o) {
    o->ref = ref;
    o->flags = flags;
    o->ops = ops;
    o->obj = obj;
    fds[fd].o = o;
    fds[fd].cloexec = (flags & O_CLOEXEC) != 0;
  }
  TUNLOCK();
  if (!o) {
    errno = EMFILE;
    return -1;
  }
  return fd;
}

int __mac_fd_direct(int fd) {
  struct ofd *o = get(fd);
  int r;
  if (!o)
    return 0;
  r = allowed(o);
  put(o);
  return r;
}

/* Gives the length of path without the suffix "/..namedfork/rsrc" or
   "/..namedfork/data" (as on Mac OS X), and tells if it named the
   resource fork. */
static size_t fork_suffix(const char *path, int *rsrc) {
  static const char tail[] = "/..namedfork/";
  size_t n = strlen(path), t = sizeof tail - 1;
  *rsrc = 0;
  if (n > t + 4 && memcmp(path + n - t - 4, tail, t) == 0) {
    if (strcmp(path + n - 4, "rsrc") == 0) {
      *rsrc = 1;
      return n - t - 4;
    }
    if (strcmp(path + n - 4, "data") == 0)
      return n - t - 4;
  }
  return n;
}

/* Makes a file with the type and creator of new files. The H calls name
   the library's current folder (mp.h; 0 and 0 outside MP mode, the default
   folder). The 64K ROM has no HFS calls. */
static OSErr new_file(StringPtr name) {
  HParamBlockRec pb;
  short vref;
  long dir;
  OSErr err;
  if (!__mac_has_hfs())
    return Create(name, 0, _fcreator, _ftype);
  __mac_cwd(&vref, &dir);
  memset(&pb, 0, sizeof pb);
  pb.fileParam.ioNamePtr = name;
  pb.fileParam.ioVRefNum = vref;
  pb.fileParam.ioDirID = dir;
  err = FMPB(PBHCreateSync, &pb);
  if (err == noErr)
    __mac_set_type(name, _ftype, _fcreator);
  return err;
}

/* Marks the file name in the library's current folder as one to run, or not
   (MAC_EXEC, macos.h). Programs are marked by their type. */
void __mac_set_exec(StringPtr name, int on) {
  HParamBlockRec pb;
  short vref;
  long dir;
  if (!__mac_has_hfs())
    return;
  __mac_cwd(&vref, &dir);
  memset(&pb, 0, sizeof pb);
  pb.fileParam.ioNamePtr = name;
  pb.fileParam.ioVRefNum = vref;
  pb.fileParam.ioDirID = dir;
  if (FMPB(PBHGetFInfoSync, &pb) != noErr || pb.fileParam.ioFlFndrInfo.fdType == 'APPL' ||
      pb.fileParam.ioFlFndrInfo.fdType == 'appe' || !(pb.fileParam.ioFlFndrInfo.fdFlags & MAC_EXEC) == !on)
    return;
  pb.fileParam.ioFlFndrInfo.fdFlags ^= MAC_EXEC;
  pb.fileParam.ioDirID = dir;
  FMPB(PBHSetFInfoSync, &pb);
}

void __mac_set_type(StringPtr name, OSType type, OSType creator) {
  HParamBlockRec pb;
  short vref;
  long dir;
  __mac_cwd(&vref, &dir);
  memset(&pb, 0, sizeof pb);
  pb.fileParam.ioNamePtr = name;
  pb.fileParam.ioVRefNum = vref;
  pb.fileParam.ioDirID = dir;
  if (FMPB(PBHGetFInfoSync, &pb) == noErr) {
    pb.fileParam.ioFlFndrInfo.fdType = type;
    pb.fileParam.ioFlFndrInfo.fdCreator = creator;
    pb.fileParam.ioDirID = dir;
    FMPB(PBHSetFInfoSync, &pb);
  }
}

/* Opens the data fork of a file, and makes it if O_CREAT is set. A path
   that ends in "/..namedfork/rsrc" opens the resource fork. A folder
   gives a folder descriptor (at.c); O_DIRECTORY opens only a folder. */
int open(const char *path, int flags, ...) {
  Str255 name;
  HParamBlockRec pb;
  OSErr err;
  int fd, acc = flags & O_ACCMODE, rsrc, made, exec = 0, touch = 0;
  char file[PATH_MAX], linked[PATH_MAX];
  size_t len = fork_suffix(path, &rsrc);
  short vref;
  long dir;

  if (flags & O_CREAT) {
    va_list ap;
    va_start(ap, flags);
    exec = (va_arg(ap, int) & 0111) != 0;
    va_end(ap);
  }
  if (len != strlen(path)) {
    if (len >= sizeof file) {
      errno = ENAMETOOLONG;
      return -1;
    }
    memcpy(file, path, len);
    file[len] = 0;
    path = file;
  }
  /* O_EXCL is to make a new file, and never through a link. */
  if (!(path = __mac_follow(path, linked, !(flags & O_NOFOLLOW) && (flags & (O_CREAT | O_EXCL)) != (O_CREAT | O_EXCL))))
    return -1;
  if (strcmp(path, "/dev/null") == 0)
    return __mac_fd_new(&null_ops, &fds, flags & ~O_TRUNC);
  if (strcmp(path, "/dev/tty") == 0 && __mac_fd_console(0))
    return dup(0);
  if (__mac_is_root(path))
    return __mac_dir_open(path, flags);
  made = ((flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC)) ? __mac_path_write : __mac_path_for)(
      path, name, (flags & O_CREAT ? MAC_PATH_FILE : MAC_PATH_FIND) | MAC_PATH_PLAIN);
  if (made < 0)
    return -1;
  if (made) {
    __mac_set_type(name, _ftype, _fcreator);
    if (exec)
      __mac_set_exec(name, 1);
  } else {
    /* A named pipe (mkfifo) is a file of type 'fifo' (unix.c), which only
       the main thread may open. A folder gives a folder descriptor (at.c). */
    CInfoPBRec ci;
    Str255 ciname;
    if (__mac_cat_info_link(path, &ci, ciname) == noErr) {
      if (ci.hFileInfo.ioFlAttrib & 0x10) {
        if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) {
          errno = EEXIST;
          return -1;
        }
        return __mac_dir_open(path, flags);
      }
      if (IS_LINK(ci.hFileInfo.ioFlFndrInfo) && !(flags & O_EXCL)) {
        errno = ELOOP;
        return -1;
      }
      if (flags & O_DIRECTORY) {
        errno = ENOTDIR;
        return -1;
      }
      if (ci.hFileInfo.ioFlFndrInfo.fdType == 'fifo') {
        extern int __mac_route_fifo_open(const char *path, int flags);
        if (__mac_mp_on_task())
          return __mac_route_fifo_open(path, flags);
        return __mac_fifo_open(path, flags);
      }
      /* The code of a program comes from its file while it runs (always with
         virtual memory): who writes to the file changes the program. */
      if (acc != O_RDONLY && (ci.hFileInfo.ioFlFndrInfo.fdType == 'APPL' || ci.hFileInfo.ioFlFndrInfo.fdType == 'appe') &&
          __mac_runs(name)) {
        errno = ETXTBSY;
        return -1;
      }
    }
  }
  if ((flags & O_CREAT) && !made) {
    __mac_create_begin(); /* not inside a listing or a rename (mp.h) */
    err = new_file(name);
    __mac_create_end();
    if (err == dupFNErr) {
      if (flags & O_EXCL)
        return fail(err);
    } else if (err != noErr) {
      return fail(err);
    } else {
      made = 1;
      if (exec)
        __mac_set_exec(name, 1);
    }
  }
  memset(&pb, 0, sizeof pb);
  if (__mac_has_hfs()) {
    __mac_cwd(&vref, &dir);
    pb.ioParam.ioNamePtr = name;
    pb.ioParam.ioVRefNum = vref;
    /* shared: as on Unix, a file may be open for writing more than once
       (two programs open a lock file so, and ask flock who is first) */
    pb.ioParam.ioPermssn = acc == O_RDONLY ? fsRdPerm : fsRdWrShPerm;
    pb.fileParam.ioDirID = dir;
    {
      unsigned long g = __mac_replace_gen();
      err = rsrc ? FMPB(PBHOpenRFSync, &pb) : FMPB(PBHOpenSync, &pb);
      if (err == fnfErr && __mac_replace_overlap(g)) {
        /* a rename replaced the file meanwhile (mp.h) */
        pb.ioParam.ioVRefNum = vref;
        pb.fileParam.ioDirID = dir;
        err = rsrc ? FMPB(PBHOpenRFSync, &pb) : FMPB(PBHOpenSync, &pb);
        __mac_replace_lock(0);
      }
    }
  } else {
    ParamBlockRec ob;
    memset(&ob, 0, sizeof ob);
    ob.ioParam.ioNamePtr = name;
    ob.ioParam.ioPermssn = acc == O_RDONLY ? fsRdPerm : acc == O_WRONLY ? fsWrPerm : fsRdWrPerm;
    err = rsrc ? FMPB(PBOpenRFSync, &ob) : FMPB(PBOpenSync, &ob);
    pb.ioParam.ioRefNum = ob.ioParam.ioRefNum;
  }
  if (err != noErr)
    return fail(err);
  if ((flags & O_TRUNC) && acc != O_RDONLY) {
    ParamBlockRec eb;
    memset(&eb, 0, sizeof eb);
    eb.ioParam.ioRefNum = pb.ioParam.ioRefNum;
    /* An empty file does not change, so the Mac leaves its date. For POSIX
       it is written now: programs mark a time so ("> stamp" in makefiles). */
    touch = !made && FMPB(PBGetEOFSync, &eb) == noErr && !eb.ioParam.ioMisc;
    eb.ioParam.ioMisc = 0;
    err = FMPB(PBSetEOFSync, &eb);
    if (err != noErr) {
      memset(&eb, 0, sizeof eb);
      eb.ioParam.ioRefNum = pb.ioParam.ioRefNum;
      FMPB(PBCloseSync, &eb);
      return fail(err);
    }
  }
  fd = install(pb.ioParam.ioRefNum, NULL, NULL, flags, -1);
  if (fd >= 0 && touch) {
    int was = errno;
    futimens(fd, NULL);
    errno = was;
  }
  if (fd < 0) {
    ParamBlockRec cb;
    memset(&cb, 0, sizeof cb);
    cb.ioParam.ioRefNum = pb.ioParam.ioRefNum;
    FMPB(PBCloseSync, &cb);
  }
  return fd;
}

/* Closes fd. The file, pipe or socket closes when its last descriptor
   closes and no other thread is in one of its calls; a socket that another
   thread waits in is told first (abort), and that thread's call comes back
   with an error. Descriptors 0 to 2 are never without a use: the console
   stays open, and one that dup2 changed is the console again. */
int close(int fd) {
  struct ofd *o;
  int what = 0;
  if (__mac_fd_closed)
    __mac_fd_closed(fd);
  if (__mac_locks_used && !std_console(fd) && (o = get(fd)) != NULL) {
    struct __mac_file_id id;
    if (allowed(o) && identity(o, &id) == 0)
      __mac_lock_closed(&id);
    put(o);
  }
  TLOCK();
  o = fd >= 0 && fd < NFD ? fds[fd].o : NULL;
  if (o) {
    fds[fd].o = NULL;
    what = drop(o);
  }
  TUNLOCK();
  if (!o) {
    if (fd >= 0 && fd < 3)
      return 0;
    errno = EBADF;
    return -1;
  }
  return after_drop(o, what);
}

/* Gives a new descriptor for an object that is not a file (a pipe or a
   socket). The calls of "ops" read, write and close it. */
int __mac_fd_new(const struct __mac_fd_ops *ops, void *obj, int flags) {
  return install(0, ops, obj, flags, -1);
}

int __mac_fd_new_at(const struct __mac_fd_ops *ops, void *obj, int flags, int fd) {
  return install(0, ops, obj, flags, fd);
}

/* Gives the object of a descriptor, if its calls are "ops" (or any calls,
   for NULL), and its flags. Sets ENOTSOCK for other descriptors. */
void *__mac_fd_obj(int fd, const struct __mac_fd_ops *ops, int *flags) {
  struct ofd *o;
  void *obj = NULL;
  TLOCK();
  o = fd >= 0 && fd < NFD ? fds[fd].o : NULL;
  if (o && o->ops && (!ops || o->ops == ops)) {
    obj = o->obj;
    if (flags)
      *flags = o->flags;
  }
  TUNLOCK();
  if (!obj)
    errno = o || (fd >= 0 && fd < 3) ? ENOTSOCK : EBADF;
  return obj;
}

void *__mac_fd_get(int fd, const struct __mac_fd_ops *ops, int *flags, void **h) {
  struct ofd *o;
  if (std_console(fd)) {
    errno = ENOTSOCK;
    return 0;
  }
  if (!(o = use(fd)))
    return NULL;
  if (!o->ops || (ops && o->ops != ops)) {
    put(o);
    errno = ENOTSOCK;
    return NULL;
  }
  if (flags)
    *flags = o->flags;
  *h = o;
  return o->obj;
}

void *__mac_fd_hold(int fd, const struct __mac_fd_ops **ops, void **obj) {
  struct ofd *o = use(fd);
  if (!o)
    return NULL;
  *ops = o->ops;
  *obj = o->obj;
  return o;
}

void __mac_fd_put(void *h) {
  put(h);
}

/* Gives the calls of a descriptor, or NULL for a file. */
const struct __mac_fd_ops *__mac_fd_ops(int fd) {
  const struct __mac_fd_ops *ops = NULL;
  TLOCK();
  if (fd >= 0 && fd < NFD && fds[fd].o)
    ops = fds[fd].o->ops;
  TUNLOCK();
  return ops;
}

/* Gives the lowest free descriptor that is min or more (and 3 or more),
   and makes it a copy of from, in one step. The two share the file and its
   offset. */
static int dup_from(int from, int min, int cloexec) {
  struct ofd *o = NULL;
  int to, err = EMFILE;
  if (min < 0 || min >= NFD) {
    errno = EINVAL;
    return -1;
  }
  TLOCK();
  to = free_slot(min);
  if (to >= 0)
    o = share(from, &err);
  else if (from < 0 || from >= NFD || (from > 2 && !fds[from].o))
    err = EBADF;
  if (o) {
    fds[to].o = o;
    fds[to].cloexec = (char)cloexec;
  }
  TUNLOCK();
  if (!o) {
    errno = err;
    return -1;
  }
  return to;
}

/* Gives a new descriptor for the file of fd. */
int dup(int fd) {
  return dup_from(fd, 3, 0);
}

/* Makes descriptor to a copy of descriptor fd. With to 0, 1 or 2 the
   standard input or output is then that file, pipe or socket; a copy that
   dup made before of the console descriptor puts the console back. */
int dup2(int fd, int to) {
  struct ofd *o, *old = NULL;
  int what = 0, err = EBADF, same;
  if (to < 0 || to >= NFD) {
    errno = EBADF;
    return -1;
  }
  if (__mac_fd_closed && fd != to)
    __mac_fd_closed(to);
  TLOCK();
  same = fd == to && (fds[fd].o || fd < 3);
  o = fd == to ? NULL : share(fd, &err);
  if (o) {
    old = fds[to].o;
    if (old)
      what = drop(old);
    fds[to].o = o;
    fds[to].cloexec = 0;
  }
  TUNLOCK();
  if (same)
    return to;
  if (!o) {
    errno = err;
    return -1;
  }
  if (old)
    after_drop(old, what);
  return to;
}

/* ---- locks (filelock.c; 68k: there is no other program that asks) ---- */

/* Sets a lock, and waits for it when wait is set. */
static int lock_wait(struct ofd *o, const struct __mac_file_id *id, int whole, int kind, long start, long end,
                     int wait) {
  int err, turns = 0;
  for (;;) {
    void *owner = !whole ? NULL : o->sh ? (void *)o->sh : (void *)o;
    err = __mac_lock(id, owner, whole && o->sh, kind, start, end, NULL);
    if (err != EAGAIN || !wait)
      break;
    __mac_ring_pause(&turns);
    if (__mac_canceled() || __mac_thread_signal())
      return -1;
  }
  if (err) {
    errno = err;
    return -1;
  }
  return 0;
}

/* F_SETLK, F_SETLKW and F_GETLK: the program's locks on parts of a file. */
static int lock_range(int fd, int cmd, struct flock *l) {
  struct ofd *o;
  int r = -1;
  if (std_console(fd) || !(o = use(fd))) {
    if (std_console(fd))
      errno = EINVAL;
    return -1;
  }
  if (o->ops || (l->l_type != F_RDLCK && l->l_type != F_WRLCK && l->l_type != F_UNLCK)) {
    errno = EINVAL;
  } else if (cmd != F_GETLK && ((l->l_type == F_RDLCK && (o->flags & O_ACCMODE) == O_WRONLY) ||
                                (l->l_type == F_WRLCK && (o->flags & O_ACCMODE) == O_RDONLY))) {
    errno = EBADF;
  } else {
    struct __mac_file_id id;
    ParamBlockRec pb;
    long long start = l->l_start, end;
    memset(&pb, 0, sizeof pb);
    pb.ioParam.ioRefNum = o->ref;
    if (l->l_whence == SEEK_CUR) {
      start += POS(o);
    } else if (l->l_whence == SEEK_END) {
      FMPB(PBGetEOFSync, &pb);
      start += (long)pb.ioParam.ioMisc;
    }
    end = l->l_len == 0 ? 0x7FFFFFFF : start + l->l_len - 1;
    if (l->l_len < 0) {
      end = start - 1;
      start += l->l_len;
    }
    if (end > 0x7FFFFFFF)
      end = 0x7FFFFFFF;
    if (start < 0 || end < start || identity(o, &id) != 0) {
      errno = EINVAL;
    } else if (cmd == F_GETLK) {
      struct __mac_lock_info who;
      __mac_lock(&id, NULL, 0, l->l_type == F_WRLCK ? 2 : 1, (long)start, (long)end, &who);
      if (who.pid) {
        l->l_type = who.excl ? F_WRLCK : F_RDLCK;
        l->l_whence = SEEK_SET;
        l->l_start = who.start;
        l->l_len = who.end == 0x7FFFFFFF ? 0 : who.end - who.start + 1;
        l->l_pid = (short)who.pid;
      } else {
        l->l_type = F_UNLCK;
      }
      r = 0;
    } else {
      r = lock_wait(o, &id, 0, l->l_type == F_WRLCK ? 2 : l->l_type == F_RDLCK, (long)start, (long)end,
                    cmd == F_SETLKW);
    }
  }
  put(o);
  return r;
}

/* Locks an open file, for it and the copies of its descriptor. */
int flock(int fd, int op) {
  struct ofd *o;
  int r = 0;
  if (std_console(fd))
    return 0;
  if (!(o = use(fd)))
    return -1;
  if (o->ops) {
    put(o);
    errno = EBADF;
    return -1;
  }
  {
    struct __mac_file_id id;
    int how = op & ~LOCK_NB;
    if (how != LOCK_SH && how != LOCK_EX && how != LOCK_UN) {
      errno = EINVAL;
      r = -1;
    } else if (identity(o, &id) == 0) { /* a volume without file numbers: no lock */
      r = lock_wait(o, &id, 1, how == LOCK_EX ? 2 : how == LOCK_SH, 0, 0x7FFFFFFF, !(op & LOCK_NB));
    }
  }
  put(o);
  return r;
}

/* F_GETPATH (macfile.h): the path of an open file or folder. */
static int fd_path(int fd, char *buf) {
  FCBPBRec fcb;
  Str255 name;
  OSErr err;
  struct ofd *o;
  if (std_console(fd)) {
    errno = EBADF;              /* no item of a disk, as a pipe is not in Mac OS X */
    return -1;
  }
  if (!(o = use(fd)))
    return -1;
  if (o->ops) {
    put(o);
    if (__mac_folder_fd_path(fd, buf) == 0)
      return 0;
    if (errno == ENOTDIR)
      errno = EBADF;
    return -1;
  }
  if (!__mac_has_hfs()) {       /* the 64K ROM has no GetFCBInfo */
    put(o);
    errno = ENOSYS;
    return -1;
  }
  memset(&fcb, 0, sizeof fcb);
  fcb.ioNamePtr = name;
  fcb.ioRefNum = o->ref;
  err = FMPB(PBGetFCBInfoSync, &fcb);
  put(o);
  if (err != noErr)
    return fail(err);
  return __mac_item_path(fcb.ioFCBVRefNum, fcb.ioFCBParID, name, buf);
}

/* The fcntl commands for descriptors: F_DUPFD, F_DUPFD_CLOEXEC, F_GETFD,
   F_SETFD, F_GETFL and F_SETFL (O_APPEND and O_NONBLOCK; reads and writes
   of files never wait for long, so O_NONBLOCK changes nothing for them).
   A descriptor with FD_CLOEXEC does not go to the programs that this one
   starts (posix_spawn). */
int fcntl(int fd, int cmd, ...) {
  va_list ap;
  int arg, r = 0;
  struct ofd *o;
  va_start(ap, cmd);
  arg = va_arg(ap, int);
  va_end(ap);
  switch (cmd) {
  case F_DUPFD:
    return dup_from(fd, arg, 0);
#ifdef F_DUPFD_CLOEXEC
  case F_DUPFD_CLOEXEC:
    return dup_from(fd, arg, 1);
#endif
  case F_GETPATH:
    return fd_path(fd, (char *)arg);
  }
  if (cmd == F_GETLK || cmd == F_SETLK || cmd == F_SETLKW)
    return lock_range(fd, cmd, (struct flock *)arg);
  if (std_console(fd))        /* always there for a child */
    return cmd == F_GETFL ? (fd == 0 ? O_RDONLY : O_WRONLY) : 0;
  TLOCK();
  o = fd >= 0 && fd < NFD ? fds[fd].o : NULL;
  if (o) {
    switch (cmd) {
    case F_GETFD:
      r = fds[fd].cloexec ? FD_CLOEXEC : 0;
      break;
    case F_SETFD:
      fds[fd].cloexec = (arg & FD_CLOEXEC) != 0;
      break;
    case F_GETFL:
      r = o->flags & (O_ACCMODE | O_APPEND | O_NONBLOCK);
      break;
    case F_SETFL:
      o->flags = (o->flags & ~(O_APPEND | O_NONBLOCK)) | (arg & (O_APPEND | O_NONBLOCK));
      break;
    default:
      r = -2;
    }
  }
  TUNLOCK();
  if (!o) {
    errno = EBADF;
    return -1;
  }
  if (r == -2) {
    errno = EINVAL;
    return -1;
  }
  return r;
}

/* Writes the file's buffers to the disk, and then its volume's: the
   File Manager keeps a new file's catalog entry in its cache after
   PBFlushFile (on System 7.6.1 for at least 112 s), so without FlushVol a
   file that fsync returned for could be lost in a crash. */
int fsync(int fd) {
  ParamBlockRec pb;
  FCBPBRec fcb;
  OSErr err;
  struct ofd *o;
  if (std_console(fd))
    return 0;
  if (!(o = use(fd)))
    return -1;
  if (o->ops) {
    put(o);
    return 0;
  }
  memset(&pb, 0, sizeof pb);
  pb.ioParam.ioRefNum = o->ref;
  err = FMPB(PBFlushFileSync, &pb);
  if (err == noErr && __mac_has_hfs()) { /* the 64K ROM has no GetFCBInfo */
    memset(&fcb, 0, sizeof fcb);
    fcb.ioRefNum = o->ref;
    if (FMPB(PBGetFCBInfoSync, &fcb) == noErr) {
      memset(&pb, 0, sizeof pb);
      pb.ioParam.ioVRefNum = fcb.ioFCBVRefNum;
      err = FMPB(PBFlushVolSync, &pb);
    }
  }
  put(o);
  return err == noErr ? 0 : fail(err);
}

/* As fsync: the File Manager does not write the data without the size. */
int fdatasync(int fd) { return fsync(fd); }

/* One read or write of a file at a position (fsFromStart), or at its end
   (fsFromLEOF, append). Gives the File Manager result; *count is in and
   out; *at gets the position after the bytes. A write past the end makes
   the file longer first, as the File Manager will not: to pos, and only
   longer, under the description's length lock, so that two threads whose
   writes past the end fail together never cut off each other's bytes
   (pwrite takes no other lock). */
static OSErr file_io1(struct ofd *o, int wr, void *buf, long *count, long pos, int append, long *at) {
  ParamBlockRec pb;
  OSErr err;
  int tries;
  for (tries = 0; tries < 2; tries++) {
    memset(&pb, 0, sizeof pb);
    pb.ioParam.ioRefNum = o->ref;
    pb.ioParam.ioBuffer = buf;
    pb.ioParam.ioReqCount = *count;
    pb.ioParam.ioPosMode = append ? fsFromLEOF : fsFromStart;
    pb.ioParam.ioPosOffset = append ? 0 : pos;
    err = wr ? FMPB(PBWriteSync, &pb) : FMPB(PBReadSync, &pb);
    if (wr && !append && (err == eofErr || err == posErr) && tries == 0) {
      ParamBlockRec eb;
      OSErr e2;
      ELOCK(o);
      memset(&eb, 0, sizeof eb);
      eb.ioParam.ioRefNum = o->ref;
      e2 = FMPB(PBGetEOFSync, &eb);
      if (e2 == noErr && (long)eb.ioParam.ioMisc < pos) {
        memset(&eb, 0, sizeof eb);
        eb.ioParam.ioRefNum = o->ref;
        eb.ioParam.ioMisc = (Ptr)pos;
        e2 = FMPB(PBSetEOFSync, &eb);
      }
      EUNLOCK(o);
      if (e2 != noErr)
        break;
      continue;
    }
    break;
  }
  *count = pb.ioParam.ioActCount;
  if (at)
    *at = append ? pb.ioParam.ioPosOffset : pos + pb.ioParam.ioActCount;
  return err;
}

/* A thread's file call runs on the main thread's processor time (mp.c,
   pacing), and one call cannot be paced: a read of a whole 4 MB file
   kept the main thread from its event loop for 0.5 s (e2e_window,
   std::fs::read; diagnostic run D11-e2ew-1). So a thread reads and writes
   in pieces of FILE_PIECE, each one paced. An append stays one call, so
   that its bytes stay together in the file. */
#define FILE_PIECE (128L * 1024)
static OSErr file_io(struct ofd *o, int wr, void *buf, long *count, long pos, int append, long *at) {
  long want = *count, done = 0, n;
  OSErr err;
  if (append || want <= FILE_PIECE || !__mac_mp || !__mac_mp_on_task())
    return file_io1(o, wr, buf, count, pos, append, at);
  do {
    n = want - done < FILE_PIECE ? want - done : FILE_PIECE;
    err = file_io1(o, wr, (char *)buf + done, &n, pos + done, 0, 0);
    done += n;
  } while (err == noErr && n == FILE_PIECE && done < want);
  *count = done;
  if (at)
    *at = pos + done;
  return done > 0 && err != eofErr ? noErr : err; /* the bytes done, as POSIX */
}

/* Reads up to n bytes from fd (the console for descriptor 0, unless dup2
   changed it). */
ssize_t read(int fd, void *buf, size_t n) {
  long count = (long)n;
  OSErr err;
  struct ofd *o;
  __mac_breathe();
  __mac_thread_signal();      /* one that came before: its handler runs */
  if (__mac_canceled())
    return -1;
  if (fd == 0 && std_console(fd))
    return console_in(buf, n);
  if (!(o = use(fd)))
    return -1;
  if ((o->flags & O_ACCMODE) == O_WRONLY) {
    put(o);
    errno = EBADF;
    return -1;
  }
  if (o->ops) {
    count = o->ops->read(o->obj, buf, n, (o->flags & O_NONBLOCK) != 0);
    put(o);
    return count;
  }
  OLOCK(o);
  err = file_io(o, 0, buf, &count, POS(o), 0, &POS(o));
  OUNLOCK(o);
  put(o);
  if (err != noErr && err != eofErr)
    return fail(err);
  return count;
}

/* Writes n bytes to fd (the console for descriptors 1 and 2, unless dup2
   changed them). */
ssize_t write(int fd, const void *buf, size_t n) {
  long count = (long)n;
  OSErr err;
  struct ofd *o;
  __mac_breathe();
  __mac_thread_signal();      /* one that came before: its handler runs */
  if (__mac_canceled())
    return -1;
  if (fd != 0 && std_console(fd))
    return console_out(fd, buf, n);
  if (!(o = use(fd)))
    return -1;
  if ((o->flags & O_ACCMODE) == O_RDONLY) {
    put(o);
    errno = EBADF;
    return -1;
  }
  if (o->ops) {
    count = o->ops->write(o->obj, buf, n, (o->flags & O_NONBLOCK) != 0);
    put(o);
    return count;
  }
  OLOCK(o);
  err = file_io(o, 1, (void *)buf, &count, POS(o), (o->flags & O_APPEND) != 0, &POS(o));
  OUNLOCK(o);
  put(o);
  if (err != noErr)
    return fail(err);
  return count;
}

/* Moves the offset of fd, and makes the file longer if the new offset is
   after its end. */
off_t lseek(int fd, off_t offset, int whence) {
  long pos, eof;
  ParamBlockRec pb;
  OSErr err;
  struct ofd *o;
  if (std_console(fd)) {
    errno = ESPIPE;
    return -1;
  }
  if (!(o = use(fd)))
    return -1;
  if (o->ops) {
    /* /dev/null has no position, and a listing of a folder descriptor starts
       at its beginning each time (fdopendir), so to go there is no work. */
    int fine = o->ops == &null_ops ||
               (o->ops->mode == S_IFDIR && offset == 0 && whence == SEEK_SET);
    put(o);
    if (fine)
      return 0;                 /* as on Unix */
    errno = ESPIPE;
    return -1;
  }
  OLOCK(o);
  ELOCK(o); /* the length must not change while SEEK_END reads it (file_io) */
  memset(&pb, 0, sizeof pb);
  pb.ioParam.ioRefNum = o->ref;
  err = FMPB(PBGetEOFSync, &pb);
  eof = (long)pb.ioParam.ioMisc;
  pos = POS(o);
  if (err == noErr) {
    if (whence == SEEK_SET)
      pos = 0;
    else if (whence == SEEK_END)
      pos = eof;
    else if (whence != SEEK_CUR)
      err = 1;
  }
  if (err == noErr && (offset > 0x7FFFFFFF - pos || pos + offset < 0))
    err = 1;
  if (err == noErr) {
    pos += (long)offset; /* past the end too: a write there makes the file longer (file_io1) */
  }
  EUNLOCK(o);
  if (err == noErr)
    POS(o) = pos;
  OUNLOCK(o);
  put(o);
  if (err == 1) {
    errno = EINVAL;
    return -1;
  }
  if (err != noErr)
    return fail(err);
  return pos;
}

/* Reads at offset without a change to the offset of fd. */
ssize_t pread(int fd, void *buf, size_t n, off_t offset) {
  long count = (long)n;
  OSErr err;
  struct ofd *o;
  if (std_console(fd)) {
    errno = ESPIPE;
    return -1;
  }
  if (!(o = use(fd)))
    return -1;
  if (o->ops) {
    put(o);
    errno = ESPIPE;
    return -1;
  }
  if (offset < 0 || offset > 0x7FFFFFFF) {
    put(o);
    errno = EINVAL;
    return -1;
  }
  err = file_io(o, 0, buf, &count, (long)offset, 0, NULL);
  put(o);
  if (err != noErr && err != eofErr)
    return fail(err);
  return count;
}

/* Writes at offset without a change to the offset of fd. */
ssize_t pwrite(int fd, const void *buf, size_t n, off_t offset) {
  long count = (long)n;
  OSErr err;
  struct ofd *o;
  if (std_console(fd)) {
    errno = ESPIPE;
    return -1;
  }
  if (!(o = use(fd)))
    return -1;
  if (o->ops) {
    put(o);
    errno = ESPIPE;
    return -1;
  }
  if (offset < 0 || offset > 0x7FFFFFFF) {
    put(o);
    errno = EINVAL;
    return -1;
  }
  err = file_io(o, 1, (void *)buf, &count, (long)offset, 0, NULL);
  put(o);
  if (err != noErr)
    return fail(err);
  return count;
}

long __mac_fd_tell(int fd) {
  struct ofd *o = get(fd);
  long pos;
  if (!o)
    return -1;
  pos = o->ops ? -1 : POS(o);
  put(o);
  return pos;
}

/* Gives the File Manager reference number of an open file descriptor,
   or 0 for the console or a descriptor that is not open. */
short __mac_fd_ref(int fd) {
  short ref = 0;
  TLOCK();
  if (fd >= 0 && fd < NFD && fds[fd].o && !fds[fd].o->ops)
    ref = fds[fd].o->ref;
  TUNLOCK();
  return ref;
}

int __mac_fd_console(int fd) {
  const struct __mac_fd_ops *ops;
  if (std_console(fd))
    return 1;
  ops = __mac_fd_ops(fd);
  if (ops == &__mac_rcon_ops)
    return 1;
  return ops == &con_ops;
}

/* Tells if fd is the console. */
int isatty(int fd) {
  if (__mac_fd_console(fd))
    return 1;
  errno = ENOTTY;
  return 0;
}

/* Reads into each buffer in turn, and stops at the first short read. */
ssize_t readv(int fd, const struct iovec *iov, int count) {
  ssize_t total = 0;
  int i;
  for (i = 0; i < count; i++) {
    ssize_t got = read(fd, iov[i].iov_base, iov[i].iov_len);
    if (got < 0)
      return total ? total : -1;
    total += got;
    if ((size_t)got < iov[i].iov_len)
      break;
  }
  return total;
}

/* Writes each buffer in turn, and stops at the first short write. */
ssize_t writev(int fd, const struct iovec *iov, int count) {
  ssize_t total = 0;
  int i;
  for (i = 0; i < count; i++) {
    ssize_t put = write(fd, iov[i].iov_base, iov[i].iov_len);
    if (put < 0)
      return total ? total : -1;
    total += put;
    if ((size_t)put < iov[i].iov_len)
      break;
  }
  return total;
}

/* Reads each buffer in turn at an offset; the file's own stays. */
ssize_t preadv(int fd, const struct iovec *iov, int count, off_t offset) {
  ssize_t total = 0;
  int i;
  for (i = 0; i < count; i++) {
    ssize_t n = pread(fd, iov[i].iov_base, iov[i].iov_len, offset + total);
    if (n < 0)
      return total ? total : -1;
    total += n;
    if ((size_t)n < iov[i].iov_len)
      break;
  }
  return total;
}

/* Writes each buffer in turn at an offset; the file's own stays. */
ssize_t pwritev(int fd, const struct iovec *iov, int count, off_t offset) {
  ssize_t total = 0;
  int i;
  for (i = 0; i < count; i++) {
    ssize_t n = pwrite(fd, iov[i].iov_base, iov[i].iov_len, offset + total);
    if (n < 0)
      return total ? total : -1;
    total += n;
    if ((size_t)n < iov[i].iov_len)
      break;
  }
  return total;
}

/* ---- descriptors for another program (proc.h) ---- */

int __mac_fd_cloexec(int fd) {
  int r = -1;
  TLOCK();
  if (fd >= 0 && fd < NFD && fds[fd].o)
    r = fds[fd].cloexec != 0;
  else if (fd >= 0 && fd < 3)
    r = 0;
  TUNLOCK();
  return r;
}

/* Tells if two descriptors have one description, or are both the console
   as it was at the start. */
int __mac_fd_same(int a, int b) {
  int r;
  TLOCK();
  r = a >= 0 && b >= 0 && a < NFD && b < NFD && fds[a].o == fds[b].o && (fds[a].o || (a < 3 && b < 3));
  TUNLOCK();
  return r;
}

/* A free file slot of the shared table with one reference, or NULL. */
static struct sh_file *new_sh_file(void) {
  struct sh_table *t = __mac_sh_table(1);
  int i;
  for (i = 0; t && i < SH_FILES; i++) {
    long none = 0;
    if (__atomic_compare_exchange_n(&t->files[i].refs, &none, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
      t->files[i].lk = 0;
      return &t->files[i];
    }
  }
  return NULL;
}

int __mac_fd_export(int fd, struct sh_obj *out) {
  struct ofd *o;
  int r = 0;
  memset(out, 0, sizeof *out);
  if (__mac_fd_console(fd)) {
    out->kind = SH_CONSOLE;     /* spawn.c gives it the console */
    out->flags = O_RDWR;
    if (__mac_fd_ops(fd) == &__mac_rcon_ops)
      out->p = __mac_fd_obj(fd, &__mac_rcon_ops, NULL);
    return 0;
  }
  if (!(o = get(fd)))
    return EBADF;
  out->flags = o->flags;
  if (!o->ops) {
    OLOCK(o);
    if (!o->sh) {
      struct sh_file *f = new_sh_file();
      if (f) {
        f->ref = o->ref;
        f->pos = o->pos;
        __mac_lock_moved(o, f);
        __mac_sh_enter();
        __mac_ll_lock(&f->lk);  /* OUNLOCK gives it back */
        o->sh = f;
      }
    }
    if (o->sh) {
      __atomic_add_fetch(&o->sh->refs, 1, __ATOMIC_ACQ_REL);
      out->kind = SH_FILE;
      out->p = o->sh;
    } else {
      r = ENFILE;
    }
    OUNLOCK(o);
  } else if (o->ops == &null_ops) {
    out->kind = SH_NULL;
  } else if (o->ops == &__mac_pipe_ops) {
    r = __mac_pipe_export(o->obj, out);
  } else {
    r = ENOTSUP;                /* a socket, a named pipe or a folder */
  }
  put(o);
  if (r == 0)
    out->held = 1;
  return r;
}

int (*__mac_pair_export)(void *sock, struct sh_obj *in, struct sh_obj *out);
void (*__mac_pair_exit)(void *sock);

int __mac_fd_export_pair(int fd, struct sh_obj *in, struct sh_obj *out) {
  struct ofd *o;
  int r = ENOTSUP;
  if (!__mac_pair_export || !(o = get(fd)))
    return ENOTSUP;
  if (o->ops && (o->ops->mode & S_IFMT) == S_IFSOCK) {
    int nonblock = o->flags & O_NONBLOCK;
    if (in)
      memset(in, 0, sizeof *in);
    if (out)
      memset(out, 0, sizeof *out);
    r = __mac_pair_export(o->obj, in, out);
    if (r == 0 && in) {
      in->flags = O_RDONLY | nonblock;
      in->held = 1;
    }
    if (r == 0 && out) {
      out->flags = O_WRONLY | nonblock;
      out->held = 1;
    }
  }
  put(o);
  return r;
}

int __mac_fd_import(const struct sh_obj *obj, const int *list, int count) {
  struct ofd *o;
  const struct __mac_fd_ops *ops = NULL;
  void *p = obj->p;
  int i;
  if (count == 0)
    return -1;
  if (obj->kind == SH_NULL) {
    ops = &null_ops;
    p = &fds;
  } else if (obj->kind == SH_CONSOLE) {
    ops = &__mac_rcon_ops;
  } else if (obj->kind == SH_PIPE_R || obj->kind == SH_PIPE_W) {
    ops = &__mac_pipe_ops;
    if (!(p = __mac_pipe_import(obj)))
      return -1;
  }
  TLOCK();
  if ((o = new_ofd()) != NULL) {
    o->flags = obj->flags;
    o->ops = ops;
    if (ops) {
      o->obj = p;
    } else {
      o->sh = p;
      o->ref = o->sh->ref;
    }
    o->nfds = count;
    for (i = 0; i < count; i++) {
      fds[list[i]].o = o;
      fds[list[i]].cloexec = 0;
    }
  }
  TUNLOCK();
  return o ? 0 : -1;
}

/* The end of the program: gives back what other programs have too. The
   tasks are out of the shared table by now (__mac_proc_exit). The system
   closes the rest. */
int __mac_fd_only_here(const struct __mac_file_id *f) {
  int i, here = 0, shared = 0;
  for (i = 0; i < NFD; i++) {
    struct ofd *o = &ofds[i];
    struct __mac_file_id id;
    int file;
    TLOCK();
    file = o->used && !o->ops && o->nfds > 0;
    if (file)
      o->calls++;
    TUNLOCK();
    if (!file)
      continue;
    if (identity(o, &id) == 0 && id.vref == f->vref && id.num == f->num) {
      here = 1;
      shared |= o->sh != NULL;
    }
    put(o);
  }
  return here && !shared;
}


/* fork.c: a copy of the table, whose descriptors hold their files too; NULL
   without memory. */
void *__mac_fds_save(void) {
  int fd;
  void *copy = malloc(sizeof fds);
  if (!copy)
    return NULL;
  TLOCK();
  memcpy(copy, fds, sizeof fds);
  for (fd = 0; fd < NFD; fd++)
    if (fds[fd].o)
      fds[fd].o->nfds++;
  TUNLOCK();
  return copy;
}

/* Closes the descriptors and takes those of the copy, which is freed. */
void __mac_fds_restore(void *copy) {
  int fd;
  for (fd = 0; fd < NFD; fd++) {
    struct ofd *o;
    int what = 0;
    TLOCK();
    o = fds[fd].o;
    if (o)
      what = drop(o);
    memcpy(&fds[fd], (char *)copy + (size_t)fd * sizeof fds[0], sizeof fds[0]);
    TUNLOCK();
    if (o)
      after_drop(o, what);
  }
  free(copy);
}

int __mac_fd_count(const struct __mac_fd_ops *ops, int (*is)(void *obj, void *arg), void *arg) {
  int i, n = 0;
  TLOCK();
  for (i = 0; i < NFD; i++)
    n += ofds[i].used && ofds[i].ops == ops && is(ofds[i].obj, arg);
  TUNLOCK();
  return n;
}

void __mac_fd_close_all(void) {
  int fd, i;
  for (i = 0; i < NFD; i++) {
    struct ofd *o = &ofds[i];
    if (o->used && __mac_pair_exit && o->ops && (o->ops->mode & S_IFMT) == S_IFSOCK)
      __mac_pair_exit(o->obj);
    if (!o->used || !(o->sh || (!o->ops && __mac_away) || o->ops == &__mac_pipe_ops || (o->ops && S_ISCHR(o->ops->mode))))
      continue;
    for (fd = 0; fd < NFD; fd++)
      if (fds[fd].o == o)
        fds[fd].o = NULL;
    final(o);
  }
}

long __mac_con_in(void *buf, size_t n) {
  return console_in(buf, n);
}

long __mac_con_out(const void *buf, size_t n) {
  return console_out(1, buf, n);
}
