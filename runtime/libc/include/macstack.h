/* The stacks of the program's threads: their size, and how much of them is used.
 *
 * The main thread's stack is the top of the application's partition, from
 * CurStackBase down to ApplLimit. The C library's start-up (__crt_main) gives
 * it the size the program was linked with: codelink.py and peflink.py --stack
 * (tools/macapp.py --stack), or MAC_STACK_DEFAULT when none was given. A
 * thread's stack is a block of the heap that the Thread Manager allocates.
 *
 * The C library checks the current thread's stack whenever malloc, calloc or
 * realloc is called and whenever a thread waits (sched_yield, sleep, a lock):
 * when fewer than MAC_STACK_RESERVE bytes are left, or when the guard words
 * at the bottom of the stack have been overwritten, it writes "stack
 * overflow" to stderr and calls abort(). So it does when the stack pointer
 * is below the stack (one frame larger than what was left); on 68k the
 * report then runs with the stack pointer moved back near the stack's top,
 * out of reach of the stack sniffer. A recursion that neither allocates
 * nor waits is only caught on 68k by the System's stack sniffer (system error
 * 28), on the main thread, on Systems that run it.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#ifndef MACSTACK_H
#define MACSTACK_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The main thread's stack when the program was linked without --stack. */
#define MAC_STACK_DEFAULT (64 * 1024L)
/* The smallest stack that --stack accepts. */
#define MAC_STACK_MIN (16 * 1024L)
/* The bytes at the bottom of every stack that only the overflow report (and
   a SIGABRT handler) may use. Writing a line to the console window takes
   up to 7.4 KB of stack under Mac OS 9.2.1 (measured, 68k and PowerPC).
   The first line on 68k is an exception: QuickDraw then takes whatever
   stack is free, down to about 1 KB above the bottom (measured: 64,136
   bytes of a 65,540-byte stack on a Plus, 151 KB of 256 KiB), and adapts
   to less; it does not touch the guard words, and it does not call malloc
   while it is that deep, so no check sees it. */
#define MAC_STACK_RESERVE 8192L

/* What the linkers write into the program (codelink.py and peflink.py
   --stack and --stack-paint): the main thread's stack size in bytes (0: the
   default), and flags. The magic number lets the linkers find it. */
struct __mac_stack_config {
  unsigned long magic;  /* 'STAK' */
  unsigned long size;
  unsigned long flags;
};
#define MAC_STACK_MAGIC 0x5354414BUL
/* Fill every stack with a pattern when it is made, so that
   __mac_stack_peak can tell how deep it was used. */
#define MAC_STACK_PAINT 1UL
/* Run main in a preemptive task (proc.c). The linker sets it for a program
   whose own code does not call the Toolbox. */
#define MAC_STACK_MAIN_TASK 2UL
extern struct __mac_stack_config __mac_stack_config;

/* The size of the current thread's stack in bytes. */
size_t __mac_stack_size(void);

/* The bytes of the current thread's stack that are still free: from the
   stack pointer down to the reserve. 0 when the C library does not know the
   current stack (a thread that pthread_create did not make). */
size_t __mac_stack_free(void);

/* The most bytes of the current thread's stack used so far, measured on the
   painted stack, or 0 when the stack was not painted (link with
   --stack-paint, or call __mac_stack_paint). A preemptive thread's stack is
   never painted. */
size_t __mac_stack_peak(void);

/* Paints the current thread's stack below the stack pointer, so that
   __mac_stack_peak measures from now on. */
void __mac_stack_paint(void);

/* Checks the current thread's stack; reports an overflow and aborts. The
   C library calls it itself (see above). */
void __mac_stack_check(void);

/* The main thread's stack as start-up found it and as it left it, for
   tests and measurements: the System's size, the size asked for (the
   linker's, or the default), the size given, and the Memory Manager's error
   when the request could not be met in full (0 otherwise). */
struct __mac_stack_info {
  unsigned long system_size;
  unsigned long asked;
  unsigned long given;
  long error;
};
void __mac_stack_get_info(struct __mac_stack_info *info);

#ifdef __cplusplus
}
#endif

#endif
