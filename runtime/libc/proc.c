/* A program that another program started (proc.h has the design): its
 * arguments, environment, current folder and descriptors come from its
 * parent, and its exit status goes there. Every PowerPC program has this
 * file. A program that the Finder started has no parent entry, and nothing
 * here changes for it.
 *
 * A command-line tool should run its main in a Multiprocessing Services
 * task: it then runs preemptively, beside the program that started it, the
 * other tools of a pipeline and the rest of the Mac, and a signal ends it
 * even while it computes. The linker asks for it (MAC_STACK_MAIN_TASK in
 * __mac_stack_config) when the program's own code does not call the Toolbox:
 * the task's stack is then as big as the main thread's, and main runs on the
 * main thread when there is no memory for it. A program asks for it with
 *
 *     const unsigned long __mac_main_task_stack = 1024 * 1024;
 *
 * the size of main's stack, which comes from the application heap as every
 * thread's does. main is then on a thread that must not call the Toolbox;
 * C library calls work on every thread (mp.h). Link such a program with
 * --background-only: it has no windows and no menu bar.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <AppleEvents.h>
#include <Events.h>
#include <Files.h>
#include <Gestalt.h>
#include <MacMemory.h>
#include <Processes.h>
#include <Quickdraw.h>
#include <Windows.h>
#include <macstack.h>
#include "macos.h"
#include "mp.h"
#include "proc.h"

extern const unsigned long __mac_main_task_stack;
extern char **environ;
extern unsigned long (*__mac_memory_reclaim)(unsigned long n); /* pool.c */

#if defined(__m68k__)
/* NewGestaltValue is new in System 7.5. NewGestalt is as old as Gestalt, but
   wants a function that stays when this program has ended: this one, in the
   system heap. BlockMove (not BlockMoveData) empties the instruction cache. */
static OSErr new_gestalt_value(OSType selector, long value) {
  unsigned short code[] = {0x206F, 4,           /* movea.l 4(sp),a0: where the response goes */
                           0x20BC, 0, 0,        /* move.l #value,(a0) */
                           0x205F,              /* movea.l (sp)+,a0: the caller */
                           0x504F,              /* addq.w #8,sp */
                           0x4257,              /* clr.w (sp): noErr */
                           0x4ED0};             /* jmp (a0) */
  Ptr p;
  OSErr err;
  if (!TrapAvailable(_Gestalt))
    return __mac_unimpErr;
  if (!(p = NewPtrSys(sizeof code)))
    return memFullErr;
  code[3] = (unsigned short)((unsigned long)value >> 16);
  code[4] = (unsigned short)value;
  BlockMove(code, p, sizeof code);
  err = NewGestalt(selector, (SelectorFunctionUPP)p);
  if (err != noErr)
    DisposePtr(p);
  return err;
}
#else
/* From InterfaceLib of System 7.5: weak, so that programs still start on
   the PowerPC Systems before it. */
extern pascal OSErr new_gestalt_value(OSType selector, long value)
    __asm__("__imp_NewGestaltValue") __attribute__((__weak__));
#endif

/* System 7's Process Manager. Every PowerPC Mac has it. */
int __mac_has_processes(void) {
#if defined(__m68k__)
  static signed char known;
  long attr;
  if (!known)
    known = __mac_gestalt(gestaltOSAttr, &attr) == noErr && (attr & 8 /* the Process Manager */) ? 1 : -1;
  return known > 0;
#else
  return 1;
#endif
}

#if defined(__m68k__)
#define CAN_ADD_GESTALT 1
#else
#define CAN_ADD_GESTALT new_gestalt_value /* a weak import */
#endif

struct sh_proc *__mac_me;
unsigned long __mac_pid = 1;
void (*__mac_children)(void);
void (*__mac_children_stop)(void);
void (*__mac_children_end)(void);
int (*__mac_console_idle)(int want);
volatile int __mac_con_want;

/* ---- the use of the shared locks ---- */

static volatile long in_shared;
static volatile int closing;

