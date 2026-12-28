/* The stacks: the main thread's size, set at start-up, and the checks that
 * make an overflow visible (macstack.h).
 *
 * A classic Mac OS application's stack is the top of its partition, from
 * CurStackBase down to ApplLimit, and the heap may grow up to ApplLimit. The
 * System gives a small stack. Measured at main: 8 KB on a Mac Plus with
 * System 3.0 (1 MB and 4 MB of RAM), 24 KB with System 7.6.1 on a Quadra 800,
 * 40 KB under Mac OS 9.2.1 for 68k and for PowerPC programs (PowerPC: the
 * cfrg's appStackSize plus 16 KB; 0 there gives 24 + 16 KB). So start-up
 * lowers ApplLimit before the heap grows (SetApplLimit), to the size the
 * program was linked with (__mac_stack_config, which the linkers' --stack
 * sets) or MAC_STACK_DEFAULT. Then it grows the heap to its limit
 * (MaxApplZone), so that threads can allocate (the Memory Manager does not
 * grow the heap while a thread's stack is current), and makes master
 * pointers (MoreMasters) before any block, so that their blocks lie at the
 * bottom of the heap and do not split it later.
 *
 * SetApplLimit with a limit below the heap's end fails with memFullErr and
 * leaves ApplLimit at the heap's end, so that the heap can no longer grow
 * (measured on the Quadra 800); on a 1 MB Plus a 2 MB stack stopped the
 * program. So the request is cut to what the partition allows first: an
 * explicit size leaves at least MIN_HEAP bytes for the heap to grow into,
 * the default takes at most a quarter of that room. A cut explicit request
 * is reported on stderr.
 *
 * Overflow. The bottom of each stack holds GUARD_WORDS guard words. Whenever
 * malloc, calloc or realloc is called, and whenever a thread waits, the
 * current stack is checked: less than MAC_STACK_RESERVE bytes left below the
 * stack pointer, or a guard word changed, is reported on stderr ("stack
 * overflow") and ends the program with abort(). The reserve is what the
 * report itself and a SIGABRT handler may use. The current stack is known for
 * the main thread and for threads made by pthread_create. A stack pointer
 * below the current stack's bottom is an overflow too (one large frame can
 * jump over the reserve and the guard words without writing them) when the
 * thread that runs is the stack's own: the Thread Manager says which thread
 * runs, and without it there is only the main thread. Otherwise the code
 * runs on a stack that the C library did not make (a thread that other code
 * made with NewThread), and only the guard words are checked.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <stdlib.h>
#include <unistd.h>
#include <macstack.h>
#include <Gestalt.h>
#include <MacMemory.h>
#include <Threads.h>
#include "macos.h"
#include "mp.h"

#define GUARD_WORDS 16
#define GUARD 0x4D535447UL /* 'MSTG' */
#define PAINT 0xA55AC33CUL
/* The heap an explicit --stack leaves, at the least. */
#define MIN_HEAP (32 * 1024L)
/* Master pointer blocks made at start-up; each holds 64 master pointers
   (measured: 264 bytes on a Plus, 272 on System 7.6.1 and Mac OS 9). */
#define MASTERS 4

/* The linkers' --stack and --stack-paint write here (they find it by its
   magic number). */
struct __mac_stack_config __mac_stack_config = {MAC_STACK_MAGIC, 0, 0};

static struct __mac_stack main_stack;
struct __mac_stack *__mac_stack_current;
static struct __mac_stack_info info;
/* 1 when the Thread Manager can be used (on PowerPC: ThreadsLib, which the
   application imports weakly); set by __mac_stack_init. */
static int thread_manager;

#if TARGET_CPU_PPC
#define MANAGER_BIT gestaltThreadsLibraryPresent
#else
#define MANAGER_BIT gestaltThreadMgrPresent
#endif

/* Tells if the thread that runs now is the one that stack s belongs to. */
static int owner_runs(const struct __mac_stack *s) {
  ThreadID id;
  if (!thread_manager)
    return s == &main_stack; /* only the main thread */
  return s->thread && GetCurrentThread(&id) == noErr && id == s->thread;
}

/* The stack pointer, near enough: the address of a local of a function
   that the caller calls (the M68k backend has no __builtin_frame_address).
   The local is a long: for a function that calls nothing the M68k backend
   does not round the frame up, and a 1-byte local made the stack pointer
   odd, which on a 68000 is an address error at the next interrupt (seen on
   the Plus). */
static __attribute__((noinline)) char *stack_pointer(void) {
  volatile long here;
  unsigned long at = (unsigned long)&here;
  return (char *)at;
}

/* Writes the guard words at the bottom of stack s. */
static void guard_stack(struct __mac_stack *s) {
  volatile unsigned long *g = (volatile unsigned long *)s->lo;
  int i;
  for (i = 0; i < GUARD_WORDS; i++)
    g[i] = GUARD;
}

/* Fills stack s with the paint pattern from above its guard words up to
   below the stack pointer. */
