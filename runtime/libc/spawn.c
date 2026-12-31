/* posix_spawn, waitpid and kill (execve: fork.c): programs that start programs
 * (PowerPC, System 7.5 or later; proc.h has the design, proc.c the child's
 * side). A child is an application in its own partition, which Mac OS gives
 * back whole when it ends.
 *
 * Every application can be started (one with windows once: a second start
 * gives EBUSY, and mac_open brings it to the front). One that has this C library gets its
 * arguments, environment, current folder and descriptors, and gives an exit
 * status. Another runs as if the Finder had started it: its status is 0. A
 * tool (background only) that ends before it takes its arguments could not
 * start, or died at its start: waitpid gives SIGKILL, as for one that dies later.
 *
 * These calls run on the main thread, or in a proxy when an MP task makes
 * them (routes.txt). A start that has to copy the program first takes many
 * turns of the main thread: it gives SPAWN_MORE until then, and route.c (on
 * 68k posix_spawn below) asks again.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <Aliases.h>
#include <AppleEvents.h>
#include <Events.h>
#include <Files.h>
#include <Folders.h>
#include <MacMemory.h>
#include <Processes.h>
#include <Resources.h>
#include "macos.h"
#include "macspawn.h"
#include "mp.h"
#include "proc.h"

extern char **environ;
#if defined(__m68k__)
extern unsigned long (*__mac_memory_reclaim)(unsigned long n); /* pool.c */
#endif

/* LaunchApplication's flags that the headers do not have */
enum { kLaunchDontSwitch = 0x0200, kLaunchNoFileFlags = 0x0800 };

/* ---- file actions and attributes ---- */

enum { ACT_OPEN, ACT_DUP2, ACT_CLOSE, ACT_CHDIR };
struct action {
  int kind, fd, to, flags;
  mode_t mode;
  char *path;
};
struct __posix_spawn_file_actions {
  int count, room;
  struct action *list;
};

int posix_spawn_file_actions_init(posix_spawn_file_actions_t *a) {
  *a = calloc(1, sizeof **a);
  return *a ? 0 : ENOMEM;
}

int posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *a) {
  int i;
  if (*a) {
    for (i = 0; i < (*a)->count; i++)
      free((*a)->list[i].path);
    free((*a)->list);
    free(*a);
  }
  *a = NULL;
  return 0;
}

static int add(posix_spawn_file_actions_t *a, int kind, int fd, int to, const char *path) {
  struct __posix_spawn_file_actions *l = *a;
  struct action *x;
  if (kind != ACT_CHDIR && (fd < 0 || to < 0))
    return EBADF;
  if (l->count == l->room) {
    x = realloc(l->list, (size_t)(l->room + 8) * sizeof *x);
    if (!x)
      return ENOMEM;
    l->list = x;
    l->room += 8;
  }
  x = &l->list[l->count];
  memset(x, 0, sizeof *x);
  x->kind = kind;
  x->fd = fd;
  x->to = to;
  if (path && !(x->path = strdup(path)))
    return ENOMEM;
  l->count++;
  return 0;
}

int posix_spawn_file_actions_addopen(posix_spawn_file_actions_t *restrict a, int fd,
                                     const char *restrict path, int flags, mode_t mode) {
  int e = add(a, ACT_OPEN, fd, 0, path);
  if (e == 0) {
    (*a)->list[(*a)->count - 1].flags = flags;
    (*a)->list[(*a)->count - 1].mode = mode;
  }
  return e;
}

int posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t *a, int fd, int to) {
  return add(a, ACT_DUP2, fd, to, NULL);
}

int posix_spawn_file_actions_addclose(posix_spawn_file_actions_t *a, int fd) {
  return add(a, ACT_CLOSE, fd, 0, NULL);
}

int posix_spawn_file_actions_addchdir_np(posix_spawn_file_actions_t *restrict a,
                                         const char *restrict path) {
  return add(a, ACT_CHDIR, 0, 0, path);
}

int posix_spawn_file_actions_addchdir(posix_spawn_file_actions_t *restrict a, const char *restrict path);
int posix_spawn_file_actions_addchdir(posix_spawn_file_actions_t *restrict a, const char *restrict path) {
  return add(a, ACT_CHDIR, 0, 0, path);
}

/* The attributes are kept and mean nothing: Mac OS has no process groups,
   and a child starts with every signal at its default. */
struct __posix_spawnattr {
  short flags;
  pid_t group;
  sigset_t def, mask;
};

int posix_spawnattr_init(posix_spawnattr_t *a) {
  *a = calloc(1, sizeof **a);
  return *a ? 0 : ENOMEM;
}

int posix_spawnattr_destroy(posix_spawnattr_t *a) {
  free(*a);
  *a = NULL;
  return 0;
}

int posix_spawnattr_setflags(posix_spawnattr_t *a, short flags) {
  (*a)->flags = flags;
  return 0;
}

int posix_spawnattr_getflags(const posix_spawnattr_t *restrict a, short *restrict flags) {
  *flags = (*a)->flags;
  return 0;
}

int posix_spawnattr_setpgroup(posix_spawnattr_t *a, pid_t group) {
  (*a)->group = group;
  return 0;
}

int posix_spawnattr_getpgroup(const posix_spawnattr_t *restrict a, pid_t *restrict group) {
  *group = (*a)->group;
  return 0;
}

int posix_spawnattr_setsigdefault(posix_spawnattr_t *restrict a, const sigset_t *restrict set) {
  (*a)->def = *set;
  return 0;
}

int posix_spawnattr_getsigdefault(const posix_spawnattr_t *restrict a, sigset_t *restrict set) {
  *set = (*a)->def;
  return 0;
}

int posix_spawnattr_setsigmask(posix_spawnattr_t *restrict a, const sigset_t *restrict set) {
  (*a)->mask = *set;
  return 0;
}

int posix_spawnattr_getsigmask(const posix_spawnattr_t *restrict a, sigset_t *restrict set) {
  *set = (*a)->mask;
  return 0;
}

/* ---- the children's console ---- */

static struct sh_con *my_con;

int __mac_sh_gone(unsigned long high, unsigned long low) {
  ProcessSerialNumber psn;
  ProcessInfoRec info;
  psn.highLongOfPSN = high;
  psn.lowLongOfPSN = low;
  memset(&info, 0, sizeof info);
  info.processInfoLength = sizeof info;
  return GetProcessInformation(&psn, &info) != noErr;
}

/* Shows up to max bytes of what the children wrote. */
static void show(unsigned long max) {
  char buf[512];
  long n;
  while (max && (n = __mac_ring_read(my_con->out, buf, sizeof buf)) > 0) {
    __mac_con_out(buf, (size_t)n);
    max = max > (unsigned long)n ? max - (unsigned long)n : 0;
  }
}

/* SIGCHLD, when a child has ended and waitpid would give it. Like the other
   signals it only runs a handler, on the main thread, at a wait or while
   main runs in an MP task; waits do not end with EINTR for it. A handler
   that waits (it writes to a pipe) comes back here: the children that end
   then get their signal after it, since raise has set SIG_DFL meanwhile. */