void __mac_sh_enter(void) {
  __atomic_add_fetch(&in_shared, 1, __ATOMIC_ACQ_REL);
  if (closing && __mac_mp_on_task()) {
    __mac_sh_leave();
    for (;;)
      __mac_mp_nap(1000);       /* until the program is gone */
  }
}

void __mac_sh_leave(void) {
  __atomic_sub_fetch(&in_shared, 1, __ATOMIC_ACQ_REL);
}

struct sh_table *__mac_sh_table(int make) {
  static struct sh_table *table;
  long v;
  if (table)
    return table;
  if (!__mac_has_processes())
    return NULL;
  if (__mac_gestalt(SH_SELECTOR, &v) == noErr && v) {
    if (((struct sh_table *)v)->magic == SH_MAGIC)
      table = (struct sh_table *)v;
    return table;
  }
  if (!make || !CAN_ADD_GESTALT)
    return NULL;
  table = (struct sh_table *)NewPtrSysClear(sizeof *table);
  if (!table)
    return NULL;
  table->magic = SH_MAGIC;
  if (new_gestalt_value(SH_SELECTOR, (long)table) != noErr) {
    DisposePtr((Ptr)table);
    table = NULL;
  }
  return table;
}

extern OSType _fcreator; /* fd.c */
static struct sh_ptys *ptys;
const struct __mac_fd_ops *__mac_pty_ops;
void (*__mac_pty_resized)(struct sh_pty *p);

OSErr __mac_gestalt_new(OSType selector, long value) {
  return CAN_ADD_GESTALT ? new_gestalt_value(selector, value) : __mac_unimpErr;
}

struct sh_ptys *__mac_sh_ptys(int make) {
  struct sh_ptys *t;
  long v;
  if (ptys)
    return ptys;
  if (__mac_gestalt(SH_PTY_SELECTOR, &v) == noErr && v) {
    if (((struct sh_ptys *)v)->magic == SH_PTY_MAGIC)
      ptys = (struct sh_ptys *)v;
    return ptys;
  }
  if (!make || !CAN_ADD_GESTALT || !(t = (struct sh_ptys *)NewPtrSysClear(sizeof *t)))
    return NULL;
  t->magic = SH_PTY_MAGIC;
  if (new_gestalt_value(SH_PTY_SELECTOR, (long)t) != noErr) {
    DisposePtr((Ptr)t);
    return NULL;
  }
  return ptys = t;
}

struct sh_pty *__mac_pty_of(struct sh_con *c) {
  int i;
  for (i = 0; ptys && i < SH_CONS; i++)
    if (ptys->p[i].con == c)
      return &ptys->p[i];
  return NULL;
}

void __mac_pty_drop(struct sh_pty *p) {
  if (!p->master && p->slaves <= 0)
    p->con = NULL;
}

pid_t __mac_fork_pid;
pid_t (*__mac_fork_wait)(pid_t pid, int *status);

pid_t getpid(void) {
  return __mac_fork_pid ? __mac_fork_pid : (pid_t)__mac_pid;
}

/* ---- the console of a child ---- */

static long rcon_read(void *obj, void *buf, size_t n, int nonblock) {
  struct sh_con *c = obj;
  struct sh_pty *p = __mac_pty_of(c);
  unsigned long start = TickCount();
  int turns = 0;
  long got;
  if (n == 0)
    return 0;
  for (;;) {
    got = __mac_ring_read(c->in, buf, n);
    if (got)
      return got;
    if (__atomic_exchange_n(&c->eof, 0, __ATOMIC_ACQ_REL) || !c->owner)
      return 0;
    if (nonblock) {
      errno = EAGAIN;
      return -1;
    }
    if (__mac_winched())
      return -1;
    /* A terminal set to give what there is: after VTIME tenths of a second. */
    if (p && !(p->t.c_lflag & ICANON) && !p->t.c_cc[VMIN] && TickCount() - start >= 6UL * p->t.c_cc[VTIME])
      return 0;
    if (!c->want) {
      c->want = 1;
      __mac_changed();
    }
    __mac_ring_pause(&turns);
    if (__mac_canceled() || __mac_thread_signal())
      return -1;
  }
}

