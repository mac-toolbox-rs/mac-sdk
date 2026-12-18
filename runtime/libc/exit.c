/* Startup and exit. start.S (assembled with -DMAC_LIBC) and the PowerPC
 * entry point call __crt_main, which runs main with the program's name as
 * argv[0], after the static constructors, and passes its result to exit, so that stdio is flushed and
 * atexit functions run. _exit closes the console file and quits to the
 * Finder.
 *
 * Mac OS has no exit status. _exit writes the status to ApplScratch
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

/* The first long of ApplScratch: the exit status for the emulators. */
#define EXIT_STATUS_AT ((volatile long *)0x0A78)

int main(int argc, char **argv);
void __crt_main(void);
void __libc_init_array(void);
void __mac_mem_plan(void);
void __mac_pool_init(void);
void __mac_workers_init(void);
void __mac_pool_oom_note(void);
void __mac_pool_report(void);
void __mac_mp_service_off(void);
unsigned long __mac_pool_flags(void);
extern int __mac_pool_failed;

void __crt_main(void) {
  static char name[32];
  static char *argv[2] = { name, NULL };
  const unsigned char *app;
  unsigned i, n;
  __mac_stack_init();           /* stack size, heap, master pointers (stack.c) */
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
  __libc_init_array();          /* static constructors */
  exit(main(1, argv));
}

/* exit runs the exit hooks (the atexit functions, the static destructors,
   among them the program's and mac-toolbox-rs's at_exit hooks, the stdio
   flush) and then _exit's (the sockets' __mac_exit_sockets, the console),
   all on the main thread, whichever thread calls it: hooks may call the
   Toolbox, which only the main thread may. picolibc's exit is renamed
   __picolibc_exit (build-libc.sh), so that this exit comes first.

   - MP mode: an MP task's exit is a request (__mac_blue_call) that the main
     thread runs at its next wait in the library: a lock, a join, a sleep,
     sched_yield, I/O, a socket's wait. A main thread asleep in
     WaitNextEvent is woken (WakeUpProcess, mp.c); an event loop that yields
     to the threads on each pass, as mac-toolbox-rs's do, then runs it.
   - Cooperative threads (thread.c, __mac_exit_thread): the thread marks the
     exit pending, stops itself and hands the processor to the main thread,
     which runs the exit when its wait in the library (the Thread Manager
     yield where it gave the processor away) comes back.
   - A main thread that computes without calling the library, or that waits
     outside it (its own WaitNextEvent loop that never yields), runs the exit
     at its next such call, or when it calls exit itself (returning from
     main): the first exit asked for wins, with its status. In MP mode that
     is every call the task's exit waits behind (a modal dialog; not a read
     of the console window, whose wait for a key serves the tasks' requests
     as the library's other waits do, so the exit runs there, also a task's
     exit asked for during the read). With cooperative threads it happens only
     when the main thread gave the processor away outside the library (its
     own YieldToAnyThread): a thread runs only while the main thread waits,
     so a main thread in a loop that never yields lets no thread reach exit.
   - A second exit (another thread, or a hook calling exit) does nothing more:
     a thread stays stopped until the program is gone; exit on the main
     thread during the exit goes to _exit with the first status.
   _exit and abort end the program at once on the calling thread, as before
   (from an MP task _exit is still made by the main thread). */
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

/* The main thread's exit. */
static void __attribute__((__noreturn__)) exit_on_main(int status) {
  if (exit_started)
    _exit(exit_status);       /* exit again from a hook */
  exit_started = 1;
  exit_status = status;
  __picolibc_exit(status);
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
#endif

void exit(int status) {
#if defined(__powerpc__)
  if (__mac_mp_on_task()) {
    __mac_blue_call(exit_thunk, &status); /* comes back only if another exit runs */
    for (;;)  /* spins, as before */
      ;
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

void _exit(int status) {
#if defined(__powerpc__)
  if (__mac_mp_on_task()) {
    __mac_blue_call(_exit_thunk, &status); /* does not come back */
    for (;;)
      ;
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
  /* After an allocation the pool could not meet, an abnormal end says how
     big the pool was (Rust's "memory allocation of N bytes failed" comes
     before it). */
  if (status != 0 && __mac_pool_failed) {
    __mac_pool_failed = 0;
    __mac_pool_oom_note();
  }
  /* MEMC_REPORT: the pool's use, while the console is still open */
  if (__mac_pool_flags() & 0x0010) {
    static int reported;
    if (!reported) {
      reported = 1;
      __mac_pool_report();
    }
  }
#if defined(__powerpc__)
  /* the event-call patches (mp.c) serve the tasks no more: the console's
     last wait ("[Finished...]") leaves them stopped */
  __mac_mp_service_off();
#endif
  *EXIT_STATUS_AT = status;
  __mac_console_close();
  ExitToShell();
  for (;;)
    ;
}