static void signal_ended(void) {
  static unsigned long told[SH_PROCS], next;
  static int busy;
  struct sh_table *t = __mac_sh_table(0);
  int i, late, some;
  void (*was)(int);
  if (busy)
    return;
  late = (long)(TickCount() - next) >= 0;
  some = __atomic_exchange_n(&__mac_fork_ended, 0, __ATOMIC_ACQ_REL);
  if (late)
    next = TickCount() + 10;
  for (i = 0; t && i < SH_PROCS; i++) {
    struct sh_proc *p = &t->procs[i];
    if (!p->state || !p->pid || p->parent != __mac_pid || told[i] == p->pid ||
        (p->state != SH_EXITED && !late))
      continue;
    if (__mac_sh_gone(p->pid_high, p->pid)) {
      told[i] = p->pid;
      some = 1;
    } else if (p->state == SH_EXITED) {
      __mac_doze_not();         /* in a moment */
    }
  }
  if (!some)
    return;
  was = signal(SIGCHLD, SIG_DFL);
  if (was == SIG_DFL || was == SIG_ERR)
    return;
  signal(SIGCHLD, was);
  if (was != SIG_IGN) {
    busy = 1;
    raise(SIGCHLD);
    busy = 0;
    __mac_doze_not();
    __mac_signals++;
  }
}

/* __mac_children: at every wait of the library's main thread. */
static void serve(void) {
  static int busy;
  int was = errno;
  signal_ended();
  errno = was;
  if (!my_con || busy)
    return;
  busy = 1;
  show(8192);
  /* With a window the line is ready when __mac_idle says so; the console
     file and the host agent give one at once. */
  if (my_con->want && (!__mac_console_idle || __mac_con_want == 2)) {
    char buf[256];
    long n = __mac_con_in(buf, sizeof buf);
    if (n > 0)
      __mac_ring_write(my_con->in, buf, (size_t)n);
    else
      my_con->eof = 1;
    my_con->want = 0;
    __mac_changed();
  }
  if (!my_con->want)
    __mac_con_want = 0;
  else if (!__mac_con_want)
    __mac_con_want = 1;
  busy = 0;
  errno = was;
}

/* Is program i on console c, or was it started by one that is, with other
   descriptors? With mine: also by this program. */
static int is_on(struct sh_table *t, int i, struct sh_con *c, int mine) {
  int turns, j, k;
  for (turns = 0; turns < SH_PROCS; turns++) {
    struct sh_proc *p = &t->procs[i];
    int other = 0;
    for (k = 0; k < p->nobjs; k++)
      if (p->objs[k].kind == SH_CONSOLE) {
        if (p->objs[k].p == c)
          return 1;
        other = 1;
      }
    if (other)
      return 0;
    if (p->parent == __mac_pid)
      return mine;
    for (j = 0; j < SH_PROCS && !(t->procs[j].state && t->procs[j].pid == p->parent); j++)
      ;
    if (j == SH_PROCS)
      return 0;
    i = j;
  }
  return 0;
}

static void signal_all(struct sh_con *c, int sig, int mine) {
  struct sh_table *t = __mac_sh_table(0);
  int i;
  for (i = 0; t && i < SH_PROCS; i++)
    if (t->procs[i].state == SH_ATTACHED && t->procs[i].sig != SIGKILL &&
        (sig != SIGWINCH || !t->procs[i].sig) && /* takes no other signal's place */
        is_on(t, i, c, mine))
      t->procs[i].sig = sig;
  __mac_changed();
}

void __mac_con_signal(struct sh_con *c, int sig) {
  signal_all(c, sig, 0);
}

/* Command-period: an interrupt for the children and for theirs, as a
   terminal gives. */
static void stop_children(void) {
  signal_all(my_con, SIGINT, 1);
}

int __mac_con_busy(struct sh_con *c) {
  struct sh_table *t = __mac_sh_table(0);
  int j, k;
  for (j = 0; t && j < SH_PROCS; j++)
    if (t->procs[j].state && t->procs[j].state != SH_EXITED)
      for (k = 0; k < t->procs[j].nobjs; k++)
        if (t->procs[j].objs[k].p == c && !__mac_sh_gone(t->procs[j].pid_high, t->procs[j].pid))
          return 1;
  return 0;
}

struct sh_con *__mac_sh_new_con(void) {
  struct sh_table *t = __mac_sh_table(1);
  int i;
  for (i = 0; t && i < SH_CONS; i++) {
    struct sh_con *c = &t->cons[i];
    if (c->used && ((c->owner && !__mac_sh_gone(0, c->owner)) || __mac_pty_of(c) || __mac_con_busy(c)))
      continue;
    c->used = 1;
    if (!c->out)
      c->out = __mac_sh_new_pipe();
    if (!c->in)
      c->in = __mac_sh_new_pipe();
    if (!c->out || !c->in) {
      c->owner = 0;
      return NULL;
    }
    c->out->len = c->in->len = 0;
    c->out->lk = c->in->lk = 0;
    c->want = c->eof = 0;
    c->owner = __mac_pid;
    return c;
  }
  return NULL;
}

/* A terminal for openpty, with one slave descriptor counted. Those of
   programs that have ended are given back first. */
struct sh_pty *__mac_pty_new(void) {
  struct sh_ptys *t = __mac_sh_ptys(1);
  struct sh_pty *p;
  int i;
  for (i = 0; t && i < SH_CONS; i++)
    if (t->p[i].con && __mac_sh_gone(0, t->p[i].owner)) {
      t->p[i].con->owner = 0;
      t->p[i].con = NULL;
    }
  for (i = 0; t && i < SH_CONS; i++) {
    p = &t->p[i];
    if (p->con)
      continue;
    p->owner = __mac_pid;
    p->master = p->slaves = 1;
    p->flush = 0;
    return (p->con = __mac_sh_new_con()) ? p : NULL;
  }
  return NULL;
}

/* The console for a child: this program's own, or the one it has from its
   parent. */
static void end_children(void);
static struct sh_con *console_for_child(void) {
  if (!my_con) {
    __mac_sh_ptys(0);           /* a console that is a terminal is not free */
    my_con = __mac_sh_new_con();
  }
  return my_con;
}

static void end_children(void) {
  if (my_con) {
    show(~0UL);
    my_con->owner = 0;          /* the children that run on have no console now */
  }
}

/* ---- the program's file ---- */

/* The program at path, through an alias. Gives 0 or an errno; *flags are
   its Finder flags. */
/* The spec of the file or folder at path. A path with folders in it may be
   relative to the current one, and the record has the folder it is in: only
   its last name is used. */