static long rcon_write(void *obj, const void *buf, size_t n, int nonblock) {
  struct sh_con *c = obj;
  size_t done = 0;
  int turns = 0;
  while (done < n) {
    long k;
    if (!c->owner) {
      errno = EIO;
      return done ? (long)done : -1;
    }
    k = __mac_ring_write(c->out, (const char *)buf + done, n - done);
    done += (size_t)k;
    if (done == n)
      break;
    if (nonblock) {
      if (done)
        break;
      errno = EAGAIN;
      return -1;
    }
    if (k)
      turns = 0;
    __mac_ring_pause(&turns);
    if (__mac_canceled() || __mac_thread_signal())
      return done ? (long)done : -1;
  }
  return (long)done;
}

static short rcon_ready(void *obj) {
  struct sh_con *c = obj;
  /* On a terminal a poll asks for the line that a read would get. */
  if (!c->want && !c->in->len && !c->eof && __mac_pty_of(c)) {
    c->want = 1;
    __mac_changed();
  }
  return (c->in->len || c->eof ? POLLIN : 0) | (c->out->len < c->out->size ? POLLOUT : 0) |
         (c->owner ? 0 : POLLHUP);
}

static int rcon_close(void *obj) {
  struct sh_pty *p = __mac_pty_of(obj);
  if (p && p->owner == __mac_pid && p->slaves > 0) { /* the slave side of openpty */
    p->slaves--;
    __mac_pty_drop(p);
  }
  return 0;
}

static long rcon_nread(void *obj) {
  return (long)((struct sh_con *)obj)->in->len;
}

static int rcon_direct(void *obj) {
  (void)obj;
  return 1;
}

const struct __mac_fd_ops __mac_rcon_ops = {rcon_read,  rcon_write,  rcon_ready, rcon_close, rcon_nread,
                                            S_IFCHR, rcon_direct, NULL,       NULL,       NULL};

/* ---- the start ---- */

static void note_windows(void);

/* This program's entry. The parent writes the serial number in it when the
   launch call comes back; if this program should run before that, the
   entry without a number of the program that launched it is the one. */
static struct sh_proc *find_me(struct sh_table *t, const ProcessSerialNumber *psn) {
  ProcessInfoRec info;
  int i;
  for (i = 0; i < SH_PROCS; i++)
    if (t->procs[i].state == SH_LAUNCHED && t->procs[i].pid == psn->lowLongOfPSN &&
        t->procs[i].pid_high == (unsigned long)psn->highLongOfPSN)
      return &t->procs[i];
  memset(&info, 0, sizeof info);
  info.processInfoLength = sizeof info;
  if (GetProcessInformation((ProcessSerialNumber *)psn, &info) != noErr)
    return NULL;
  for (i = 0; i < SH_PROCS; i++)
    if (t->procs[i].state == SH_LAUNCHED && !t->procs[i].pid && t->procs[i].launching &&
        t->procs[i].parent == info.processLauncher.lowLongOfPSN) {
      t->procs[i].pid = psn->lowLongOfPSN;
      t->procs[i].pid_high = psn->highLongOfPSN;
      return &t->procs[i];
    }
  return NULL;
}

