/* Startup and exit. start.S (assembled with -DMAC_LIBC) and the PowerPC
 * entry point call __crt_main, which runs main with the program's name as
 * argv[0], after the static constructors, and passes its result to exit, so that stdio is flushed and
 * atexit functions run. _exit closes the console file and quits to the
 * Finder.
 *
 * A program that posix_spawn started gets its arguments from its parent,
 * and gives its status back (proc.c). Otherwise Mac OS has no exit status. _exit writes the status to ApplScratch
 * (0x0A78, 12 bytes that belong to the application) before it quits, so
 * that the CPU emulators (tools/simppc.py and tools/sim68k.py with
 * --exit-status) can give it to the test that ran the program. Mac OS
 * ignores the value.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <stdlib.h>
#include <unistd.h>
#include <SegLoad.h>
#include "macos.h"
#include "mp.h"
#include "proc.h"

/* The first long of ApplScratch: the exit status for the emulators. */
#define EXIT_STATUS_AT ((volatile long *)0x0A78)

int main(int argc, char **argv);
void __crt_main(void);
#if defined(__m68k__)
void (*__mac_segments_settings)(void); /* segment68.c */
#endif
void __libc_init_array(void);
void __mac_mem_plan(void);
void __mac_pool_init(void);
void __mac_workers_init(void);
void __mac_pool_oom_note(void);
void __mac_pool_report(void);
/* segment.c's report, once the program has loaded a segment: a pointer, so
   that a program without segments does not link that file. */
void (*__mac_segments_report)(void);
void __mac_mp_service_off(void);
unsigned long __mac_pool_flags(void);
extern int __mac_pool_failed;

void __crt_main(void) {
  static char name[32];
  static char *own_argv[2] = { name, NULL };
  char **argv = own_argv;
  int argc = 1;
  const unsigned char *app;
  unsigned i, n;
  __mac_stack_init();           /* stack size, heap, master pointers (stack.c) */
  __mac_host_attach();          /* the host agent, when there is one (hostcon.c) */
  __mac_mem_plan();             /* the pool's size, or the alert (pool.c) */
  __mac_pool_init();            /* the pool: the heap's first block (pool.c) */
#if defined(__powerpc__)
  __mac_mp_init();              /* the thread mode, before the first malloc (mp.c) */
#endif
  __mac_workers_init();         /* the plan's threads, above the pool (thread.c, mp.c) */
  app = LMGetCurApName();
  n = app[0] > 31 ? 31 : app[0];
  for (i = 0; i < n; i++)
    name[i] = (char)app[1 + i];
  name[n] = 0;
  __mac_proc_attach(&argc, &argv); /* the arguments and descriptors of a parent (proc.c) */
#if defined(__m68k__)
  if (__mac_segments_settings)
    __mac_segments_settings();
#endif
  __libc_init_array();          /* static constructors */
#if defined(__powerpc__)
  __mac_proc_run_main(argc, argv); /* comes back when main runs here */
#endif
  exit(main(argc, argv));
}