static OSErr spec_of(const char *path, CInfoPBRec *pb, FSSpec *spec) {
  Str255 name;
  OSErr err = __mac_cat_info(path, pb, name);
  int i, n;
  if (err != noErr)
    return err;
  n = name[0];
  if (n && name[n] != ':') {
    for (i = n; i && name[i] != ':'; i--)
      ;
    if (i) {
      name[0] = (unsigned char)(n - i);
      BlockMoveData(name + i + 1, name + 1, n - i);
    }
  }
  return FSMakeFSSpec(pb->hFileInfo.ioVRefNum, pb->hFileInfo.ioFlParID, name, spec);
}

static int find_app(const char *path, FSSpec *spec, unsigned short *flags) {
  CInfoPBRec pb;
  Boolean folder, alias;
  FInfo info;
  OSErr err = spec_of(path, &pb, spec);
  if (err != noErr)
    return __mac_errno(err);
  if (pb.hFileInfo.ioFlAttrib & 0x10)
    return EACCES;
  err = ResolveAliasFile(spec, true, &folder, &alias);
  if (err == noErr)
    err = FSpGetFInfo(spec, &info);
  if (err != noErr)
    return __mac_errno(err);
  if (folder || info.fdType == 'fifo') /* a named pipe: who reads it waits for a writer */
    return EACCES;
  if (!__mac_user_runs(spec->vRefNum, spec->parID))
    return EACCES;
  if (info.fdType != 'APPL' && info.fdType != 'appe')
    return ENOEXEC;
  *flags = (unsigned short)info.fdFlags;
  return 0;
}

static int launch(FSSpec *spec, unsigned short flags, LaunchFlags more, void *params,
                  ProcessSerialNumber *psn) {
  extern void (*__mac_memory_unread)(void); /* pool.c */
  LaunchParamBlockRec pb;
  OSErr err;
  if (__mac_memory_unread) /* the new program may need it, and this one often only waits for it */
    __mac_memory_unread();
  memset(&pb, 0, sizeof pb);
  pb.launchBlockID = extendedBlock;
  pb.launchEPBLength = extendedBlockLen;
  pb.launchFileFlags = (INTEGER)flags;
  pb.launchControlFlags = (LaunchFlags)(launchContinue | more);
  pb.launchAppSpec = spec;
  pb.launchAppParameters = params;
#if defined(__m68k__)
  {
    /* With little memory, code that programs keep though they do not run it
       makes room (segment68.c): this one's at once, the others' at their next
       wait. */
    struct sh_table *t = __mac_sh_table(0);
    EventRecord ev;
    int turns;
    if (TempFreeMem() < 3L << 20) {
      if (t)
        t->wanted++;
      if (__mac_memory_reclaim)
        __mac_memory_reclaim(0x7FFFFFFF);
    }
    err = LaunchApplication(&pb);
    for (turns = 0; (err == memFullErr || err == -605 /* memFragErr */) && turns < 6; turns++) {
      if (!turns && t)
        t->wanted++;
      if (!turns && __mac_memory_reclaim)
        __mac_memory_reclaim(0x7FFFFFFF);
      else if (__mac_on_main())
        WaitNextEvent(0, &ev, 1, NULL);
      err = LaunchApplication(&pb);
    }
  }
#else
  err = LaunchApplication(&pb);
#endif
  *psn = pb.launchProcessSN;
  switch (err) {
  case noErr: return 0;
  case memFullErr:
  case -605 /* memFragErr */: return ENOMEM;
  default: return __mac_errno(err);
  }
}

/* The process of the program at spec, if it runs. */
static int running(const FSSpec *spec, ProcessSerialNumber *psn) {
  psn->highLongOfPSN = 0;
  psn->lowLongOfPSN = kNoProcess;
  while (GetNextProcess(psn) == noErr) {
    ProcessInfoRec info;
    FSSpec at;
    memset(&info, 0, sizeof info);
    info.processInfoLength = sizeof info;
    info.processAppSpec = &at;
    if (GetProcessInformation(psn, &info) == noErr && at.vRefNum == spec->vRefNum &&
        at.parID == spec->parID && EqualString(at.name, spec->name, false, true))
      return 1;
  }
  return 0;
}

struct runs {
  const unsigned char *name;
  short vref;
  long dir;
  int yes;
};
static void look_for_it(void *arg) {
  struct runs *r = arg;
  ProcessSerialNumber psn;
  FSSpec spec;
  r->yes = FSMakeFSSpec(r->vref, r->dir, r->name, &spec) == noErr && running(&spec, &psn);
}

/* Whether the application with this Mac path from the current folder runs now. */
int __mac_runs(const unsigned char *name) {
  struct runs r;
  long attr;
  if (__mac_gestalt(gestaltOSAttr, &attr) != noErr || !(attr & 8 /* the Process Manager is there */))
    return 0;
  r.name = name;
  r.yes = 0;
  __mac_cwd(&r.vref, &r.dir);
  if (__mac_mp_on_task())
    __mac_blue_call(look_for_it, &r);
  else
    look_for_it(&r);
  return r.yes;
}

/* The SIZE flags of the program at spec (its processMode bits), or 0. */
static unsigned size_flags(const FSSpec *spec) {
  short was = CurResFile(), ref;
  unsigned r = 0;
  Handle h;
  SetResLoad(false);            /* nothing marked "preload" */
  ref = HOpenResFile(spec->vRefNum, spec->parID, spec->name, fsRdPerm);
  SetResLoad(true);
  if (ref == -1)
    return 0;
  h = Get1Resource('SIZE', 0);  /* the user's own, before the program's */
  if (!h)
    h = Get1Resource('SIZE', -1);
  if (h && GetHandleSize(h) >= 2)
    r = *(unsigned short *)*h;
  CloseResFile(ref);
  UseResFile(was);
  return r;
}

/* ---- copies of a running program ---- */

/* The copy that is being made. It takes many turns of the main thread, a few
   ticks each, so that the other programs run in between: a program of 16 MB takes
   seconds on an old disk. Whoever asks for a program meanwhile goes on with it. */
static struct {
  char *buf;                    /* NULL: none is being made */
  long size, piece;             /* of the buffer; how much of it is used at once */
  short from, to;               /* the open files, of this fork: */
  int fork, place;
  long left;                    /* of the data fork; -1: all of it */
  FSSpec source, copy;
  FInfo info;
} copying;
/* The places (free_copy) that failed for this start, a bit each, and why. */
static int bad_places;
static OSErr bad_why;