int __mac_proc_attach(int *argc, char ***argv) {
  ProcessSerialNumber psn;
  struct sh_table *t;
  struct sh_proc *me;
  char *s, **v;
  int i, k;
  if (!__mac_has_processes() || GetCurrentProcess(&psn) != noErr)
    return 0;
  __mac_pid = psn.lowLongOfPSN;
  if (!(t = __mac_sh_table(0)))
    return 0;
  if (!(me = find_me(t, &psn)))
    return 0;
  note_windows();
  s = malloc(me->strings_size + (size_t)(me->argc + me->envc + 2) * sizeof *v + 8);
  if (!s) {
    /* Without its arguments it would do something else than it was asked to,
       and could end well. */
    me->status = 127 << 8;
    me->state = SH_EXITED;
    __mac_changed();
    ExitToShell();
  }
  __mac_me = me;
  v = (char **)s;
  s += (size_t)(me->argc + me->envc + 2) * sizeof *v;
  memcpy(s, me->strings, me->strings_size);
  *argc = me->argc;
  *argv = v;
  for (i = 0; i < me->argc; i++, s += strlen(s) + 1)
    *v++ = s;
  *v++ = NULL;
  environ = v;
  for (i = 0; i < me->envc; i++, s += strlen(s) + 1)
    *v++ = s;
  *v = NULL;
  /* The application that opens the text files made here (docs/posix.md), when
     the program has not chosen one itself. */
  if ((s = getenv("MAC_CREATOR")) != NULL && strlen(s) == 4 && _fcreator == 'ttxt')
    memcpy(&_fcreator, s, 4);
  if (getenv("UNIX_ROOT")) {    /* it may have been looked for without that */
    __mac_root_again();
    (void)__mac_root();
  }
  if (ID_ROOT(me->dir))
    __mac_at_root = ID_ROOT(me->dir);
  else if (HSetVol(NULL, me->vref, me->dir) == noErr)
    __mac_cwd_set(me->vref, me->dir);
  __mac_user_take((int)(me - t->procs));
  __mac_sh_ptys(0);
  for (k = 0; k < me->nobjs; k++) {
    int fds[SH_FDS], n = 0;
    if (me->objs[k].flags & SH_SOCKET) {
      if (k + 1 == me->nobjs || !__mac_pair_import || __mac_pair_import(&me->objs[k], &me->objs[k + 1]) < 0) {
        __mac_sh_release(&me->objs[k]);
        if (k + 1 < me->nobjs)
          __mac_sh_release(&me->objs[k + 1]);
      }
      k++;
      continue;
    }
    for (i = 0; i < SH_FDS; i++)
      if (me->fds[i] == k)
        fds[n++] = i;
    if (__mac_fd_import(&me->objs[k], fds, n) < 0)
      __mac_sh_release(&me->objs[k]);
  }
  __mac_need_quickdraw();       /* the library's waits then let the parent run */
  me->state = SH_ATTACHED;
  __mac_changed();
  return 1;
}

/* ---- the end, and signals ---- */

static int dying;               /* the signal that ends the program */

void __mac_sh_unheld(void *p, int kind) {
  int i;
  if (!__mac_me)
    return;
  for (i = 0; i < __mac_me->nobjs; i++)
    if (__mac_me->objs[i].p == p && __mac_me->objs[i].kind == kind && __mac_me->objs[i].held) {
      __mac_me->objs[i].held = 0;
      return;
    }
}

void __mac_sh_release(struct sh_obj *o) {
  if (!__atomic_exchange_n(&o->held, 0, __ATOMIC_ACQ_REL))
    return;
  if (o->kind == SH_FILE) {
    struct sh_file *f = o->p;
    if (__atomic_sub_fetch(&f->refs, 1, __ATOMIC_ACQ_REL) == 0) {
      __mac_lock_drop(f);
      FSClose(f->ref);
    }
  } else if (o->kind == SH_PIPE_R || o->kind == SH_PIPE_W) {
    struct sh_pipe *p = o->p;
    __mac_ll_lock(&p->lk);
    if (o->kind == SH_PIPE_R)
      p->readers--;
    else
      p->writers--;
    if (p->readers == 0 && p->writers == 0)
      p->used = 0;
    __mac_ll_unlock(&p->lk);
  }
}