static void paint_stack(struct __mac_stack *s) {
  volatile unsigned long *p = (volatile unsigned long *)s->lo + GUARD_WORDS;
  volatile unsigned long *end = (volatile unsigned long *)((unsigned long)(stack_pointer() - 256) & ~3UL);
  while (p < end)
    *p++ = PAINT;
  s->painted = 1;
}

/* Writes n in decimal to stderr. */
static void put_number(unsigned long n) {
  char buf[12];
  int i = sizeof buf;
  do
    buf[--i] = (char)('0' + n % 10);
  while ((n /= 10) && i);
  write(2, buf + i, sizeof buf - i);
}

static void put(const char *text) {
  const char *e = text;
  while (*e)
    e++;
  write(2, text, (size_t)(e - text));
}

/* Reports an overflow of stack s and ends the program. */
static void overflow(struct __mac_stack *s, const char *what) {
  __mac_stack_current = NULL; /* no more checks, also not in the report */
  put("\nstack overflow: ");
  if (what)
    put(what);
  else {
    put("fewer than ");
    put_number(MAC_STACK_RESERVE);
    put(" bytes left");
  }
  put(" (stack of ");
  put_number((unsigned long)(s->hi - s->lo));
  put(s == &main_stack ? " bytes, main thread)\n" : " bytes, a thread)\n");
  abort();
}

#if TARGET_CPU_68K
/* A stack pointer below the stack (one frame larger than what was left)
   lies in the heap. The System's stack sniffer, a VBL task on 68k, stops a
   program whose stack pointer is there with system error 28, so the report
   and abort() (the console's drawing, a SIGABRT handler) would rarely be
   seen: on the Plus and the Quadra 800 the report of bigframe was cut short
   by error 28. So the report runs on the stack itself: the stack pointer is
   set back near the stack's top (STACK_TOP_GAP below it) and
   overflow_below() is called from there. That overwrites the frames of the
   program's callers, which is safe because the program never returns: the
   report ends in abort(), and a SIGABRT handler or the console's wait for a
   key at the end runs on what is left of the stack, which is all of it.
   PowerPC has no stack sniffer (the report there runs where it is). */
#define STACK_TOP_GAP 1024
static struct __mac_stack *below_stack;

static __attribute__((noinline, noreturn)) void overflow_below(void) {
  overflow(below_stack, "the stack pointer is below the stack");
  for (;;) /* abort() does not return */
    ;
}

static __attribute__((noinline, noreturn)) void overflow_on_own_stack(struct __mac_stack *s) {
  void (*report)(void) = overflow_below;
  char *top = (char *)(((unsigned long)s->hi - STACK_TOP_GAP) & ~3UL);
  below_stack = s;
  __asm__ volatile("move.l %0, %%sp\n\tjsr (%1)" : : "a"(top), "a"(report) : "memory");
  __builtin_unreachable();
}
#endif

void __mac_stack_check(void) {
  struct __mac_stack *s = __mac_stack_current;
  const volatile unsigned long *g;
  char *sp;
  int i;
#if defined(__powerpc__)
  /* An MP task has its own bounds in its record (mp.c); this file's
     current stack is the main thread's. */
  if (__mac_mp && __mac_mp_task_stack_check())
    return;
#endif
  if (!s || !s->lo)
    return;
  sp = stack_pointer();
  if (sp < s->lo + MAC_STACK_RESERVE) {
    if (sp >= s->lo)
      overflow(s, NULL);
    else if (owner_runs(s)) {
#if TARGET_CPU_68K
      overflow_on_own_stack(s);
#else
      overflow(s, "the stack pointer is below the stack");
#endif
    }
  }
  g = (const volatile unsigned long *)s->lo;
  for (i = 0; i < GUARD_WORDS; i++)
    if (g[i] != GUARD)
      overflow(s, "the bottom of the stack was overwritten");
}

/* The Thread Manager counts free_bytes from its own stack pointer inside
   ThreadCurrentStackSpace, which lies above the one here (this function's
   frame and stack_pointer's are deeper), so sp - free_bytes is below the
   stack's real bottom. LO_MARGIN covers the difference. Measured: about 68
   bytes under Mac OS 9.2.1 for PowerPC; without a margin the guard words
   overwrote the heap block below the thread's stack, and the System stopped
   the program with an access fault (error of type 2) at its next
   allocation. 2 KiB is a safety bound, not a measurement: it leaves room for
   deeper frames inside the Thread Manager on Systems not measured (a 68k
   Thread Manager reached through the Mixed Mode Manager, for example), and
   costs only 2 KiB of a stack that is at least 11 KiB when checked. */
#define LO_MARGIN 2048

void __mac_stack_thread_start(struct __mac_stack *s, unsigned long id, unsigned long free_bytes) {
  char *sp = stack_pointer();
  s->thread = id;
  s->hi = sp + 64;
  s->lo = (char *)(((unsigned long)(sp - free_bytes) + LO_MARGIN + 3) & ~3UL);
  if (free_bytes < MAC_STACK_RESERVE + LO_MARGIN + 1024) {
    s->lo = NULL; /* too small for the reserve: not checked */
    return;
  }
  guard_stack(s);
  if (__mac_stack_config.flags & MAC_STACK_PAINT)
    paint_stack(s);
  __mac_stack_current = s;
}