static OSErr copy_open(void) {
  const FSSpec *a = &copying.source, *b = &copying.copy;
  OSErr err = copying.fork ? HOpenRF(a->vRefNum, a->parID, a->name, fsRdPerm, &copying.from)
                           : HOpenDF(a->vRefNum, a->parID, a->name, fsRdPerm, &copying.from);
  if (err != noErr)
    return err;
  err = copying.fork ? HOpenRF(b->vRefNum, b->parID, b->name, fsRdWrPerm, &copying.to)
                     : HOpenDF(b->vRefNum, b->parID, b->name, fsRdWrPerm, &copying.to);
#if defined(__m68k__)
  /* Not the segments of a 68k program (segment68.c), which are most of it: the
     copy's data fork only says where they are. Not for a copy beside the
     program, which stays when the program goes. */
  if (err == noErr && !copying.fork && !copying.place) {
    struct __attribute__((packed)) {
      long magic;
      FSSpec original;
    } at;
    long n = 4;
    if (FSRead(copying.from, &n, &at) == noErr && at.magic == 'SEG8') {
      at.magic = 'SEGF';
      at.original = *a;
      n = sizeof at;
      err = FSWrite(copying.to, &n, &at);
      SetFPos(copying.from, fsFromLEOF, 0);
    } else {
      SetFPos(copying.from, fsFromStart, 0);
    }
    if (err != noErr)
      FSClose(copying.to);
  }
#else
  /* The same of a PowerPC program with a trailer that says it can do without
     them (tools/link/shared-segments.py): the program itself, which is in front
     of its segments, and a trailer that names the original (segment.c). */
  copying.left = -1;
  if (err == noErr && !copying.fork) {
    struct __mac_shared_segments at;
    long n = sizeof at;
    if (SetFPos(copying.from, fsFromLEOF, -n) == noErr && FSRead(copying.from, &n, &at) == noErr && at.magic == 'SEGP')
      copying.left = (long)at.size;
    SetFPos(copying.from, fsFromStart, 0);
  }
#endif
  if (err != noErr)
    FSClose(copying.from);
  return err;
}

/* The pieces get larger as long as the disk is fast. With 64 KB for each turn
   the pauses took nearly all of the time: 15 s for the 18 MB of CMake on a
   1.25 GHz G4, whose disk needs half a second. */
enum { COPY_SIZE = 65536, COPY_MOST = 8 * COPY_SIZE, COPY_TURN = 50000 /* microseconds */ };

/* Its type is 'temp' until it is whole. */
static OSErr copy_start(const FSSpec *from, const FSSpec *to, const FInfo *info, int place) {
  long size = COPY_MOST;
  char *buf;
  OSErr err;
  while (!(buf = malloc((size_t)size)) && size > COPY_SIZE)
    size /= 2;
  err = buf ? HCreate(to->vRefNum, to->parID, to->name, info->fdCreator, 'temp') : memFullErr;
  if (err == noErr) {
    copying.source = *from;
    copying.copy = *to;
    copying.info = *info;
    copying.fork = 0;
    copying.place = place;
    copying.size = size;
    copying.piece = COPY_SIZE;
    if ((err = copy_open()) != noErr)
      HDelete(to->vRefNum, to->parID, to->name);
  }
  if (err != noErr)
    free(buf);
  else
    copying.buf = buf;
  return err;
}

/* Goes on with the copy for a few ticks. Gives 1 when there is more to do,
   0 when it is whole, or the OSErr that ended it. */
static int copy_more(void) {
  const FSSpec *to = &copying.copy;
  /* Not TickCount: it stands still while the disk keeps interrupts out. */
  unsigned long long start = __mac_microseconds();
  int is_open = 1;
  OSErr err;
  do {
    long n = copying.piece;
    OSErr w = noErr;
    unsigned long long began = __mac_microseconds();
#if defined(__powerpc__)
    if (copying.left == 0) {
      struct __mac_shared_segments at;
      memset(&at, 0, sizeof at);
      at.magic = 'SEGF';
      at.size = (unsigned long)copying.place;
      at.original = copying.source;
      n = sizeof at;
      w = FSWrite(copying.to, &n, &at);
      n = 0;
      err = eofErr;
    } else {
      if (copying.left > 0 && n > copying.left)
        n = copying.left;
      err = FSRead(copying.from, &n, copying.buf);
      if (copying.left > 0)
        copying.left -= n;
    }
#else
    err = FSRead(copying.from, &n, copying.buf);
#endif
    if (n > 0 && (err == noErr || err == eofErr))
      w = FSWrite(copying.to, &n, copying.buf);
    if (copying.piece < copying.size && __mac_microseconds() - began < COPY_TURN / 4)
      copying.piece *= 2;
    if (w != noErr)
      err = w;
    else if (err == eofErr) {
      is_open = 0;
      FSClose(copying.from);
      err = FSClose(copying.to);
      if (err == noErr && copying.fork++ == 0) {
        err = copy_open();
        is_open = err == noErr;
      } else if (err == noErr) { /* a whole copy: only now a program */
        copying.info.fdFlags = 0;
        err = HSetFInfo(to->vRefNum, to->parID, to->name, &copying.info);
        if (err == noErr) {
          free(copying.buf);
          copying.buf = NULL;
          return 0;
        }
      }
    }
  } while (err == noErr && __mac_microseconds() - start < COPY_TURN);
  if (err == noErr)
    return 1;
  if (is_open) {
    FSClose(copying.from);
    FSClose(copying.to);
  }
  HDelete(to->vRefNum, to->parID, to->name);
  free(copying.buf);
  copying.buf = NULL;
  return err;
}

/* Mac OS runs one process per program file: a launch of a program that runs
   gives that process. So a tool that runs already is launched from a copy,
   in the Temporary Items folder (which the Mac empties when it starts), or
   beside the tool when that volume is locked. A copy that is there and not
   running is used again. Changes *spec to the copy, or gives SPAWN_MORE when
   the copy takes longer: the start is to be asked for again (route.c). */
static int free_copy(FSSpec *spec) {
  ProcessSerialNumber psn;
  CInfoPBRec pb;
  FInfo info;
  FSSpec to;
  Str255 name;
  unsigned long tag;
  int place, n, more;
  OSErr err;
  if (copying.buf) {
    if ((more = copy_more()) > 0)
      return SPAWN_MORE;
    if (more < 0) {
      bad_places |= 1 << copying.place;
      bad_why = (OSErr)more;
    }
  }
  memcpy(name, spec->name, sizeof spec->name);
  memset(&pb, 0, sizeof pb);
  pb.hFileInfo.ioNamePtr = name;
  pb.hFileInfo.ioVRefNum = spec->vRefNum;
  pb.hFileInfo.ioDirID = spec->parID;
  err = PBGetCatInfoSync(&pb);
  if (err == noErr)
    err = HGetFInfo(spec->vRefNum, spec->parID, spec->name, &info);
  if (err != noErr)
    return __mac_errno(err);
  /* the file and its version, in the copy's name */
  tag = (pb.hFileInfo.ioFlMdDat ^ (unsigned long)pb.hFileInfo.ioFlLgLen << 7 ^
         (unsigned long)pb.hFileInfo.ioFlRLgLen << 3) +
        (unsigned long)pb.hFileInfo.ioDirID * 31;
  for (place = 0; place < 2; place++) {
    static const char hex[] = "0123456789abcdef";
    if (bad_places >> place & 1)
      continue;
    if (place) {
      to.vRefNum = spec->vRefNum;
      to.parID = spec->parID;
    } else if (FindFolder(kOnSystemDisk, 'temp', true, &to.vRefNum, &to.parID) != noErr) {
      continue;
    }
    for (n = 1; n <= SH_PROCS; n++) {
      int k = spec->name[0] > 18 ? 18 : spec->name[0], i;
      memcpy(to.name + 1, spec->name + 1, (size_t)k);
      to.name[++k] = ' ';
      for (i = 28; i >= 0; i -= 4)
        to.name[++k] = (unsigned char)hex[tag >> i & 15];
      to.name[++k] = '.';
      to.name[++k] = (unsigned char)(n > 9 ? 'a' + n - 10 : '0' + n);
      to.name[0] = (unsigned char)k;
      if (running(&to, &psn))
        continue;
      err = HGetFInfo(to.vRefNum, to.parID, to.name, &info);
      if (err == noErr && info.fdType != 'temp') {
        *spec = to;
        bad_places = 0;
        bad_why = noErr;
        return 0;
      }
      if (err == noErr && HDelete(to.vRefNum, to.parID, to.name) != noErr)
        continue;               /* another program is making this one */
      err = HGetFInfo(spec->vRefNum, spec->parID, spec->name, &info);
      if (err == noErr)
        err = copy_start(spec, &to, &info, place);
      if (err == dupFNErr)
        continue;
      if (err == noErr)
        return SPAWN_MORE;
      bad_why = err;
      break;                    /* this volume is locked or full */
    }
  }
  err = bad_why;
  bad_places = 0;
  bad_why = noErr;
  if (err == dskFulErr)
    return ENOSPC;
  return EAGAIN;
}