int __mac_proc_exit(int status) {
  int child = __mac_me != NULL;
  if (__mac_children_end)
    __mac_children_end();       /* the last output of the children */
  if (__mac_sh_table(0) || __mac_locks_used || __mac_away) {
    unsigned long until = TickCount() + 120;
    closing = 1;
    while (__mac_mp && in_shared && TickCount() < until)
      MPYield();
    __mac_fd_close_all();
    __mac_lock_exit();
  }
  if (__mac_me) {
    __mac_me->status = dying ? dying : (status & 0xFF) << 8;
    __mac_me->state = SH_EXITED;
    __mac_me = NULL;
    __mac_changed();
  }
  return child;
}

static volatile unsigned long winches;  /* SIGWINCH handlers that have run */

/* Before a wait goes on: whether the terminal has changed its size since a wait
   ended for that last. The wait then ends with EINTR, and a full-screen program
   draws anew now, not at the next key. A handler that ran before the wait
   counts too. Elsewhere the time between a program's look at its handler's flag
   and its wait is very short; here a window's size changes while no other
   program runs, and the signal comes at whatever call follows. */
int __mac_winched(void) {
  static unsigned long told;
  if (__mac_on_main())
    __mac_proc_signals();
  if (told == winches)
    return 0;
  told = winches;
  errno = EINTR;
  return 1;
}

void __mac_proc_signals(void) {
  long sig;
  void (*was)(int);
  if (!__mac_me || !__mac_me->sig)
    return;
  sig = __atomic_exchange_n(&__mac_me->sig, 0, __ATOMIC_ACQ_REL);
  if (!sig)
    return;
  was = signal((int)sig, SIG_DFL);
  if (was == SIG_IGN && sig != SIGKILL) {
    signal((int)sig, SIG_IGN);
  } else if (was != SIG_DFL && was != SIG_ERR && sig != SIGKILL) {
    signal((int)sig, was);
    raise((int)sig);
    __mac_signals++;
    if (sig == SIGWINCH)
      winches++;
  } else if (sig != SIGCHLD && sig != SIGWINCH && sig != SIGURG && sig != SIGCONT) {
    dying = (int)sig;
    _exit(128 + (int)sig);
  }
}

/* raise ends the program with _exit(128 + signal), which a parent could not
   tell from a program that returned 141. */
void __mac_sigpipe(void) {
  void (*was)(int) = signal(SIGPIPE, SIG_DFL);
  if (was != SIG_DFL) {
    signal(SIGPIPE, was);
    raise(SIGPIPE);
    return;
  }
  dying = SIGPIPE;
  _exit(128 + SIGPIPE);
}

/* ---- the main thread's waits ---- */

/* The Event Manager needs an initialised QuickDraw. A 68k program starts with
   -1 where InitGraf puts the address of thePort. */
void __mac_need_quickdraw(void) {
  static QDGlobals qd_globals;
  long *a5 = *(long **)0x904;
  if (a5 && (!*a5 || *a5 == -1))
    InitGraf(&qd_globals.thePort);
}

/* The low-memory global WindowList. In a program that never made a window it
   is not 0 but the list of another program, the one in front, and it changes
   with that one. Such a program must not come to the front (two that did
   stopped the Mac), and must go on taking its quit events. So a new value
   counts only if it is not in another program's partition. */
#define WINDOW_LIST (*(long *)0x9D6)
static long first_windows;

static int own_windows(void) {
  static long known;
  static int own;
  long list = WINDOW_LIST;
  ProcessSerialNumber me, psn = {0, kNoProcess};
  ProcessInfoRec info;
  if (!list || list == first_windows)
    return 0;
  if (list == known)
    return own;
  GetCurrentProcess(&me);
  own = 1;
  while (own && GetNextProcess(&psn) == noErr) {
    memset(&info, 0, sizeof info);
    info.processInfoLength = sizeof info;
    if (GetProcessInformation(&psn, &info) == noErr && psn.lowLongOfPSN != me.lowLongOfPSN &&
        (unsigned long)list - (unsigned long)info.processLocation < info.processSize)
      own = 0;
  }
  known = list;
  return own;
}

/* Inside the program's own event calls (mp.c's patches of them): signals,
   the children's output, and a program that a shell started comes to the
   front when it shows its first window, as one does that the Finder
   started. */