/* exit runs the exit hooks and then _exit's work (the sockets'
   __mac_exit_sockets and __mac_exit_ports, the console), all on the main
   thread, whichever thread calls it: hooks may call the Toolbox, which only
   the main thread may. (When main runs in a task, proc.c, its exit runs the hooks there.)
   The hooks, in this order:
     1. the functions given to atexit, on_exit and __cxa_atexit, the last
        registered first (this file keeps that list: see below). The C++
        static destructors are among them: on both CPUs clang registers
        them with __cxa_atexit when the object is made;
     2. the destructor table (__fini_array_start to __fini_array_end, last
        entry first): the functions with __attribute__((destructor)), those
        without a priority first and then from the highest priority number
        to the lowest. mac-toolbox-rs's processes::at_exit hooks and a Rust
        program's own are here. picolibc's flush of stdout and stderr has
        the priority 101, so it comes after them;
     3. the flush of the open FILEs (picolibc's _bufio_exit_flush), so that
        what any of the hooks wrote gets to its file. ISO C asks for it
        after the atexit functions. picolibc registers it with atexit from a
        constructor of libc.a, which would run it before the destructors of
        the objects that the program's constructors made, and it forgets
        each FILE that it has flushed: what they wrote after it was lost. So
        build-libc.sh gives picolibc another name for atexit
        (__picolibc_atexit, below), and the flush runs last.
   picolibc's exit is renamed __picolibc_exit (build-libc.sh), so that this
   exit comes first; it is not called.

   Why the list is here. picolibc's own list is run by a pointer in the
   destructor table: in a section .fini_array_onexit until December 2026,
   and since then in .fini_array, among the functions without a priority.
   Older versions of the SDK's linkers dropped that pointer, so the atexit
   functions never ran; the linkers place both kinds now. The list here
   does not depend on them, takes registrations from MP tasks, runs before
   the whole table wherever libc.a is on the command line, and lets a hook
   call exit (below). A program that calls picolibc's own _on_exit still
   gets picolibc's list as well: it runs in step 2, before the program's
   own destructors when libc.a comes last on the command line.

   - MP mode: an MP task's exit is a request (__mac_blue_call) that the main
     thread runs at its next wait in the library: a lock, a join, a sleep,
     sched_yield, I/O, a socket's wait. The request wakes a main thread
     asleep in WaitNextEvent (WakeUpProcess, mp.c); an event loop that
     yields to the threads on each pass, as mac-toolbox-rs's do, then runs
     it. A main thread that waits only in the Toolbox (its own event loop
     of WaitNextEvent or GetNextEvent that never calls the library, a
     modal dialog, an alert, Standard File) runs it too: in MP mode the
     library patches those two event calls and serves the tasks there
     (mp.c, "the main thread's service inside the program's event calls"),
     so the exit hooks then run inside that event call (also inside
     MenuSelect and DragWindow, which make event calls while they track on
     Mac OS 9). A main thread that computes, or tracks the mouse without an
     event call (a StillDown loop), calls neither, and the exit waits until
     it does (below).
   - Cooperative threads (thread.c, __mac_exit_thread): the thread marks the
     exit pending, stops itself and hands the processor to the main thread,
     which runs the exit when its wait in the library (the Thread Manager
     yield where it gave the processor away) comes back.
   - A main thread that computes without calling the library, or that waits
     outside it, runs the exit at its next such call, or when it calls exit
     itself (returning from main): the first exit asked for wins, with its
     status. In MP mode that is the computing or tracking main thread
     above (not a modal dialog and not a read of the console window, whose
     waits serve the tasks' requests as the library's own waits do). With
     cooperative threads it happens only when the main thread gave the
     processor away outside the library (its own YieldToAnyThread): a thread
     runs only while the main thread waits.
   - A second exit:
     . on another thread (a task, or a cooperative thread): it stays
       stopped until the program is gone. An MP task blocks on its
       semaphore (it used to spin, taking processor time from the main
       thread's hooks).
     . on the main thread, from a hook: the hooks not yet run still run
       (each runs once: the list and the table are taken from as they
       run), then the program ends with the first exit's status. (C leaves
       this undefined; glibc does the same.)
   _exit and abort end the program at once on the calling thread, as before
   (from an MP task _exit is still made by the main thread).
   With the host agent (hostcon.c), _exit sends the program's status to the
   host last, before the console closes. */
void __picolibc_exit(int status) __attribute__((__noreturn__));

/* cooperative mode (thread.c sets it with the first thread): called by exit;
   on a thread other than the main one it does not come back, on the main
   thread it gives the status of the exit to make (a pending one's). */
int (*__mac_exit_thread)(int status);

static int exit_started;
static int exit_status;

/* The status of the exit in progress, or -1 before exit (for tests and
   hooks). */
int __mac_exiting(void) {
  return exit_started ? exit_status : -1;
}

/* ---- the atexit list ---- */