/* Tells if the running process psn has this library (a tool). */
static int attached(const ProcessSerialNumber *psn) {
  struct sh_table *t = __mac_sh_table(0);
  int i;
  for (i = 0; t && i < SH_PROCS; i++)
    if (t->procs[i].state && t->procs[i].pid == psn->lowLongOfPSN &&
        (t->procs[i].state == SH_ATTACHED || t->procs[i].parent == __mac_pid))
      return 1;
  return 0;
}

/* ---- posix_spawn ---- */

static void free_proc(struct sh_proc *p) {
  int i;
  for (i = 0; i < p->nobjs; i++)
    __mac_sh_release(&p->objs[i]);
  p->nobjs = 0;
  p->pid = 0;
  p->state = 0;                 /* the strings' block is used again */
}

static struct sh_proc *new_proc(struct sh_table *t) {
  int i, turn;
  for (turn = 0; turn < 2; turn++)
    for (i = 0; i < SH_PROCS; i++) {
      struct sh_proc *p = &t->procs[i];
      /* The second time also those that nobody will wait for any more. */
      if (turn && p->state && p->pid && __mac_sh_gone(0, p->parent) && __mac_sh_gone(p->pid_high, p->pid))
        free_proc(p);
      if (!p->state) {
        p->state = SH_LAUNCHED;
        p->pid = 0;
        p->parent = __mac_pid;
        p->status = p->sig = p->shown = p->launching = 0;
        p->nobjs = 0;
        memset(p->fds, -1, sizeof p->fds);
        return p;
      }
    }
  return NULL;
}

static int strings_in(struct sh_proc *p, char *const argv[], char *const envp[], const char *path) {
  char *none[2];
  size_t n = 0;
  char *s;
  int i;
  /* Where "/usr" and "/home" are (root.c) is no setting of the caller's:
     a program that gives the new one an environment of its own means the
     same files. */
  static const char root[] = "UNIX_ROOT=";
  const char *own = getenv("UNIX_ROOT");
  none[0] = (char *)path;
  none[1] = NULL;
  if (!argv || !argv[0])
    argv = none;
  if (!envp)
    envp = environ;
  for (i = 0; argv[i]; i++)
    n += strlen(argv[i]) + 1;
  p->argc = i;
  for (i = 0; envp && envp[i]; i++) {
    n += strlen(envp[i]) + 1;
    if (strncmp(envp[i], root, sizeof root - 1) == 0)
      own = NULL;
  }
  p->envc = i;
  if (own) {
    n += sizeof root + strlen(own);
    p->envc++;
  }
  if (!p->strings || (unsigned long)GetPtrSize((Ptr)p->strings) < n) {
    if (p->strings)
      DisposePtr((Ptr)p->strings);
    p->strings = NewPtrSys((Size)((n + 4095) & ~4095UL));
    if (!p->strings)
      return ENOMEM;
  }
  p->strings_size = n;
  s = p->strings;
  for (i = 0; argv[i]; i++, s += strlen(s) + 1)
    strcpy(s, argv[i]);
  if (own) {
    strcpy(s, root);
    strcat(s, own);
    s += strlen(s) + 1;
  }
  for (i = 0; envp && envp[i]; i++, s += strlen(s) + 1)
    strcpy(s, envp[i]);
  return 0;
}

static int copies;

void mac_spawn_copies(int on) {
  copies = on;
}

/* ---- scripts ---- */

static int spawn(pid_t *pid, const char *path, const struct __posix_spawn_file_actions *a,
                 char *const argv[], char *const envp[], int depth);
static int spawn_in_path(pid_t *pid, const char *file, const struct __posix_spawn_file_actions *a,
                         char *const argv[], char *const envp[], int depth);

/* The first line of the script at path, without the "#!" and the blanks at
   its ends. Gives 0, or ENOEXEC when it is no script. */
static int script_line(const char *path, char *line, size_t size) {
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  ssize_t n;
  char *end;
  if (fd < 0)
    return errno;
  n = read(fd, line, size - 1);
  close(fd);
  if (n < 3 || line[0] != '#' || line[1] != '!')
    return ENOEXEC;
  line[n] = 0;
  end = line + strcspn(line, "\r\n"); /* a line of the Mac's editors ends with CR */
  if (!*end && (size_t)n == size - 1)
    return ENOEXEC;             /* too long: not the half of it */
  while (end > line + 2 && (end[-1] == ' ' || end[-1] == '\t'))
    end--;
  *end = 0;
  n = 2 + (ssize_t)strspn(line + 2, " \t");
  memmove(line, line + n, strlen(line + n) + 1);
  return *line ? 0 : ENOEXEC;
}

/* Starts the program that a script names in its first line, as Unix does:
   "#!PROGRAM WORDS" runs PROGRAM with WORDS (one argument), the script's
   path and the script's arguments. "#!/usr/bin/env NAME" is NAME in PATH,
   without a start of env. */