short __mac_wait_events(void) {
  static int tool = -1;
  if (!__mac_has_processes())
    return 0;
  if (tool < 0) {
    ProcessSerialNumber psn = {0, kCurrentProcess};
    ProcessInfoRec info;
    memset(&info, 0, sizeof info);
    info.processInfoLength = sizeof info;
    tool = GetProcessInformation(&psn, &info) == noErr && (info.processMode & modeOnlyBackground);
  }
  if (!tool && !(__mac_me && !own_windows()))
    return 0;
  __mac_need_quickdraw();
  return highLevelEventMask;
}

void __mac_quit_asked(void) {
  void (*was)(int) = signal(SIGTERM, SIG_DFL);
  if (was != SIG_DFL && was != SIG_IGN && was != SIG_ERR) {
    signal(SIGTERM, was);
    raise(SIGTERM);
    return;
  }
  dying = SIGTERM;
  _exit(128 + SIGTERM);
}

void __mac_wait_event(EventRecord *ev) {
  AEEventHandlerUPP own;
  long refcon;
  if (ev->what != kHighLevelEvent)
    return;
  if (ev->message == kCoreEventClass && *(long *)&ev->where == kAEQuitApplication &&
      AEGetEventHandler(kCoreEventClass, kAEQuitApplication, &own, &refcon, false) != noErr)
    __mac_quit_asked();
  else
    AEProcessAppleEvent(ev);    /* one that the program has no handler for gets that answer */
}

void __mac_proc_hook(void) {
  if (__mac_children)
    __mac_children();
  if (!__mac_me)
    return;
  if (__mac_me->sig)
    __mac_proc_signals();
  if (!__mac_me->shown && own_windows() && FrontWindow()) {
    ProcessSerialNumber psn = {0, kCurrentProcess};
    __mac_me->shown = 1;
    SetFrontProcess(&psn);
  } else if (__mac_me->shown == 1 && own_windows() && FrontWindow()) {
    /* In front now: the window was made behind and is still inactive, and
       with the linkers' SIZE flags (doesActivateOnFGSwitch) Mac OS leaves
       that to the program. SelectWindow gives it its activate event. */
    ProcessSerialNumber psn = {0, kCurrentProcess}, front;
    Boolean same = false;
    if (GetFrontProcess(&front) == noErr && SameProcess(&psn, &front, &same) == noErr && same) {
      __mac_me->shown = 2;
      if (!((WindowPeek)FrontWindow())->hilited)
        SelectWindow(FrontWindow());
    }
  }
}

/* ---- sleeping while another program works (proc.h) ---- */

static struct sh_doze *dozes;
static int my_bed = -1;
static unsigned long seen, quiet, hurry;

static struct sh_doze *doze_table(void) {
  long v;
  if (dozes || !__mac_has_processes())
    return dozes;
  if (__mac_gestalt(SH_DOZE_SELECTOR, &v) == noErr && v) {
    if (((struct sh_doze *)v)->magic == SH_DOZE_MAGIC)
      dozes = (struct sh_doze *)v;
    return dozes;
  }
  if (!CAN_ADD_GESTALT || !(dozes = (struct sh_doze *)NewPtrSysClear(sizeof *dozes)))
    return NULL;
  dozes->magic = SH_DOZE_MAGIC;
  if (new_gestalt_value(SH_DOZE_SELECTOR, (long)dozes) != noErr) {
    DisposePtr((Ptr)dozes);
    dozes = NULL;
  }
  return dozes;
}