/* The first 64 need no memory (ISO C asks for 32 at least). A large C++
   program has hundreds, one for each static object with a destructor:
   clang printed nothing for --version while the list ended at 64. Further
   blocks come from malloc, outside the lock (a task's malloc may wait). */
#define AT_BLOCK 64
enum { AT_PLAIN = 1, AT_ONEXIT, AT_CXA };
struct at_block {
  struct at_block *prev;
  struct {
    void (*fn)(void);
    void *arg;
    int kind;
  } e[AT_BLOCK];
};
static struct at_block at_first, *at_list = &at_first;
static int at_count;            /* entries in at_list, the last block */

#if defined(__powerpc__)
static volatile long at_lock;
#define AT_LOCK() __mac_ll_lock(&at_lock)
#define AT_UNLOCK() __mac_ll_unlock(&at_lock)
#else
#define AT_LOCK() ((void)0)
#define AT_UNLOCK() ((void)0)
#endif

static int at_add(void (*fn)(void), void *arg, int kind) {
  struct at_block *more = NULL;
  AT_LOCK();
  while (at_count == AT_BLOCK) {
    if (more) {
      more->prev = at_list;
      at_list = more;
      more = NULL;
      at_count = 0;
      break;
    }
    AT_UNLOCK();
    if (!(more = malloc(sizeof *more)))
      return -1;
    AT_LOCK();                  /* another thread may have added a block */
  }
  at_list->e[at_count].fn = fn;
  at_list->e[at_count].arg = arg;
  at_list->e[at_count].kind = kind;
  at_count++;
  AT_UNLOCK();
  free(more);
  return 0;
}

int atexit(void (*fn)(void)) {
  return at_add(fn, 0, AT_PLAIN);
}

/* picolibc's own atexit calls come here (build-libc.sh). It has one: a
   constructor gives the flush of the open FILEs, in a program that has
   FILEs. run_hooks calls it last. */
static void (*flush_files)(void);

int __picolibc_atexit(void (*fn)(void));
int __picolibc_atexit(void (*fn)(void)) {
  if (flush_files)
    return atexit(fn);
  flush_files = fn;
  return 0;
}

int on_exit(void (*fn)(int, void *), void *arg) {
  return at_add((void (*)(void))fn, arg, AT_ONEXIT);
}

int __cxa_atexit(void (*fn)(void *), void *arg, void *dso) {
  (void)dso;
  return at_add((void (*)(void))fn, arg, AT_CXA);
}

extern void (*__fini_array_start[])(void) __attribute__((__weak__));
extern void (*__fini_array_end[])(void) __attribute__((__weak__));
static unsigned long fini_done; /* entries of the table taken, from its end */

/* Runs the hooks not yet run (also when a hook called exit: it goes on
   where the outer run was). Each is taken before it is called. */
static void run_hooks(void) {
  for (;;) {
    void (*fn)(void);
    void *arg;
    int kind;
    AT_LOCK();
    if (at_count == 0 && at_list->prev) {
      at_list = at_list->prev;  /* the program ends: its block stays */
      at_count = AT_BLOCK;
    }
    if (at_count == 0) {
      AT_UNLOCK();
      break;
    }
    at_count--;
    fn = at_list->e[at_count].fn;
    arg = at_list->e[at_count].arg;
    kind = at_list->e[at_count].kind;
    AT_UNLOCK();
    if (kind == AT_ONEXIT)
      ((void (*)(int, void *))fn)(exit_status, arg);
    else if (kind == AT_CXA)
      ((void (*)(void *))fn)(arg);
    else
      fn();
  }
  if (__fini_array_start && __fini_array_end) {
    unsigned long n = (unsigned long)(__fini_array_end - __fini_array_start);
    while (fini_done < n) {
      fini_done++;
      __fini_array_start[n - fini_done]();
    }
  }
  if (flush_files)
    flush_files();
}

/* The main thread's exit, or that of the task that runs main. */
static void __attribute__((__noreturn__)) exit_on_main(int status) {
  if (!exit_started) {
    exit_started = 1;
    exit_status = status;
  }
  run_hooks();
  _exit(exit_status);
}