static int spawn_script(pid_t *pid, const char *path, const struct __posix_spawn_file_actions *a,
                        char *const argv[], char *const envp[], int depth) {
  char line[256], *arg, **args, *whole = NULL;
  int e = script_line(path, line, sizeof line), i, n = 0;
  if (e)
    return e;
  if (depth == 4)
    return ELOOP;
  arg = line + strcspn(line, " \t");
  if (*arg)
    for (*arg++ = 0; *arg == ' ' || *arg == '\t'; arg++)
      ;
  for (i = 0; path[0] != '/' && a && i < a->count; i++)
    if (a->list[i].kind == ACT_CHDIR) { /* the path is from this program's folder */
      if (!(whole = realpath(path, NULL)))
        return errno;
      path = whole;
      break;
    }
  while (argv && argv[n])
    n++;
  args = malloc((size_t)(n + 4) * sizeof *args);
  if (!args) {
    free(whole);
    return ENOMEM;
  }
  n = 0;
  if (*arg && (!strcmp(line, "/usr/bin/env") || !strcmp(line, "/bin/env")) && !strpbrk(arg, "= \t") &&
      arg[0] != '-') {
    args[n++] = arg;
  } else {
    args[n++] = line;
    if (*arg)
      args[n++] = arg;
  }
  args[n++] = (char *)path;
  for (i = 1; argv && argv[0] && argv[i]; i++)
    args[n++] = argv[i];
  args[n] = NULL;
  e = args[0] == arg ? spawn_in_path(pid, arg, a, args, envp, depth + 1)
                     : spawn(pid, line, a, args, envp, depth + 1);
  free(args);
  free(whole);
  return e;
}

static int spawn(pid_t *pid, const char *path, const struct __posix_spawn_file_actions *a,
                 char *const argv[], char *const envp[], int depth) {
  struct sh_table *t = __mac_sh_table(1);
  struct sh_proc *p;
  ProcessSerialNumber psn;
  FSSpec spec, app;
  unsigned short fflags;
  int map[MAC_NFD], opened[SH_FDS], nopened = 0, i, j, e, at_root;
  short vref;
  long dir;
  if (!t)
    return __mac_has_processes() ? ENOMEM : ENOSYS;
  e = find_app(path, &spec, &fflags);
  if (e == ENOEXEC)
    return spawn_script(pid, path, a, argv, envp, depth);
  if (e)
    return e;
  __mac_need_quickdraw();
  app = spec;
  if (running(&spec, &psn)) {
    /* another copy of a tool; a program with windows stays one */
    if (!copies && !(size_flags(&spec) & modeOnlyBackground) && !attached(&psn))
      return EBUSY;
    if ((e = free_copy(&spec)) != 0)
      return e;
  }
  if (!(p = new_proc(t)))
    return EAGAIN;
  if (__mac_user_give((int)(p - t->procs)) < 0) {
    p->state = 0;
    return ENOMEM;
  }
  __mac_folder_now(&vref, &dir);
  at_root = __mac_at_root;
  if ((e = strings_in(p, argv, envp, path)) != 0)
    goto out;
  p->app = app;

  /* The child's descriptors: which of this program's each one is. The child
     gets those below SH_FDS; one above it can be copied to one below. */
  for (i = 0; i < MAC_NFD; i++)
    map[i] = __mac_fd_cloexec(i) == 0 ? i : -1;
  for (i = 0; a && i < a->count; i++) {
    struct action *x = &a->list[i];
    if (x->kind != ACT_CHDIR && (x->fd >= MAC_NFD || (x->kind == ACT_OPEN && x->fd >= SH_FDS) || x->to >= SH_FDS)) {
      e = EBADF;
      break;
    }
    if (x->kind == ACT_OPEN) {
      int fd = open(x->path, x->flags & ~O_CLOEXEC, x->mode);
      if (fd < 0) {
        e = errno;
        break;
      }
      opened[nopened++] = fd;
      if (fd != x->fd && map[fd] < 0)
        map[fd] = -1;           /* only under the number asked for */
      map[x->fd] = fd;
      if (nopened == SH_FDS) {
        e = EMFILE;
        break;
      }
    } else if (x->kind == ACT_DUP2) {
      if (map[x->fd] < 0 && x->fd == x->to && __mac_fd_cloexec(x->fd) == 1)
        map[x->fd] = x->fd;     /* clears close-on-exec */
      else if (map[x->fd] < 0 && __mac_fd_cloexec(x->fd) == 1)
        map[x->to] = x->fd;     /* it is open here until the program starts */
      else if (map[x->fd] < 0)
        e = EBADF;
      else
        map[x->to] = map[x->fd];
      if (e)
        break;
    } else if (x->kind == ACT_CLOSE) {
      map[x->fd] = -1;
    } else if (chdir(x->path) < 0) {
      e = errno;
      break;
    }
  }
  __mac_folder_now(&p->vref, &p->dir);
  if (__mac_at_root)
    p->dir = ROOT_ID(__mac_at_root);

  for (i = 0; !e && i < SH_FDS; i++) {
    struct sh_obj *o = &p->objs[p->nobjs];
    int pair;
    if (map[i] < 0 && i >= 3)
      continue;
    pair = map[i] >= 0 && __mac_fd_export_pair(map[i], NULL, NULL) == 0;
    for (j = pair && i != 2 ? i : pair; j < i; j++) /* of a pair only 1 and 2 are the same */
      if (map[i] >= 0 && map[j] >= 0 && p->fds[j] >= 0 && __mac_fd_same(map[i], map[j]))
        break;
    if (j < i) {
      p->fds[i] = p->fds[j];
      continue;
    }
    if (p->nobjs + (pair && i >= 3) >= SH_OBJS) {
      e = EMFILE;
      break;
    }
    if (pair && i >= 3) {
      if ((e = __mac_fd_export_pair(map[i], o, o + 1)) != 0)
        break;
      o[0].flags = o[1].flags = SH_SOCKET_FLAGS(i, (o->flags & O_NONBLOCK) != 0);
      p->nobjs += 2;
      continue;
    }
    if (pair) {
      if ((e = __mac_fd_export_pair(map[i], i ? NULL : o, i ? o : NULL)) != 0)
        break;
    } else if (map[i] < 0) {           /* a closed standard descriptor */
      memset(o, 0, sizeof *o);
      o->kind = SH_NULL;
      o->flags = O_RDWR;
    } else {
      e = __mac_fd_export(map[i], o);
      if (e == ENOTSUP && i >= 3) {
        e = 0;                  /* a socket or a folder: the child has it not */
        continue;
      }
      if (e)
        break;
      if (o->kind == SH_CONSOLE && !o->p && !(o->p = console_for_child())) {
        e = ENOMEM;
        break;
      }
    }
    p->fds[i] = (signed char)p->nobjs++;
  }

  if (!e) {
    p->launching = 1;
    e = launch(&spec, fflags, kLaunchDontSwitch, NULL, &psn);
    p->launching = 0;
  }
  if (!e) {
    p->pid_high = psn.highLongOfPSN;
    p->pid = psn.lowLongOfPSN;
    __mac_children = serve;
    __mac_children_stop = stop_children;
    __mac_children_end = end_children;
    if (pid)
      *pid = (pid_t)p->pid;
  }
out:
  while (nopened)
    close(opened[--nopened]);
  if (HSetVol(NULL, vref, dir) == noErr)
    __mac_cwd_set(vref, dir);
  __mac_at_root = at_root;
  if (e)
    free_proc(p);
  return e;
}