/* A place in the table; those of programs that have ended are free. */
static int find_bed(struct sh_doze *t) {
  int i;
  for (i = 0; i < SH_SLEEPERS; i++) {
    unsigned long was = t->w[i].pid;
    if (was && was != __mac_pid && !__mac_sh_gone(0, was))
      continue;
    if (__atomic_compare_exchange_n(&t->w[i].pid, &was, __mac_pid, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
      t->w[i].asleep = 0;
      return i;
    }
  }
  return -1;
}

void __mac_doze_not(void) {
  hurry = TickCount() + 2;
}

long __mac_doze(void) {
  static int tried;
  struct sh_doze *t = doze_table();
  unsigned long now = TickCount(), n;
  long d;
  if (!t || (!__mac_mp && __mac_threads_running()) || (__mac_mp && !__mac_mp_can_wake()))
    return 1;
  if (my_bed < 0 && !tried) {
    tried = 1;
    my_bed = find_bed(t);
  }
  if (my_bed < 0)
    return 1;
  n = __atomic_load_n(&t->seq, __ATOMIC_ACQUIRE);
  if (n != seen) {
    seen = n;
    quiet = now;
    return 0;
  }
  if ((long)(hurry - now) > 0)
    return 1;
  d = (long)(now - quiet);
  d = d < 4 ? 1 : d < 20 ? 3 : d < 60 ? 6 : DOZE_MAX;
  __atomic_store_n(&t->w[my_bed].asleep, 1, __ATOMIC_SEQ_CST);
  if (__atomic_load_n(&t->seq, __ATOMIC_SEQ_CST) != n)
    return 0;
  return d;
}

void __mac_dozed(void) {
  if (my_bed >= 0)
    dozes->w[my_bed].asleep = 0;
}

void __mac_wake_sleepers(void) {
  int i;
  for (i = 0; dozes && i < SH_SLEEPERS; i++) {
    ProcessSerialNumber psn = {0, dozes->w[i].pid};
    if (psn.lowLongOfPSN && dozes->w[i].asleep && __atomic_exchange_n(&dozes->w[i].asleep, 0, __ATOMIC_ACQ_REL) &&
        psn.lowLongOfPSN != __mac_pid)
      WakeUpProcess(&psn);
  }
}

void __mac_changed(void) {
  int i;
  if (!dozes && (!__mac_on_main() || !doze_table()))
    return;
  __atomic_fetch_add(&dozes->seq, 1, __ATOMIC_SEQ_CST);
  for (i = 0; i < SH_SLEEPERS; i++)
    if (dozes->w[i].asleep && i != my_bed)
      break;
  if (i < SH_SLEEPERS && !__mac_mp_wake_others())
    __mac_wake_sleepers();
}

static unsigned long wait_from, wait_to, wait_till;

void __mac_wait_over(void) {
  wait_from = wait_till = 0;
}

void __mac_wait_till(unsigned long tick) {
  wait_till = tick;
}

long __mac_wait_ticks(void) {
  unsigned long now = TickCount();
  long n, left;
  if (!wait_from || now - wait_to > 1) /* the program did something else since */
    wait_from = now;
  n = (long)(now - wait_from);
  n = n < 2 ? 0 : n < 60 ? 1 : n < 300 ? 2 : 3;
  left = (long)(wait_till - now);
  return !wait_till || n <= left ? n : left > 0 ? left : 0;
}

void __mac_waited(void) {
  wait_to = TickCount();
}

static void note_windows(void) {
  first_windows = WINDOW_LIST;
}

static int stopped;             /* Command-period in the window, for main in its task */

int __mac_idle(void) {
  static int inside;
  EventRecord ev;
  int stop = 0;
  if (__mac_mp_on_task()) {     /* the main thread does the rest (__mac_proc_run_main) */
    stop = __atomic_exchange_n(&stopped, 0, __ATOMIC_ACQ_REL);
    if (!stop)
      __mac_wait();
    return stop;
  }
  if (inside) {
    __mac_wait();
    return 0;
  }
  inside = 1;
#if defined(__m68k__)
  {
    static unsigned long gave;
    struct sh_table *t = __mac_sh_table(0);
    if (t && t->wanted != gave) {
      gave = t->wanted;
      if (__mac_memory_reclaim)
        __mac_memory_reclaim(0x7FFFFFFF);
    }
  }
#endif
  __mac_proc_signals();
  if (__mac_children)
    __mac_children();
  __mac_need_quickdraw();
  if (__mac_mp)
    __mac_mp_serve_poll();
  if (__mac_console_idle) {
    int got = __mac_console_idle(__mac_con_want);
    if (got & CON_LINE)
      __mac_con_want = 2;       /* spawn.c gives the line to the child */
    stop = got & CON_STOP;
    if (stop && __mac_children_stop)
      __mac_children_stop();
  } else {
    Boolean got = WaitNextEvent(__mac_wait_events(), &ev, __mac_doze(), NULL);
    __mac_dozed();
    if (got)
      __mac_wait_event(&ev);
  }
  inside = 0;
  return stop;
}

long mac_idle_ticks(void) {
  long n = __mac_doze();
  return n > 0 ? n : 0;
}

static volatile int cancel_io;

void mac_cancel_io(int on) {
  cancel_io = on;
}

int __mac_canceled(void) {
  if (!cancel_io)
    return 0;
  errno = ECANCELED;
  return 1;
}

/* At every read and write: a program that only copies bytes would keep the
   processor from the others, and would never see a signal. Every third tick
   it lets them run. */
void __mac_breathe(void) {
  static unsigned long next;
  EventRecord ev;
  int was;
  if ((!__mac_me && !__mac_children) || (long)(TickCount() - next) < 0 || !__mac_on_main() ||
      __mac_mp_serving())
    return;
  was = errno;
  __mac_need_quickdraw();
  WaitNextEvent(0, &ev, 0, NULL); /* its patch or the call below has signals */
  __mac_proc_hook();
  next = TickCount() + 3;
  errno = was;
}

/* ---- main in a task ---- */

static int main_argc;
static char **main_argv;
int main(int argc, char **argv);

static pthread_t main_thread;   /* the task that runs main, when one does */

int __mac_on_main_task(void) {
  return main_thread && __mac_mp_on_task() && pthread_equal(main_thread, pthread_self());
}

static void *main_task(void *arg) {
  (void)arg;
  main_thread = pthread_self();
  exit(main(main_argc, main_argv));
}

/* The main thread, while main runs in its task: it makes the calls that
   the tasks ask for (its event calls serve them, mp.c), and ends the
   program when the Mac shuts down or a signal comes. */
void __mac_proc_run_main(int argc, char **argv) {
  pthread_attr_t attr;
  pthread_t t;
  unsigned long stack = __mac_main_task_stack;
  int r;
  if (!stack && __mac_stack_config.flags & MAC_STACK_MAIN_TASK) {
    struct __mac_stack_info info;
    __mac_stack_get_info(&info);
    stack = info.given;
  }
  if (!__mac_mp || !stack)
    return;
  __mac_need_quickdraw();
  main_argc = argc;
  main_argv = argv;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, stack);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  r = pthread_create(&t, &attr, main_task, NULL);
  if (r && !__mac_main_task_stack)
    return;
  if (r) {
    static const char say[] = "not enough memory for the stack of main\n";
    write(2, say, sizeof say - 1);
    _exit(126);
  }
  for (;;) {
    EventRecord ev;
    Boolean got;
    __mac_proc_signals();
    if (__mac_children)
      __mac_children();
    __mac_mp_serve_poll();
    if (__mac_console_idle) {   /* the console window's events */
      int c = __mac_console_idle(__mac_con_want);
      if (c & CON_LINE)
        __mac_con_want = 2;
      if (c & CON_STOP) {
        __atomic_store_n(&stopped, 1, __ATOMIC_RELEASE);
        if (__mac_children_stop)
          __mac_children_stop();
        else
          raise(SIGINT);
      }
      continue;
    }
    got = WaitNextEvent(everyEvent, &ev, __mac_doze(), NULL);
    __mac_dozed();
    if (got && ev.what == 23 /* kHighLevelEvent */ &&
        ev.message == 'aevt' && *(long *)&ev.where == 'quit') {
      dying = SIGTERM;
      _exit(128 + SIGTERM);
    }
  }
}
