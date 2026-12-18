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

int main(int argc, char **argv);
void __crt_main(void);
void __libc_init_array(void);
void __mac_mem_plan(void);
void __mac_pool_init(void);
void __mac_workers_init(void);
void __mac_pool_oom_note(void);
void __mac_pool_report(void);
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

/* The first long of ApplScratch: the exit status for the emulators. */
#define EXIT_STATUS_AT ((volatile long *)0x0A78)

#if defined(__powerpc__)
void (*__mac_exit_sockets)(void);

/* exit and _exit asked for by an MP task run on the main thread: the atexit
   functions, the static destructors and the stdio flush then run there, not
   concurrently with it (picolibc's stdio has no locks), and so does
   ExitToShell. picolibc's PowerPC build names its exit __picolibc_exit
   (build-libc.sh), so that this exit comes first. */
void __picolibc_exit(int status) __attribute__((__noreturn__));

static void exit_thunk(void *arg) {
  __mac_mp_leave_service();
  __picolibc_exit(*(int *)arg);
}

static void _exit_thunk(void *arg) {
  __mac_mp_leave_service();
  _exit(*(int *)arg);
}

void exit(int status) {
  if (__mac_mp_on_task()) {
    __mac_blue_call(exit_thunk, &status); /* does not come back */
    for (;;)
      ;
  }
  __picolibc_exit(status);
}
#endif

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
  *EXIT_STATUS_AT = status;
  __mac_console_close();
  ExitToShell();
  for (;;)
    ;
}