/* Asks again as long as the program is being copied. On PowerPC route.c does
   that, which knows the tasks; on 68k there is no route.c. */
#if defined(__m68k__)
#define UNTIL_COPIED(e, call)                                                  \
  while (((e) = (call)) == SPAWN_MORE)                                         \
  __mac_wait()
#else
#define UNTIL_COPIED(e, call) (e) = (call)
#endif

int posix_spawn(pid_t *restrict pid, const char *restrict path, const posix_spawn_file_actions_t *a,
                const posix_spawnattr_t *restrict attr, char *const argv[restrict],
                char *const envp[restrict]) {
  int was = errno, e;
  (void)attr;
  UNTIL_COPIED(e, spawn(pid, path, a ? *a : NULL, argv, envp, 0));
  errno = was;
  return e;
}

/* As posix_spawn, with the folders of PATH ("/Disk/Folder:/Disk/Other") for
   a name without a "/". */
static int spawn_in_path(pid_t *pid, const char *file, const struct __posix_spawn_file_actions *a,
                         char *const argv[], char *const envp[], int depth) {
  const char *p = getenv("PATH");
  int e = ENOENT;
  if (strchr(file, '/') || !p || !*p)
    return spawn(pid, file, a, argv, envp, depth);
  for (;;) {
    size_t n = strcspn(p, ":");
    char *full = malloc(n + strlen(file) + 2);
    int r;
    if (!full)
      return ENOMEM;
    memcpy(full, p, n);
    if (n)
      full[n++] = '/';
    strcpy(full + n, file);
    r = spawn(pid, full, a, argv, envp, depth);
    free(full);
    if (r != ENOENT && r != ENOTDIR && r != EACCES)
      return r;
    if (r == EACCES)
      e = r;
    p += strcspn(p, ":");
    if (!*p++)
      return e;
  }
}

int posix_spawnp(pid_t *restrict pid, const char *restrict file, const posix_spawn_file_actions_t *a,
                 const posix_spawnattr_t *restrict attr, char *const argv[restrict],
                 char *const envp[restrict]) {
  int was = errno, e;
  (void)attr;
  UNTIL_COPIED(e, spawn_in_path(pid, file, a ? *a : NULL, argv, envp, 0));
  errno = was;
  return e;
}

/* ---- the end of a child ---- */

/* A program that died with a lock of the shared table: takes the lock. */
static void break_lock(volatile long *lk) {
  unsigned long until = TickCount() + 60;
  while (*lk && TickCount() < until)
    __mac_wait();
  *lk = 0;
}

pid_t waitpid(pid_t pid, int *status, int options) {
  struct sh_table *t = __mac_sh_table(0);
  int turns = 0;
  pid_t of_fork = __mac_fork_wait ? __mac_fork_wait(pid, status) : 0;
  if (of_fork)
    return of_fork;
  for (;;) {
    int i, k, some = 0;
    for (i = 0; t && i < SH_PROCS; i++) {
      struct sh_proc *p = &t->procs[i];
      pid_t it = (pid_t)p->pid;
      long state;
      if (!p->state || !p->pid || p->parent != __mac_pid || (pid > 0 && it != pid))
        continue;
      some++;
      if (!__mac_sh_gone(p->pid_high, p->pid))
        continue;
      state = p->state;
      if (state != SH_EXITED)   /* it ended without the library's exit */
        for (k = 0; k < p->nobjs; k++) {
          if (p->objs[k].kind == SH_FILE)
            break_lock(&((struct sh_file *)p->objs[k].p)->lk);
          else if (p->objs[k].kind == SH_PIPE_R || p->objs[k].kind == SH_PIPE_W)
            break_lock(&((struct sh_pipe *)p->objs[k].p)->lk);
        }
      if (my_con)
        show(~0UL);
      if (status)
        *status = state == SH_EXITED ? (int)p->status
                  : state == SH_ATTACHED || (size_flags(&p->app) & modeOnlyBackground) ? SIGKILL
                                                                                       : 0;
      free_proc(p);
      if (my_con && some == 1 && pid <= 0) {
        my_con->want = 0;
        __mac_con_want = 0;
      }
      return it;
    }
    if (!some) {
      errno = ECHILD;
      return -1;
    }
    if (options & WNOHANG) {
      /* a loop that asks again and again lets the child run, and the console
         window gets its events */
      if (__mac_console_idle && __mac_on_main())
        __mac_idle();
      else
        __mac_wait();
      return 0;
    }
    if (turns++ && __mac_on_main())
      __mac_idle();
    else
      __mac_wait_woken();
    if (__mac_thread_signal())
      return -1;                /* EINTR */
  }
}

volatile int __mac_fork_ended;

void __mac_fork_end(void) {
  __mac_fork_ended = 1;
  if (!__mac_children)
    __mac_children = serve;
}

static struct sh_proc *child(pid_t pid) {
  struct sh_table *t = __mac_sh_table(0);
  int i;
  for (i = 0; t && pid > 0 && i < SH_PROCS; i++)
    if (t->procs[i].state && t->procs[i].pid == (unsigned long)pid)
      return &t->procs[i];
  return NULL;
}

/* Sends a program without this library a Quit event. */
static int send_quit(ProcessSerialNumber *psn) {
  AEDesc to, ev, reply;
  OSErr err = AECreateDesc(typeProcessSerialNumber, psn, sizeof *psn, &to);
  if (err != noErr)
    return ENOMEM;
  err = AECreateAppleEvent(kCoreEventClass, kAEQuitApplication, &to, kAutoGenerateReturnID,
                           kAnyTransactionID, &ev);
  AEDisposeDesc(&to);
  if (err != noErr)
    return ENOMEM;
  err = AESend(&ev, &reply, kAENoReply, 0, 0, NULL, NULL);
  AEDisposeDesc(&ev);
  return err == noErr ? 0 : EPERM;
}

/* A signal for this program (raise), or for a program that posix_spawn
   started: it takes it at its next wait in the library, or, when its main
   runs in an MP task, at once. SIGTERM and SIGKILL quit any other program. */
int kill(pid_t pid, int sig) {
  struct sh_proc *p;
  ProcessSerialNumber psn = {0, 0};
  int e;
  if (sig < 0 || sig > 63) {
    errno = EINVAL;
    return -1;
  }
  if (pid == getpid() || pid == 1 || pid == 0)
    return sig ? raise(sig) : 0;
  psn.lowLongOfPSN = (unsigned long)pid;
  if (pid < 0 || __mac_sh_gone(0, (unsigned long)pid)) {
    if (child(pid) && !sig)
      return 0;                 /* ended, and not waited for */
    errno = ESRCH;
    return -1;
  }
  if (!__mac_user_may_signal(pid)) {
    errno = EPERM;
    return -1;
  }
  if (!sig)
    return 0;
  if ((p = child(pid)) && p->state != SH_LAUNCHED) {
    p->sig = sig;
    WakeUpProcess(&psn);
    return 0;
  }
  if (sig != SIGTERM && sig != SIGKILL && sig != SIGINT && sig != SIGHUP)
    return 0;
  if ((e = send_quit(&psn)) != 0) {
    errno = e;
    return -1;
  }
  return 0;
}