#if defined(__powerpc__)
void (*__mac_exit_sockets)(void);

static void exit_thunk(void *arg) {
  __mac_mp_leave_service();
  if (exit_started)
    return;                   /* another exit is under way: the task stays stopped */
  exit_on_main(*(int *)arg);
}

static void _exit_thunk(void *arg) {
  __mac_mp_leave_service();
  _exit(*(int *)arg);
}

/* A task that may not go on: it blocks until the program is gone (its
   semaphore is only signalled by wakes meant for a wait it is not in). */
static void __attribute__((__noreturn__)) park_task(void) {
  for (;;)
    __mac_mp_block(0);
}
#endif

/* Closes the ports of AF_UNIX sockets and named pipes (unix.c sets it, so
   that a program without them does not link it). */
void (*__mac_exit_ports)(void);

void exit(int status) {
  if (__mac_fork_exit)
    __mac_fork_exit(status, 1);
#if defined(__powerpc__)
  /* main's own task runs the hooks itself: it may hold the lock of a FILE or
     of the program's, for which the main thread would wait for ever, and its
     hooks do not call the Toolbox any more than main does. */
  if (__mac_on_main_task() && !exit_started)
    exit_on_main(status);
  if (__mac_mp_on_task()) {
    __mac_blue_call(exit_thunk, &status); /* comes back only if another exit runs */
    park_task();
  }
  /* The main thread: a task's exit asked for before this one goes first. */
  if (__mac_mp && !exit_started)
    __mac_mp_blue_poll();
#endif
  /* Cooperative threads: a thread other than the main one stops here. */
  if (__mac_exit_thread)
    status = __mac_exit_thread(status);
  exit_on_main(status);
}

void (*__mac_fork_exit)(int status, int flush);

void _exit(int status) {
  if (__mac_fork_exit)
    __mac_fork_exit(status, 0);
#if defined(__powerpc__)
  if (__mac_mp_on_task()) {
    __mac_blue_call(_exit_thunk, &status); /* does not come back */
    park_task();
  }
  /* Sockets whose calls end with completion routines and deferred tasks:
     none may run after the program is gone (socket.c sets the hook, so
     that a program without sockets does not link them). */
  if (__mac_exit_sockets && !__mac_mp_on_task()) {
    void (*f)(void) = __mac_exit_sockets;
    __mac_exit_sockets = 0;
    f();
  }
#endif
  if (__mac_exit_ports) {
    void (*f)(void) = __mac_exit_ports;
    __mac_exit_ports = 0;
    f();
  }
  /* After an allocation the pool could not meet, an abnormal end says how
     big the pool was (Rust's "memory allocation of N bytes failed" comes
     before it). */
  if (status != 0 && __mac_pool_failed) {
    __mac_pool_failed = 0;
    __mac_pool_oom_note();
  }
  /* MEMC_REPORT, or MAC_MEMORY_REPORT in the environment: the pool's use,
     while the console is still open */
  if ((__mac_pool_flags() & 0x0010) || getenv("MAC_MEMORY_REPORT")) {
    static int reported;
    if (!reported) {
      reported = 1;
      __mac_pool_report();
      if (__mac_segments_report)
        __mac_segments_report();
    }
  }
#if defined(__powerpc__)
  /* the event-call patches (mp.c) serve the tasks no more: the console's
     last wait ("[Finished...]") leaves them stopped */
  __mac_mp_service_off();
#endif
  /* The host agent, when the program has one (hostcon.c), gets the status,
     once: after exit's hooks and after the reports above (they went to it
     as standard error). In MP mode this is the main thread (a task's _exit
     came here as a request, above); a cooperative thread's _exit makes the
     call itself, which a Thread Manager thread may. */
  if (!__mac_proc_exit(status)) /* a parent gets it otherwise (proc.c) */
    __mac_host_exit(status);
  *EXIT_STATUS_AT = status;
  __mac_console_close();
  ExitToShell();
  for (;;)
    ;
}