/* The main thread's stack (mp.c tells the main thread by it). */
const struct __mac_stack *__mac_main_stack(void) {
  return &main_stack;
}

size_t __mac_stack_size(void) {
  struct __mac_stack *s = __mac_stack_current;
#if defined(__powerpc__)
  char *lo, *hi;
  if (__mac_mp_task_stack(&lo, &hi))
    return lo ? (size_t)(hi - lo) : 0;
#endif
  return s && s->lo ? (size_t)(s->hi - s->lo) : 0;
}

size_t __mac_stack_free(void) {
  struct __mac_stack *s = __mac_stack_current;
  char *sp = stack_pointer();
#if defined(__powerpc__)
  char *lo, *hi;
  if (__mac_mp_task_stack(&lo, &hi))
    return lo && sp > lo && sp <= hi ? (size_t)(sp - lo) : 0;
#endif
  if (!s || !s->lo || sp < s->lo + MAC_STACK_RESERVE || sp > s->hi)
    return 0;
  return (size_t)(sp - (s->lo + MAC_STACK_RESERVE));
}

size_t __mac_stack_peak(void) {
  struct __mac_stack *s = __mac_stack_current;
  const volatile unsigned long *p;
  if (__mac_mp_on_task() || !s || !s->lo || !s->painted) /* a task's is not painted */
    return 0;
  p = (const volatile unsigned long *)s->lo + GUARD_WORDS;
  while ((char *)p < s->hi && *p == PAINT)
    p++;
  return (size_t)(s->hi - (char *)p);
}

void __mac_stack_paint(void) {
  if (!__mac_mp_on_task() && __mac_stack_current && __mac_stack_current->lo)
    paint_stack(__mac_stack_current);
}

void __mac_stack_get_info(struct __mac_stack_info *out) {
  *out = info;
}

#if defined(__m68k__)
extern char __start[], __reloc_table[]; /* the image, and the size of what it needs (an absolute symbol) */
#endif

/* Sizes the main thread's stack, grows the heap and makes master pointers.
   __crt_main calls it first, before any block is allocated. */
void __mac_stack_init(void) {
  char *base = LMGetCurStackBase(), *limit = LMGetApplLimit(), *end = LMGetHeapEnd();
  unsigned long have = (unsigned long)(base - limit), want, room, most;
  int asked = __mac_stack_config.magic == MAC_STACK_MAGIC && __mac_stack_config.size;
  long attr;
  ThreadID id;
  int i;
#if defined(__m68k__)
  /* start.S is done with the list of the image's pointers, which is the end of
     CODE 1: a tenth of a large program. Its memory becomes the heap's. */
  Handle code = GetResource('CODE', 1);
  if (code) {
    char *at = StripAddress(*code), *image = StripAddress(__start);
    if (image >= at && image - at <= 16)
      SetHandleSize(code, (Size)(image - at + (long)&__reloc_table));
  }
#endif
  thread_manager = __mac_gestalt(gestaltThreadMgrAttr, &attr) == noErr && (attr & (1L << MANAGER_BIT));
  if (thread_manager && GetCurrentThread(&id) == noErr)
    main_stack.thread = id;
  want = asked ? __mac_stack_config.size : (unsigned long)MAC_STACK_DEFAULT;
  info.system_size = have;
  info.asked = want;
  if (want > have) {
    room = limit > end ? (unsigned long)(limit - end) : 0;
    most = asked ? (room > MIN_HEAP ? room - MIN_HEAP : 0) : room / 4;
    if (want - have > most) {
      want = have + most;
      info.error = memFullErr;
    }
    if (want - have >= 16) {
      SetApplLimit((Ptr)((unsigned long)(base - want) & ~15UL));
      if (MemError() != noErr) {
        info.error = MemError();
        SetApplLimit(limit);
      }
    }
  }
  /* MaxApplZone came with the 128K ROM. On the 64K ROM the heap grows as
     blocks are allocated, up to the limit set above. */
  if (TrapAvailable(0xA063 /* _MaxApplZone */))
    MaxApplZone();
  for (i = 0; i < MASTERS; i++)
    MoreMasters();
  main_stack.lo = (char *)(((unsigned long)LMGetApplLimit() + 3) & ~3UL);
  main_stack.hi = base;
  info.given = (unsigned long)(base - main_stack.lo);
  guard_stack(&main_stack);
  if (__mac_stack_config.flags & MAC_STACK_PAINT)
    paint_stack(&main_stack);
  __mac_stack_current = &main_stack;
  if (asked && info.error) {
    put("stack: ");
    put_number(info.asked);
    put(" bytes asked for, ");
    put_number(info.given);
    put(" given (the partition is too small)\n");
  }
}