/* ---- macspawn.h ---- */

int mac_spawn_kind(pid_t pid, int ms) {
  struct sh_proc *p = child(pid);
  unsigned long start = TickCount(), quiet = 0;
  if (!p || p->parent != __mac_pid) {
    errno = ECHILD;
    return -1;
  }
  for (;;) {
    ProcessSerialNumber psn;
    ProcessInfoRec info;
    if (p->state == SH_ATTACHED)
      return MAC_SPAWN_TOOL;
    psn.highLongOfPSN = p->pid_high;
    psn.lowLongOfPSN = p->pid;
    memset(&info, 0, sizeof info);
    info.processInfoLength = sizeof info;
    if (p->state == SH_EXITED || GetProcessInformation(&psn, &info) != noErr)
      return MAC_SPAWN_ENDED;
    /* This library takes its entry before the program's first event call,
       so a program that has run and let this one run again does not have it. */
    if (info.processActiveTime && !quiet)
      quiet = TickCount();
    if (quiet && TickCount() - quiet >= 6)
      return MAC_SPAWN_APP;
    if ((TickCount() - start) * 50 / 3 >= (unsigned long)ms)
      return MAC_SPAWN_STARTING;
    if (__mac_on_main())
      __mac_idle();
    else
      __mac_wait();
  }
}

int mac_is_tool(const char *path) {
  FSSpec spec;
  unsigned short flags;
  char line[256];
  int e = find_app(path, &spec, &flags);
  if (e == ENOEXEC && script_line(path, line, sizeof line) == 0)
    return 1;                   /* a script: its shell is one */
  if (e) {
    errno = e;
    return -1;
  }
  return (size_flags(&spec) & modeOnlyBackground) != 0;
}

int mac_spawn_forget(pid_t pid, int front) {
  struct sh_proc *p = child(pid);
  ProcessSerialNumber psn;
  if (!p || p->parent != __mac_pid) {
    errno = ECHILD;
    return -1;
  }
  psn.highLongOfPSN = p->pid_high;
  psn.lowLongOfPSN = p->pid;
  if (p->state == SH_LAUNCHED)
    free_proc(p);               /* it never takes its descriptors */
  else
    p->parent = 0;
  if (front)
    SetFrontProcess(&psn);
  return 0;
}

/* An Open Documents event for psn. The documents go in as aliases, which
   every program and the Finder take. */
static int open_event(ProcessSerialNumber *psn, char *const docs[], AEDesc *ev) {
  AEDesc to, list;
  OSErr err;
  int i, e = 0;
  if (AECreateList(NULL, 0, false, &list) != noErr)
    return ENOMEM;
  for (i = 0; !e && docs[i]; i++) {
    CInfoPBRec pb;
    FSSpec spec;
    AliasHandle al;
    err = spec_of(docs[i], &pb, &spec);
    if (err != noErr) {
      e = __mac_errno(err);
    } else if (NewAlias(NULL, &spec, &al) != noErr) {
      e = ENOMEM;
    } else {
      HLock((Handle)al);
      if (AEPutPtr(&list, 0, 'alis', *al, GetHandleSize((Handle)al)) != noErr)
        e = ENOMEM;
      DisposeHandle((Handle)al);
    }
  }
  if (!e) {
    err = AECreateDesc(typeProcessSerialNumber, psn, sizeof *psn, &to);
    if (err == noErr) {
      err = AECreateAppleEvent(kCoreEventClass, kAEOpenDocuments, &to, kAutoGenerateReturnID,
                               kAnyTransactionID, ev);
      AEDisposeDesc(&to);
    }
    if (err == noErr && (err = AEPutParamDesc(ev, keyDirectObject, &list)) != noErr)
      AEDisposeDesc(ev);
    if (err != noErr)
      e = ENOMEM;
  }
  AEDisposeDesc(&list);
  return e;
}

static int send_open(ProcessSerialNumber *psn, char *const docs[]) {
  AEDesc ev, reply;
  int e = open_event(psn, docs, &ev);
  if (e)
    return e;
  if (AESend(&ev, &reply, kAENoReply | 0x10 /* kAECanInteract */, 0, 0, NULL, NULL) != noErr)
    e = EIO;
  AEDisposeDesc(&ev);
  return e;
}

int mac_open(const char *app, char *const docs[]) {
  static char *none[1];
  char *rest[2];
  FSSpec spec;
  unsigned short flags;
  ProcessSerialNumber psn;
  int e;
  if (__mac_session[0])
    return EPERM;               /* they run for who is at the Mac (users.c) */
  __mac_need_quickdraw();
  if (!docs)
    docs = none;
  if (!app) {
    ProcessInfoRec info;
    int folder;
    for (; docs[0]; docs++) {
      e = find_app(docs[0], &spec, &flags);
      if (e == 0) {             /* a program itself */
        e = mac_open(docs[0], NULL);
        if (e)
          return e;
        continue;
      }
      if (e != ENOEXEC && e != EACCES)
        return e;
      /* a document or a folder: the Finder opens it, and knows with what */
      psn.highLongOfPSN = 0;
      psn.lowLongOfPSN = kNoProcess;
      for (;;) {
        if (GetNextProcess(&psn) != noErr)
          return ESRCH;
        memset(&info, 0, sizeof info);
        info.processInfoLength = sizeof info;
        if (GetProcessInformation(&psn, &info) == noErr && info.processSignature == 'MACS' &&
            info.processType == 'FNDR')
          break;
      }
      rest[0] = docs[0];
      rest[1] = NULL;
      folder = e == EACCES;
      if ((e = send_open(&psn, rest)) != 0)
        return e;
      if (folder)               /* a document's program comes to the front itself */
        SetFrontProcess(&psn);
    }
    return 0;
  }
  if ((e = find_app(app, &spec, &flags)) != 0)
    return e;
  if (running(&spec, &psn)) {
    if (docs[0] && (e = send_open(&psn, docs)) != 0)
      return e;
    SetFrontProcess(&psn);
    return 0;
  }
  if (docs[0]) {
    AEDesc ev, params;
    psn.highLongOfPSN = 0;
    psn.lowLongOfPSN = kCurrentProcess; /* the launch puts in the new one */
    if ((e = open_event(&psn, docs, &ev)) != 0)
      return e;
    if (AECoerceDesc(&ev, 'appa' /* typeAppParameters */, &params) != noErr) {
      AEDisposeDesc(&ev);
      return ENOMEM;
    }
    AEDisposeDesc(&ev);
    HLock((Handle)params.dataHandle);
    e = launch(&spec, flags, kLaunchNoFileFlags, *(Handle)params.dataHandle, &psn);
    AEDisposeDesc(&params);
    return e;
  }
  return launch(&spec, flags, kLaunchNoFileFlags, NULL, &psn);
}
