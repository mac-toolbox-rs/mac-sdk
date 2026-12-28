/* malloc's memory (macmem.h): one pool taken at start-up, shared by every
 * thread, and overflow memory that only the main thread takes.
 *
 * The plan (__mac_mem_plan, at start-up after MaxApplZone). The program's
 * __mac_memory_config, which the linker resolved (MEMC_LINKED), says how big
 * the pool should be (pool, at least pool_min), how much of the heap the
 * Toolbox keeps (toolbox), and how many thread stacks and MP proxies to leave
 * room for. The room is what MaxBlock says after MaxApplZone, never what the
 * SIZE resource says (System 3 has no partitions and ignores it). When the
 * partition is bigger than needed, a program that declared its sizes gives
 * the pool half of the extra (MEMC_POOL_FIXED: none); an undeclared one
 * leaves it in the heap, for thread stacks (which only the heap can hold)
 * and the Toolbox. When it is smaller, fewer thread stacks are left room
 * for, then fewer proxies, then the pool shrinks to pool_min; a program that
 * declared its sizes then shows an alert (memalert.c) and quits, an
 * undeclared one shrinks quietly. Without MEMC_LINKED (an older linker) the
 * defaults apply, with no threads counted.
 *
 * The pool is one NewPtr, the first nonrelocatable block after the master
 * pointers, so it lies at the bottom of the heap and never splits it.
 *
 * The allocator. Boundary tags with an 8-byte header (prev_size, size and two
 * flags: this block in use, the one before in use), 8-byte payloads, blocks of
 * 16 bytes or more. Free lists: 28 power-of-two classes of 4 lists each, with
 * a bit map of the lists that are not empty. A request takes the best fit
 * among the first blocks of its own list, else of the first list above it. A
 * block of 64 KiB or more is cut from the high end of the free block it
 * takes, so small blocks stay together at its low end. Two arenas with lists
 * of their own: 0 is the pool, 1 all overflow chunks; a request tries arena
 * 0 first, so chunks drain and are given back. realloc grows into a free block that follows, else
 * into the free block before it (moving the data), and shrinks in place; a
 * failed realloc leaves the old block as it was. free finds a block's arena
 * by its address: the pool's range, the chunk table, else the list of
 * dedicated blocks. Nothing here returns an error by aborting: every failure
 * is NULL with ENOMEM. Interrupt-level code (completion routines, VBL and
 * Time Manager tasks) must not call malloc or free.
 *
 * Threads. In MP mode (mp.h) the lists are under one low-level lock; outside
 * it the threads are cooperative and need none. Only the main thread (and the
 * cooperative threads, and code outside MP mode) may call the Memory Manager.
 * A request that neither arena can meet:
 *   - on the main thread, or outside MP mode, gets memory at once: a block of
 *     64 KiB or more a dedicated block (TempNewHandle, locked, given back
 *     when freed); anything else an overflow chunk of temporary memory; with
 *     no temporary memory at all (the Plus, System 6), a chunk of the heap (a
 *     handle moved to the heap's top and locked), only while the heap keeps
 *     the Toolbox's reserve;
 *   - on an MP task waits until the main thread has added memory, and then
 *     gets its block. The task puts a waiter record (on its stack) on a
 *     list, under the lock and after one more look at both arenas, calls
 *     WakeUpProcess once, unless another waiter has called it since the
 *     main thread's last service (so that a main thread asleep in WaitNextEvent
 *     serves it at once rather than when its sleep ends: without it a
 *     waiting call took a median of 247 ms beside a 15-tick event loop and
 *     the task was held up to 8.7 s by a 120-tick one, memory2 runs
 *     os9-rvI0m2b-2, os9-rvI0m2s120-1), and blocks on its MP semaphore
 *     (mp.c's futex). It does not spin and does not call WakeUpProcess
 *     again: that call from a task does not come back until the main
 *     thread yields, and the first review's wake storm came from calling
 *     it at every miss of a task that went on running. Here there is at
 *     most one call per turn of the main thread, however many tasks wait
 *     (with a call per wait, 8 tasks failing in a loop at overflow_max
 *     slowed main's 1.4 s of fixed work to 133% in 2 of 9 runs, fix2 runs
 *     os9-rvX8-Q1, os9-rvX8-C3; without any call 0 of 8; with one call
 *     per turn 0 of 13, os9-rvX8-G1..10, -Z1..3). The
 *     main thread serves the list in __mac_pool_service, which runs at
 *     every wait it makes inside the library (a lock, a condition
 *     variable, join, once, a routed call, sleep, sched_yield, a socket,
 *     reading the console window) and so at each turn of an event loop
 *     that calls sched_yield, as the framework's does, and in every
 *     GetNextEvent and WaitNextEvent call the program or the Toolbox
 *     makes (mp.c patches them): an event loop that calls only the
 *     Toolbox, ModalDialog, alerts and Standard File serve waiters too
 *     (before the patches they did not: memory2 run os9-rvW15-1, w-heap
 *     run H3-modal-4). Main does not serve while it computes, nor while
 *     it tracks the mouse without an event call (a StillDown loop;
 *     MenuSelect and DragWindow make event calls on Mac OS 9 and serve).
 *     Serving: first it raises the low-water mark for the request, then
 *     for each waiter that was there when the turn began, oldest first,
 *     it takes the block from the arenas, else adds memory for it (a
 *     chunk of the headroom's size, so that the task's next requests fit
 *     too, or a dedicated block for a request larger than the headroom;
 *     after a failure it gives back the chunks that are wholly free and
 *     tries once more, and a chunk's request may still get a dedicated
 *     block) and takes the block itself, so no other thread can take the
 *     new memory first; the waiter gets the finished block and is
 *     signalled. A task that waits again at once is served at the next
 *     turn, after the headroom has been added. A waiter fails, NULL with
 *     ENOMEM, only when the main thread found no memory for it anywhere
 *     (temporary memory short of keep_free, overflow_max reached, no
 *     chunk slot and no dedicated block); each waiter is tried on its
 *     own, so one that cannot be met does not make the others fail. A
 *     free (on any thread) while tasks wait gives the freed memory to the
 *     oldest waiter it fits, at once, without the main thread. A task's
 *     miss fails at once, without waiting, only when no memory can come:
 *     MEMC_NO_OVERFLOW, or a request larger than overflow_max. It is
 *     never a deadlock, because every wait of the main thread inside the
 *     library serves the waiters. Measured on Mac OS 9 in QEMU (fix2 runs
 *     os9-rvI*-Z1..5, rv.c of memory2: one task making bursts of 40 x 200
 *     KB): with main in a sched_yield + WaitNextEvent(15 ticks) loop and no
 *     other thread busy, a waiting call returns after a median of
 *     0.19-0.21 ms (max 6 ms) and an 8 MB burst takes 15-29 ms (120 ticks:
 *     0.23-0.26 ms, 28-39 ms); beside one compute-bound task the median is
 *     43-48 ms, beside four 69-80 ms (max 106-114 ms), the busy tasks
 *     leaving main 5-8 turns a second. Beside one task the longest wait
 *     was 60-77 ms in 3 of 5 runs and 319 and 735 ms in the other two,
 *     which the runner's stalls below explain: with a 60 s poll it was
 *     62-72 ms in 3 of 3 (os9-rvI1m2b-P1..3). With main computing 3 s
 *     without a wait, the waiters return 4-7 ms after its first wait
 *     (os9-rvS*).
 *     (The 1-2 s outliers of earlier runs were the test runner: it saves
 *     the guest's RAM every 4 s, which stalls the emulated machine's I/O
 *     for 0.3-1.8 s; with a 60 s poll main's longest turn was 15 ms, on
 *     this library and on 085250f alike, fix2 runs os9-gapc0-P60,
 *     os9-gapc0base-P60, os9-rvC0-P60.)
 *     (MEMC_POOL_FIXED only keeps the pool's size: overflow still comes,
 *     so a task waits for it.)
 * In MP mode the main thread also keeps memory ahead of the tasks: at each
 * wait, and in pthread_create before a new thread starts, it adds chunks
 * while the free memory is below the low-water mark (an eighth of the pool,
 * at least 64 KiB; raised to 512 KiB for each running MP thread and 64 KiB
 * more, or to twice the largest block a task asked for in the last 3
 * seconds, of which 8 MiB count, at most half of overflow_max), or no free
 * block holds 256 KiB
 * (while MP threads run) or such a large request, so that waits are rare. A
 * chunk that is wholly free goes back: outside MP mode at once; in MP mode
 * once it has been free and unused for a second, the headroom no longer
 * needs it and no task waits. Temporary memory
 * is shared with the other programs: the library never holds more than
 * overflow_max of it (by default half of what was free at launch) and never
 * takes it when that would leave less than keep_free (an eighth, at least
 * 128 KiB).
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <Gestalt.h>
#include <LowMem.h>
#include <MacMemory.h>
#include <Events.h>
#include <SegLoad.h>
#if defined(__powerpc__)
#include <Multiprocessing.h>
#endif
#include <macmem.h>
#include <macstack.h>
#include "macos.h"
#include "mp.h"

#pragma clang diagnostic ignored "-Wuser-defined-warnings"

/* route.h renames write; the report below runs on the main thread. */
#undef write
ssize_t write(int fd, const void *buf, size_t n);

/* ---- the defaults (bytes) ---- */
#if TARGET_CPU_PPC
#define D_POOL (512UL * 1024)
#define D_POOL_MIN (128UL * 1024)
#define D_TOOLBOX (128UL * 1024)
#define PER_STACK 4096UL
#else
#define D_POOL (192UL * 1024)
#define D_POOL_MIN (64UL * 1024)
#define D_TOOLBOX (64UL * 1024)
#define PER_STACK 10240UL
#endif
#define D_THREAD_STACK (64UL * 1024)
#define PROXY_COST 51200UL
#define MP_POOL_MIN (64UL * 1024)
/* The Memory Manager's own bytes for the pool's block (its header), so that
   the heap keeps all of its reserve after it. */
#define MM_SLACK 64UL

/* ---- blocks ---- */
#define INUSE 1UL
#define PINUSE 2UL
#define FLAGS 3UL
#define HDR 8UL
#define MINBLOCK 16UL
/* 28 power-of-two classes of 4 lists each (by the next two bits of the
   size), with a bit map of the lists that are not empty. */
#define NCLASSES 28
#define NBINS (NCLASSES * 4)
#define NMAP ((NBINS + 31) / 32)
#define HIGH_CUT (64UL * 1024)

struct block {
  size_t prev_size;
  size_t head;        /* size | flags */
  struct block *next; /* free blocks only */
  struct block *prev;
};

#define SIZE(b) ((b)->head & ~FLAGS)
#define NEXT(b) ((struct block *)((char *)(b) + SIZE(b)))
#define PAYLOAD(b) ((void *)((char *)(b) + HDR))
#define BLOCK(p) ((struct block *)((char *)(p) - HDR))

struct arena {
  struct block *bins[NBINS];
  uint32_t map[NMAP]; /* bit i: bins[i] is not empty */
  size_t free;        /* free bytes (block sizes) */
};
static struct arena arenas[2];

/* ---- overflow ---- */
#if TARGET_CPU_PPC
#define NCHUNKS 64
#else
#define NCHUNKS 32
#endif
#define CHUNK_MIN (256UL * 1024)
#define CHUNK_MAX (2UL * 1024 * 1024)
#define HEAP_CHUNK_MIN (64UL * 1024)
/* With less temporary memory than this at launch, chunks are small. */
#define SMALL (4UL * 1024 * 1024)
/* In MP mode a chunk that is wholly free and unused goes back after
   IDLE_TICKS, unless the tasks' headroom needs it. */
#define IDLE_TICKS 60  /* 1 second */
/* The free memory the main thread keeps for each running MP thread, and
   once for all, and the one free block it keeps while any runs (a thread's
   first allocations come before the main thread can react: mpcore's six
   threads each take up to 196 KB in their first iteration; the threads
   test's worker takes 256 KB in 4 KB blocks and then one of 256 KiB). It
   is temporary memory, outside the partition, held while threads run. */
#define THREAD_HEADROOM (512UL * 1024)
#define HEADROOM_SLACK (64UL * 1024)
#define THREAD_BLOCK (256UL * 1024)
/* The tasks' large requests set the headroom for BIG_TICKS after the last. */
#define BIG_TICKS 180  /* 3 seconds */
#define BIG_MIN (16UL * 1024)
/* No headroom for more than this: a larger request waits for a block of its
   own. A compiler that read a 137 MB file had 274 MB more kept for the next. */
#define BIG_MAX (8UL * 1024 * 1024)
enum { C_NONE = 0, C_TEMP = 1, C_HEAP = 2 };

/* A chunk's memory is a locked handle: temporary memory, or (without
   temporary memory) a handle of the application heap moved to its top with
   MoveHHi, so that it splits no free space below it. */
struct chunk {
  char *lo, *hi;          /* the arena's range: the first block to the end */
  Handle h;
  unsigned long bytes;    /* what was taken */
  unsigned long taken;    /* TickCount when taken */
  unsigned long free_since; /* TickCount when first seen wholly free and unused; 0: not */
  volatile unsigned long uses; /* blocks taken from it (any thread) */
  unsigned long uses_seen;     /* uses at the main thread's last look */
  int kind;
};
static struct chunk chunks[NCHUNKS];

/* A dedicated block: its header just before the payload. */
struct ded {
  struct ded *next;
  Handle h;               /* temporary memory, or a heap handle at the heap's top */
  size_t size;            /* the payload's bytes */
};
static struct ded *deds;          /* live */
static struct ded *deds_freed;    /* freed by a task, for the main thread */

/* ---- state ---- */
static char *pool_lo, *pool_hi;   /* arena 0's range */
static int have_temp;
/* The address bits of a master pointer: in 24-bit mode (the Plus, System 6,
   System 7 with 32-bit addressing off) its high byte holds the handle's
   flags, which a pointer into the block must not carry. */
static uintptr_t addr_mask = ~(uintptr_t)0;
/* low_water: the free memory the main thread keeps for the tasks in MP mode
   (base_low_water, raised to twice the tasks' largest recent request). */
static unsigned long low_water, base_low_water, keep_free, overflow_max;
/* The largest request of BIG_MIN or more an MP task made lately, a count of
   such requests (the main thread notes when it changes), and when it last
   changed. */
static volatile unsigned long big_seen, big_count;
/* MP threads running (mp.c tells). */
static volatile unsigned long threads_running;
static unsigned long big_count_seen, big_tick;
static unsigned long held;        /* bytes of chunks and dedicated blocks */
static unsigned long toolbox_reserve;
static uint16_t flags;
static int mp_ok;
/* Set when the main thread has something to do (__mac_pool_service). */
static volatile long attention;
static volatile unsigned long live_bytes;
/* Set when the pool gave NULL; the exit report says so (exit.c). */
int __mac_pool_failed;
static struct __mac_memory_info info;
/* Kept for tests written before the pool: [0] chunks asked for, [1] of them
   by MP tasks (always 0: a task never asks), [2] got. */
volatile long __mac_heap_grows[3];

/* An MP task that waits for memory: a record on its stack, on the list
   "waiters" (oldest first) until it is served or fails. Only the thread
   that takes it off the list (under the lock) touches it after that, and
   only to set payload and state and to signal; the task then returns and
   the record is gone. id tells a record from a later one at the same
   address (the main thread drops the lock while it adds memory). */
enum { W_WAITING = 0, W_SERVED = 1, W_FAILED = 2 };
struct waiter {
  struct waiter *next;
  size_t n, align, size, need;   /* malloc's arguments, the block size, the block to take */
  void *payload;                 /* the finished block (W_SERVED) */
  unsigned long id;
  unsigned long pass;            /* the main thread's last pass that tried to add memory for it */
  volatile uint32_t state;
};
#if defined(__powerpc__)
static struct waiter *waiters;
static unsigned long waiter_ids, pass_no;
#endif
static volatile unsigned long nwaiters;
/* Wait counts (__mac_pool_wait_info): see there. */
static volatile unsigned long w_stats[8];

#if defined(__powerpc__)
/* The low-level lock, and a count of the threads waiting for it: a
   thread that unlocks while others wait yields once, so that a waiter
   gets the lock rather than the unlocker again (with the plain lock a
   single malloc waited up to 1.3 s under four tasks, reviewer's
   os9-atk1c-1; a ticket lock made every call a task switch, fixer's
   os9-atk1c-1: an eighth of the calls and 0.54 s waits). The main
   thread goes first: while it waits for the lock (main_wants) the tasks
   do not take it, as they would one after another for as long as they
   allocate (four tasks that connected and closed without a pause and one
   that kept asking for memory kept it out of the lock, and so out of the
   pool's service, for good: a-exit xqN, diagnostic run D27-xqN). */
static volatile long pool_lock_word;
static volatile uint32_t lock_waiters, main_wants;
static void pool_lock(void) {
  int task = -1, i;
  if (__atomic_load_n(&main_wants, __ATOMIC_ACQUIRE) && (task = __mac_mp_on_task()))
    while (__atomic_load_n(&main_wants, __ATOMIC_ACQUIRE))
      MPYield();
  if (!__atomic_exchange_n(&pool_lock_word, 1, __ATOMIC_ACQUIRE))
    return;
  if (task < 0)
    task = __mac_mp_on_task();
  __atomic_fetch_add(&lock_waiters, 1, __ATOMIC_RELAXED);
  if (!task)
    __atomic_store_n(&main_wants, 1, __ATOMIC_RELEASE);
  for (;;) {
    for (i = 0; i < 64 && __atomic_load_n(&pool_lock_word, __ATOMIC_RELAXED); i++)
      ;
    if (!(task && __atomic_load_n(&main_wants, __ATOMIC_ACQUIRE)) &&
        !__atomic_exchange_n(&pool_lock_word, 1, __ATOMIC_ACQUIRE))
      break;
    MPYield();
  }
  if (!task)
    __atomic_store_n(&main_wants, 0, __ATOMIC_RELEASE);
  __atomic_fetch_sub(&lock_waiters, 1, __ATOMIC_RELAXED);
}
static void pool_unlock(void) {
  __mac_ll_unlock(&pool_lock_word);
  if (__atomic_load_n(&lock_waiters, __ATOMIC_RELAXED))
    MPYield();
}
#define LOCK() do { if (__mac_mp) pool_lock(); } while (0)
#define UNLOCK() do { if (__mac_mp) pool_unlock(); } while (0)
#define ON_TASK() __mac_mp_on_task()
#else
#define LOCK() do { } while (0)
#define UNLOCK() do { } while (0)
#define ON_TASK() 0
#endif

#define TEMP_BITS ((1L << 4) | (1L << 5) | (1L << 6))

/* ---- the lists ---- */

static int bin_of(size_t size) {
  unsigned long s = (unsigned long)size >> 4;
  int k = 0, sub;
  while ((s >> k) > 1 && k < NCLASSES - 1)
    k++;
  /* the two bits after the leading one (fewer in the first classes) */
  sub = k >= 2 ? (int)((s >> (k - 2)) & 3) : (int)((s - (1UL << k)) << (2 - k)) & 3;
  return 4 * k + sub;
}

static void map_set(struct arena *a, int i) {
  a->map[i >> 5] |= 1UL << (i & 31);
}

static void map_clear(struct arena *a, int i) {
  a->map[i >> 5] &= ~(1UL << (i & 31));
}

/* The first list after i that is not empty, or -1. */
static int next_bin(const struct arena *a, int i) {
  int w;
  uint32_t m;
  i++;
  if (i >= NBINS)
    return -1;
  w = i >> 5;
  m = a->map[w] & (0xFFFFFFFFUL << (i & 31));
  for (;;) {
    if (m)
      return (w << 5) + __builtin_ctz(m);
    if (++w >= NMAP)
      return -1;
    m = a->map[w];
  }
}

static void unlink_free(struct arena *a, struct block *b) {
  if (b->prev) {
    b->prev->next = b->next;
  } else {
    int i = bin_of(SIZE(b));
    a->bins[i] = b->next;
    if (!b->next)
      map_clear(a, i);
  }
  if (b->next)
    b->next->prev = b->prev;
  a->free -= SIZE(b);
}

static void link_free(struct arena *a, struct block *b) {
  int i = bin_of(SIZE(b));
  b->prev = NULL;
  b->next = a->bins[i];
  if (b->next)
    b->next->prev = b;
  a->bins[i] = b;
  map_set(a, i);
  a->free += SIZE(b);
}

/* Marks b (size bytes) free, with its tag in the next block. */
static void make_free(struct arena *a, struct block *b, size_t size, size_t pinuse) {
  struct block *n;
  b->head = size | pinuse;
  n = NEXT(b);
  n->prev_size = size;
  n->head &= ~PINUSE;
  link_free(a, b);
}

/* Makes n bytes at p (8-byte aligned) one free block of arena a; gives the
   first block. The last 8 bytes are an empty block in use, which no merge
   runs past. */
static struct block *add_range(struct arena *a, void *p, size_t n) {
  struct block *b = p, *end;
  n &= ~7UL;
  end = (struct block *)((char *)p + n - HDR);
  end->head = INUSE;
  b->prev_size = 0;
  make_free(a, b, n - HDR, PINUSE);
  return b;
}

/* How many blocks of a list are looked at for the best fit. */
#define FIT_LOOK 16

/* A free block of arena a that holds size bytes, or NULL: the best fit
   among the first FIT_LOOK blocks of the request's own list (its blocks may
   be smaller than the request), else of the first list above it that is not
   empty (all of its blocks hold the request). */
static struct block *find_fit(const struct arena *a, size_t size) {
  int i = bin_of(size), n;
  struct block *b, *best = NULL;
  for (b = a->bins[i], n = 0; b && n < FIT_LOOK; b = b->next, n++)
    if (SIZE(b) >= size && (!best || SIZE(b) < SIZE(best))) {
      best = b;
      if (SIZE(b) == size)
        break;
    }
  if (best)
    return best;
  {
    int j = next_bin(a, i);
    if (j < 0) {
      /* nothing above: the rest of the request's own list */
      for (; b; b = b->next)
        if (SIZE(b) >= size)
          return b;
      return NULL;
    }
    i = j;
  }
  for (b = a->bins[i], n = 0; b && n < FIT_LOOK; b = b->next, n++)
    if (!best || SIZE(b) < SIZE(best))
      best = b;
  return best;
}

/* Takes a block of size bytes from arena a, or NULL. */
static struct block *take(struct arena *a, size_t size) {
  struct block *b = find_fit(a, size);
  size_t have;
  if (!b)
    return NULL;
  have = SIZE(b);
  unlink_free(a, b);
  if (have - size < MINBLOCK) {
    b->head |= INUSE;
    NEXT(b)->head |= PINUSE;
    return b;
  }
  if (size >= HIGH_CUT) {
    /* the high end: the low part stays free */
    struct block *hi = (struct block *)((char *)b + have - size);
    make_free(a, b, have - size, b->head & PINUSE);
    hi->head = size | INUSE; /* the block before is free */
    NEXT(hi)->head |= PINUSE;
    return hi;
  }
  b->head = size | INUSE | (b->head & PINUSE);
  make_free(a, NEXT(b), have - size, PINUSE);
  return b;
}

/* Frees block b of arena a, merging it with free neighbours. */
static void give(struct arena *a, struct block *b) {
  size_t size = SIZE(b);
  struct block *n = NEXT(b);
  if (!(n->head & INUSE)) {
    unlink_free(a, n);
    size += SIZE(n);
  }
  if (!(b->head & PINUSE)) {
    struct block *p = (struct block *)((char *)b - b->prev_size);
    unlink_free(a, p);
    size += SIZE(p);
    b = p;
  }
  make_free(a, b, size, b->head & PINUSE);
}

static size_t block_size(size_t n) {
  size_t s = (n + HDR + 7) & ~7UL;
  return s < MINBLOCK ? MINBLOCK : s;
}

/* The chunk that holds p, or NULL. */
static struct chunk *chunk_of(const void *p) {
  int i;
  for (i = 0; i < NCHUNKS; i++)
    if (chunks[i].kind && (const char *)p >= chunks[i].lo && (const char *)p < chunks[i].hi)
      return &chunks[i];
  return NULL;
}

/* The arena of a block address, or NULL (a dedicated block or unknown). */
static struct arena *arena_of(const void *p) {
  if ((const char *)p >= pool_lo && (const char *)p < pool_hi)
    return &arenas[0];
  if (info.chunks && chunk_of(p))
    return &arenas[1];
  return NULL;
}

static int chunk_free(const struct chunk *c) {
  const struct block *b = (const struct block *)c->lo;
  return !(b->head & INUSE) && SIZE(b) == (size_t)(c->hi - c->lo) - HDR;
}

static void count_live(long delta) {
  live_bytes += (unsigned long)delta;
  if (live_bytes > info.peak_live)
    info.peak_live = live_bytes;
}

/* ---- the Memory Manager side (main thread, or outside MP mode) ---- */

static unsigned long ticks(void) {
  return (unsigned long)TickCount();
}

/* The size of the biggest block that the heap can give now: MaxBlock. The
   64K ROM of the Mac 128K and 512K does not have it (nor MoveHHi and
   MaxApplZone). There the heap still grows up to its limit when a block
   asks for it, and the space up to there is one block at least; 1 KB of it
   stays for the block's header and the zone's trailer. */
static unsigned long max_block(void) {
#if TARGET_CPU_68K
  if (!TrapAvailable(0xA061 /* _MaxBlock */)) {
    unsigned long end = (unsigned long)LMGetHeapEnd(), limit = (unsigned long)LMGetApplLimit();
    return limit > end + 1024 ? limit - end - 1024 : 0;
  }
#endif
  return (unsigned long)MaxBlock();
}

/* Moves an unlocked block to the top of the heap, where the ROM can. */
static void move_high(Handle h) {
#if TARGET_CPU_68K
  if (!TrapAvailable(0xA064 /* _MoveHHi */))
    return;
#endif
  MoveHHi(h);
}

static unsigned long temp_free(void) {
  return have_temp ? (unsigned long)TempFreeMem() : 0;
}

/* The address of a locked handle's block, without the flags. */
static char *handle_base(Handle h) {
  return (char *)((uintptr_t)*h & addr_mask);
}

/* Temporary memory of n bytes, locked, within the limits; NULL otherwise. */
/* Tells if n more bytes of overflow (temporary memory or heap) stay within
   overflow_max. */
static int cap_ok(unsigned long n) {
  if (flags & MEMC_NO_OVERFLOW)
    return 0;
  return overflow_max == 0xFFFFFFFFUL || (held <= overflow_max && n <= overflow_max - held);
}

/* segment.c sets it once a segment is in: frees code that is not in use
   until a block of n bytes fits in temporary memory; 0 when it freed none. */
unsigned long (*__mac_memory_reclaim)(unsigned long n);
/* The same for code that was read ahead of its use and has not been called:
   before another program starts, which cannot ask for it (spawn.c). */
void (*__mac_memory_unread)(void);
#ifdef __m68k__
extern const unsigned long __mac_segment_config[] __attribute__((weak)); /* segment68.c */
#endif

static Handle temp_take(unsigned long n) {
  OSErr err;
  Handle h;
  if (!have_temp || !cap_ok(n))
    return NULL;
  if (temp_free() < n + keep_free &&
      (!__mac_memory_reclaim || !__mac_memory_reclaim(n + keep_free) || temp_free() < n + keep_free)
#ifdef __m68k__
      /* A small Mac: rather take from what the next program would want than
         fail. The rest is for a segment or two (segment68.c). */
      && temp_free() < n + 96 * 1024UL
#endif
  )
    return NULL;
  h = TempNewHandle((Size)n, &err);
  if ((!h || err != noErr) && __mac_memory_reclaim && __mac_memory_reclaim(n))
    h = TempNewHandle((Size)n, &err);
  if (!h || err != noErr)
    return NULL;
  HLock(h);
  return h;
}

/* A block of the heap of n bytes, if the heap keeps its reserve after it:
   a handle moved to the top of the heap and locked, so that it leaves no
   island below the Toolbox's later blocks. Only without temporary memory
   (the Plus, System 6): with it the Toolbox heap is never used for
   overflow. */
static Handle heap_take(unsigned long n) {
  unsigned long mb;
  Handle h;
  if (have_temp || !cap_ok(n))
    return NULL;
  mb = max_block();
  if (mb < n || mb - n < toolbox_reserve)
    return NULL;
  h = NewHandle((Size)n);
  if (!h)
    return NULL;
  move_high(h);
  HLock(h);
  return h;
}

static void note_held(long delta) {
  held += (unsigned long)delta;
  info.overflow_held = held;
  if (held > info.overflow_peak)
    info.overflow_peak = held;
}

/* Adds an overflow chunk for a block of size bytes; gives 1 when added. */
static int grow_chunk(size_t size) {
  unsigned long n = CHUNK_MIN, pool = (unsigned long)(pool_hi - pool_lo);
  int slot, heap = 0;
  Handle h = NULL;
  char *at, *end;
  struct chunk *c;
  for (slot = 0; slot < NCHUNKS && chunks[slot].kind; slot++)
    ;
  if (slot == NCHUNKS)
    return 0;
  __mac_heap_grows[0]++;
  if (info.temp_free_start < SMALL)
    n = CHUNK_MIN / 4;                  /* a small Mac */
  else if (pool / 4 > n)
    n = pool / 4;
  if (n > CHUNK_MAX)
    n = CHUNK_MAX;
  if (pool / 16 > n)
    n = pool / 16; /* a large pool: NCHUNKS chunks can then double it */
  if (held / 8 > n)
    n = held / 8; /* so that NCHUNKS chunks are enough for any program */
  if (low_water > n && __mac_mp)
    n = low_water; /* the tasks' headroom in one chunk */
  if (size + 64 > n)
    n = size + 64;
  n = (n + 0xFFFFUL) & ~0xFFFFUL;
  h = temp_take(n);
  if (!h && have_temp) {
    /* the headroom's size did not fit (the cap, or keep_free): a chunk no
       bigger than the request */
    unsigned long least = (size + 64 + 0xFFFFUL) & ~0xFFFFUL;
    if (least < n) {
      n = least;
      h = temp_take(n);
    }
  }
  if (!h) {
    /* a chunk of the heap (no temporary memory): no bigger than needed */
    n = size + 64 > HEAP_CHUNK_MIN ? size + 64 : HEAP_CHUNK_MIN;
    h = heap_take(n);
    if (!h)
      return 0;
    heap = 1;
  }
  {
    char *base = handle_base(h);
    at = (char *)(((uintptr_t)base + 7) & ~(uintptr_t)7);
    end = (char *)(((uintptr_t)base + n) & ~(uintptr_t)7);
  }
  c = &chunks[slot];
  c->h = h;
  c->bytes = n;
  c->taken = ticks();
  c->free_since = 0;
  LOCK();
  c->uses = 0;
  c->uses_seen = 0;
  c->lo = at;
  c->hi = end;
  add_range(&arenas[1], at, (size_t)(c->hi - at));
  c->kind = heap ? C_HEAP : C_TEMP;
  info.chunks++;
  UNLOCK();
  note_held((long)n);
  info.grows++;
  __mac_heap_grows[2]++;
  attention = 1;
  return 1;
}

/* A dedicated block for n bytes at a multiple of align; NULL when none. */
static void *ded_alloc(size_t n, size_t align) {
  unsigned long bytes;
  Handle h;
  char *base, *payload;
  struct ded *d;
  if (align < 8)
    align = 8;
  if (n > 0x7FFFFFFFUL - align - sizeof *d - 8)
    return NULL;
  bytes = n + sizeof *d + align;
  h = temp_take(bytes);
  if (!h && !(h = heap_take(bytes)))
    return NULL;
  base = handle_base(h);
  payload = (char *)(((uintptr_t)base + sizeof *d + align - 1) & ~(uintptr_t)(align - 1));
  d = (struct ded *)payload - 1;
  d->h = h;
  d->size = n;
  LOCK();
  d->next = deds;
  deds = d;
  count_live((long)n);
  UNLOCK();
  note_held((long)bytes);
  info.grows++;
  return payload;
}

static void ded_dispose(struct ded *d) {
  unsigned long bytes = (unsigned long)GetHandleSize(d->h);
  DisposeHandle(d->h);
  note_held(-(long)bytes);
  info.returns++;
}

/* The dedicated block whose payload is p, taken out of the list (under the
   lock), or NULL. */
static struct ded *ded_take(const void *p) {
  struct ded **l;
  for (l = &deds; *l; l = &(*l)->next)
    if ((const void *)(*l + 1) == p) {
      struct ded *d = *l;
      *l = d->next;
      return d;
    }
  return NULL;
}

static struct ded *ded_find(const void *p) {
  struct ded *d;
  for (d = deds; d; d = d->next)
    if ((const void *)(d + 1) == p)
      return d;
  return NULL;
}

/* Tells if arena a has a free block of size bytes (under the lock). */
static __attribute__((unused)) int fits(const struct arena *a, size_t size) {
  return find_fit(a, size) != NULL;
}

/* The tasks' headroom (MP mode, main thread): the base; or THREAD_HEADROOM
   for each running MP thread, or twice the tasks' largest request of the
   last BIG_TICKS, whichever is more, at most half the cap. */
static __attribute__((unused)) void set_low_water(unsigned long now) {
  unsigned long lw = base_low_water, big;
  if (big_count != big_count_seen) {
    big_count_seen = big_count;
    big_tick = now;
  } else if (big_seen && now - big_tick >= BIG_TICKS) {
    big_seen = 0;
  }
  big = big_seen;
  {
    unsigned long cap = overflow_max == 0xFFFFFFFFUL ? 8 * CHUNK_MAX : overflow_max / 2;
    unsigned long want_lw = 2 * big;
    unsigned long th = threads_running ? threads_running * THREAD_HEADROOM + HEADROOM_SLACK : 0;
    if (th > want_lw)
      want_lw = th;
    if (want_lw > cap)
      want_lw = cap;
    if (want_lw > lw)
      lw = want_lw;
  }
  low_water = lw;
}

/* Gives back the chunks that are wholly free (main thread). Outside MP mode
   at once. In MP mode once free and unused for IDLE_TICKS, so that a chunk
   the main thread added for a task's miss is still there when the task
   tries again, and only when the tasks' headroom does not need it (it drops
   as their threads end and BIG_TICKS after their last large request). */
static int return_chunks(unsigned long now, int force) {
  int i, n = 0;
  for (i = 0; i < NCHUNKS; i++) {
    struct chunk *c = &chunks[i];
    int give_back = 0;
    if (!c->kind)
      continue;
    LOCK();
    if (c->uses != c->uses_seen) {
      c->uses_seen = c->uses;
      c->free_since = 0;
    }
    if (chunk_free(c)) {
      unsigned long idle, payload = (unsigned long)(c->hi - c->lo) - HDR;
      if (!c->free_since)
        c->free_since = now ? now : 1;
      idle = now - c->free_since;
      if (force) {
        /* a waiter's memory could not be added: give it all back first */
        unlink_free(&arenas[1], (struct block *)c->lo);
        c->kind = C_NONE;
        info.chunks--;
        give_back = 1;
      } else if (__mac_mp && nwaiters) {
        /* a task waits: the chunk may be what it needs */
      } else if (__mac_mp && idle < IDLE_TICKS) {
        /* not yet: a request may come back for it */
      } else if (__mac_mp && arenas[0].free + arenas[1].free - payload < low_water) {
        /* the tasks' headroom */
      } else {
        unlink_free(&arenas[1], (struct block *)c->lo);
        c->kind = C_NONE;
        info.chunks--;
        give_back = 1;
      }
    } else {
      c->free_since = 0;
    }
    UNLOCK();
    if (give_back) {
      DisposeHandle(c->h);
      c->h = NULL;
      note_held(-(long)c->bytes);
      info.returns++;
      n++;
    }
  }
  return n;
}

void __mac_pool_free(void *p);

/* ---- blocks for callers and for waiters ---- */

/* A block of size bytes from either arena, or NULL (under the lock). */
static struct block *take_locked(size_t size) {
  struct block *b = take(&arenas[0], size);
  if (!b && info.chunks) {
    b = take(&arenas[1], size);
    if (b) {
      struct chunk *c = chunk_of(b);
      if (c)
        c->uses++;
    }
  }
  if (b)
    count_live((long)SIZE(b));
  return b;
}

/* The payload of block b, taken for a request of size bytes (block_size)
   at a multiple of align: the aligned payload, with a free block of
   MINBLOCK at least in front (under the lock). */
static void *finish_locked(struct block *b, size_t size, size_t align) {
  if (align > 8) {
    uintptr_t at = ((uintptr_t)PAYLOAD(b) + MINBLOCK + align - 1) & ~(uintptr_t)(align - 1);
    struct block *a = BLOCK((void *)at);
    struct arena *ar = arena_of(b);
    size_t front = (size_t)((char *)a - (char *)b), all = SIZE(b);
    count_live(-(long)all);
    a->head = (all - front) | INUSE;
    b->head = front | INUSE | (b->head & PINUSE);
    give(ar, b);
    if (SIZE(a) - size >= MINBLOCK) {
      struct block *rest = (struct block *)((char *)a + size);
      rest->head = (SIZE(a) - size) | INUSE | PINUSE;
      a->head = size | INUSE | (a->head & PINUSE);
      give(ar, rest);
    }
    count_live((long)SIZE(a));
    b = a;
  }
  return PAYLOAD(b);
}

#if defined(__powerpc__)
void __mac_mp_wait_word(volatile uint32_t *addr, uint32_t expected); /* mp.c */
void __mac_mp_wake_word(volatile uint32_t *addr);
void __mac_mp_wake_main(void);

/* Takes waiter w off the list (under the lock), sets its result and
   signals it. w is gone once its state is set. */
static void waiter_done_locked(struct waiter *w, void *payload, uint32_t state) {
  struct waiter **l;
  for (l = &waiters; *l; l = &(*l)->next)
    if (*l == w) {
      *l = w->next;
      break;
    }
  nwaiters--;
  w->payload = payload;
  __atomic_store_n(&w->state, state, __ATOMIC_RELEASE);
  __mac_mp_wake_word(&w->state); /* only the address is used: w may be gone */
}

/* Gives the waiters, oldest first, the blocks the arenas have for them
   (under the lock; any thread). by: the w_stats counter to count in. */
static void serve_locked(int by) {
  struct waiter *w, *next;
  for (w = waiters; w; w = next) {
    struct block *b;
    next = w->next;
    b = take_locked(w->need);
    if (b) {
      w_stats[by]++;
      waiter_done_locked(w, finish_locked(b, w->size, w->align), W_SERVED);
    }
  }
}

/* The waiter of this id at address w, if it is still on the list (under
   the lock). */
static int waiting_locked(struct waiter *w, unsigned long id) {
  struct waiter *x;
  for (x = waiters; x; x = x->next)
    if (x == w && x->id == id)
      return 1;
  return 0;
}

/* The main thread's part (from __mac_pool_service): each waiter is served
   from the arenas, or memory is added for it, or it fails. Each waiter is
   tried once a pass; the main thread holds no lock while it calls the
   Memory Manager. */
static void serve_waiters_main(unsigned long now) {
  unsigned long pass = ++pass_no;
  /* only the waiters there now: a task that was just served runs at once
     (its semaphore) and may wait again before the main thread goes on; the
     main thread serves that one at its next turn, after it has added the
     headroom, instead of serving one waiter after another for as long as
     the task allocates (measured: 109 of 128 64 KiB blocks waited, each a
     block of its own, run os9-pwA64-dbg4) */
  unsigned long last = waiter_ids;
  for (;;) {
    struct waiter *w;
    unsigned long id = 0;
    size_t n = 0, align = 0, need = 0;
    void *p = NULL;
    int ok;
    LOCK();
    serve_locked(1);
    for (w = waiters; w && (w->pass == pass || w->id > last); w = w->next)
      ;
    if (w) {
      w->pass = pass;
      id = w->id;
      n = w->n;
      align = w->align;
      need = w->need;
    }
    UNLOCK();
    if (!w)
      break;
    /* memory for it: a chunk (of the headroom's size, so that the next
       requests fit too), or a block of its own for one larger than the
       headroom; when neither can be had, the chunks that are wholly free go
       back first, and a chunk's request may still get a block of its own
       (no chunk slot left) */
    ok = 0;
    if (need >= HIGH_CUT && need > low_water)
      p = ded_alloc(n, align);
    if (!p) {
      ok = grow_chunk(need);
      if (!ok && info.chunks && return_chunks(now, 1))
        ok = grow_chunk(need);
      if (!ok)
        p = ded_alloc(n, align);
    }
    LOCK();
    if (!waiting_locked(w, id)) {
      /* a free served it meanwhile */
      UNLOCK();
      if (p)
        __mac_pool_free(p);
      continue;
    }
    if (p) {
      w_stats[1]++;
      waiter_done_locked(w, p, W_SERVED);
    } else if (ok) {
      struct block *b = take_locked(need);
      if (b) {
        w_stats[1]++;
        waiter_done_locked(w, finish_locked(b, w->size, w->align), W_SERVED);
      }
      /* else another waiter took it: the next pass adds more */
    } else {
      w_stats[3]++;
      __mac_pool_failed = 1;
      waiter_done_locked(w, NULL, W_FAILED);
    }
    UNLOCK();
  }
  if (nwaiters)
    attention = 1;
}
#endif

void __mac_pool_service(void) {
  static int busy;
  static unsigned long sampled, returned_at;
  unsigned long mb, now;
  if (!attention && !info.chunks)
    return;
  if (ON_TASK() || busy)
    return;
  busy = 1;
  attention = 0;
  now = ticks();
  /* dedicated blocks that tasks freed */
  for (;;) {
    struct ded *d;
    LOCK();
    d = deds_freed;
    if (d)
      deds_freed = d->next;
    UNLOCK();
    if (!d)
      break;
    ded_dispose(d);
  }
#if defined(__powerpc__)
  if (__mac_mp && !(flags & MEMC_NO_OVERFLOW))
    set_low_water(now);
  /* the tasks that wait for memory first; a task that starts to wait from
     now on wakes the main thread again */
  if (__mac_mp) {
    int any;
    LOCK();
    any = nwaiters != 0;
    UNLOCK();
    if (any)
      serve_waiters_main(now);
  }
  if (__mac_mp && !(flags & MEMC_NO_OVERFLOW)) {
    static unsigned long failed_at;
    int k;
    /* Chunks until the tasks have their headroom: low_water free, and a
       block as big as their recent large requests. */
    for (k = 0; k < 4; k++) {
      /* one free block that holds the larger of the tasks' recent large
         requests and, while MP threads run, THREAD_BLOCK */
      unsigned long big = big_seen, ask;
      if (threads_running && big < THREAD_BLOCK)
        big = THREAD_BLOCK;
      int short_of;
      LOCK();
      short_of = arenas[0].free + arenas[1].free < low_water ||
                 (big && !fits(&arenas[0], big) && !fits(&arenas[1], big));
      UNLOCK();
      if (!short_of)
        break;
      if (failed_at && now - failed_at < 60)
        break;
      ask = big;
      if (!grow_chunk(ask)) {
        failed_at = now | 1;
        break;
      }
      failed_at = 0;
    }
  }
#endif
  if (info.chunks && (now != returned_at || !__mac_mp)) {
    returned_at = now;
    return_chunks(now, 0);
  }
  if (now - sampled >= 60) {
    sampled = now;
    mb = max_block();
    if (mb < info.toolbox_low)
      info.toolbox_low = mb;
  }
  busy = 0;
}

/* mp.c: the number of MP threads running changed. On the main thread
   (grow: before a new thread starts) the headroom is added at once. */
void __mac_pool_threads(unsigned long running, int grow) {
  threads_running = running;
  attention = 1;
  if (grow && !ON_TASK())
    __mac_pool_service();
}

/* ---- the entry points (malloc.c) ---- */

static void fail(void) {
  __mac_pool_failed = 1;
  errno = ENOMEM;
}

/* A block of size bytes from either arena, or NULL; notes the low water
   and, on a task, a large request (task: on an MP task). */
static struct block *take_any(size_t size, int task) {
  struct block *b;
  int low, bigger = 0;
  LOCK();
  if (task && size >= BIG_MIN) {
    unsigned long big = size < BIG_MAX ? size : BIG_MAX;
    if (big > big_seen) {
      big_seen = big;
      bigger = 1; /* the main thread raises the headroom */
    }
    big_count++;
  }
  b = take_locked(size);
  low = b && pool_lo && arenas[0].free + arenas[1].free < low_water;
  UNLOCK();
  if (low)
    info.low_water_hits++;
  if (low || (bigger && __mac_mp))
    attention = 1; /* the main thread adds memory at its next wait */
  return b;
}

#if defined(__powerpc__)
/* An MP task's request that neither arena could meet: waits for the main
   thread (see the top of this file); the payload, or NULL with ENOMEM. */
static void *task_wait(size_t n, size_t align, size_t size, size_t need) {
  struct waiter w;
  struct block *b;
  unsigned long long t0, us;
  void *p;
  if ((flags & MEMC_NO_OVERFLOW) ||
      (overflow_max != 0xFFFFFFFFUL && need + align + 64 > overflow_max)) {
    /* no memory can come for it: at once */
    LOCK();
    info.task_fails++;
    w_stats[4]++;
    UNLOCK();
    fail();
    return NULL;
  }
  w.n = n;
  w.align = align;
  w.size = size;
  w.need = need;
  w.payload = NULL;
  w.pass = 0;
  w.state = W_WAITING;
  LOCK();
  info.task_fails++;
  /* memory freed since the first look */
  b = take_locked(need);
  if (b) {
    p = finish_locked(b, size, align);
    UNLOCK();
    return p;
  }
  w.id = ++waiter_ids;
  {
    struct waiter **l;
    for (l = &waiters; *l; l = &(*l)->next)
      ;
    w.next = NULL;
    *l = &w;
  }
  nwaiters++;
  w_stats[0]++;
  w_stats[7] = nwaiters > w_stats[7] ? nwaiters : w_stats[7];
  UNLOCK();
  attention = 1;
  t0 = __mac_microseconds();
  /* now that the waiter is on the list: a main thread asleep in
     WaitNextEvent wakes and serves it (memory2 runs os9-rvI*m2*). mp.c
     sends one wake per turn of the main thread however many tasks ask, so
     tasks that wait and fail in a loop at overflow_max cannot keep several
     WakeUpProcess calls going at once (fix2 runs os9-rvX8-Q*). */
  __mac_mp_wake_main();
  while (__atomic_load_n(&w.state, __ATOMIC_ACQUIRE) == W_WAITING)
    __mac_mp_wait_word(&w.state, W_WAITING);
  us = __mac_microseconds() - t0;
  LOCK();
  if (us > w_stats[5])
    w_stats[5] = (unsigned long)us;
  w_stats[6] += (unsigned long)(us / 1000);
  UNLOCK();
  if (w.state != W_SERVED) {
    fail();
    return NULL;
  }
  return w.payload;
}
#endif

/* The wait counts, for tests and reports: [0] waits, [1] waiters the main
   thread served, [2] waiters a free served, [3] waiters that failed after
   waiting, [4] task misses that failed at once (MEMC_NO_OVERFLOW, larger
   than overflow_max), [5] the longest wait (microseconds), [6] all waits
   (milliseconds), [7] the most tasks waiting at once. Any thread. */
void __mac_pool_wait_info(unsigned long out[8]) {
  int i;
  LOCK();
  for (i = 0; i < 8; i++)
    out[i] = w_stats[i];
  UNLOCK();
}

void *__mac_pool_alloc(size_t n, size_t align, int clear) {
  struct block *b;
  size_t size, need;
  int task;
  if (n > 0x40000000UL || align > 0x10000UL) {
    fail();
    return NULL;
  }
  if (align < 8)
    align = 8;
  size = block_size(n);
  need = align > 8 ? size + align + MINBLOCK : size;
  task = ON_TASK();
  /* On the main thread a large block that would leave the pool low goes to
     a dedicated block of its own. */
  if (need >= HIGH_CUT && !(flags & MEMC_NO_OVERFLOW) && !task &&
      arenas[0].free < need + low_water) {
    void *p = ded_alloc(n, align);
    if (p) {
      if (clear)
        memset(p, 0, n);
      return p;
    }
  }
  b = take_any(need, task);
  if (!b) {
#if defined(__powerpc__)
    if (task) {
      void *p = task_wait(n, align, size, need);
      if (p && clear)
        memset(p, 0, n);
      return p;
    }
#endif
    if (need >= HIGH_CUT) {
      void *p = ded_alloc(n, align);
      if (p) {
        if (clear)
          memset(p, 0, n);
        return p;
      }
    }
    if (!grow_chunk(need) || !(b = take_any(need, 0))) {
      fail();
      return NULL;
    }
  }
  if (align > 8) {
    LOCK();
    b = BLOCK(finish_locked(b, size, align));
    UNLOCK();
  }
  if (clear)
    memset(PAYLOAD(b), 0, SIZE(b) - HDR);
  return PAYLOAD(b);
}

void __mac_pool_free(void *p) {
  struct arena *a;
  struct ded *d;
  int check = 0;
  if (!p)
    return;
  LOCK();
  a = arena_of(p);
  if (a) {
    struct block *b = BLOCK(p);
    count_live(-(long)SIZE(b));
    give(a, b);
    check = a == &arenas[1];
#if defined(__powerpc__)
    /* tasks that wait for memory get it now, without the main thread */
    if (nwaiters)
      serve_locked(2);
#endif
    UNLOCK();
    if (check) {
      attention = 1;
      /* outside MP mode the chunk goes back at once (the main thread's
         service does it in MP mode) */
      if (!__mac_mp)
        __mac_pool_service();
    }
    return;
  }
  d = ded_take(p);
  if (d) {
    count_live(-(long)d->size);
    if (ON_TASK()) {
      d->next = deds_freed;
      deds_freed = d;
      attention = 1;
      UNLOCK();
      return;
    }
    UNLOCK();
    ded_dispose(d);
    return;
  }
  UNLOCK();
  /* not ours: ignored */
}

size_t __mac_pool_usable(void *p) {
  struct ded *d;
  size_t n = 0;
  if (!p)
    return 0;
  LOCK();
  if (arena_of(p))
    n = SIZE(BLOCK(p)) - HDR;
  else if ((d = ded_find(p)) != NULL)
    n = d->size;
  UNLOCK();
  return n;
}

void *__mac_pool_realloc(void *old, size_t n) {
  struct arena *a;
  struct block *b;
  size_t have, size;
  void *p;
  if (!old)
    return __mac_pool_alloc(n, 8, 0);
  if (n > 0x40000000UL) {
    fail();
    return NULL;
  }
  size = block_size(n);
  LOCK();
  a = arena_of(old);
  if (a) {
    b = BLOCK(old);
    have = SIZE(b);
    if (size <= have) {
      /* shrink in place */
      if (have - size >= MINBLOCK) {
        struct block *rest = (struct block *)((char *)b + size);
        rest->head = (have - size) | INUSE | PINUSE;
        b->head = size | INUSE | (b->head & PINUSE);
        count_live(-(long)(have - size));
        give(a, rest);
      }
      UNLOCK();
      return old;
    }
    {
      struct block *nx = NEXT(b);
      if (!(nx->head & INUSE) && have + SIZE(nx) >= size) {
        /* grow into the free block that follows */
        size_t all = have + SIZE(nx);
        unlink_free(a, nx);
        if (all - size >= MINBLOCK) {
          b->head = size | INUSE | (b->head & PINUSE);
          make_free(a, NEXT(b), all - size, PINUSE);
        } else {
          b->head = all | INUSE | (b->head & PINUSE);
          NEXT(b)->head |= PINUSE;
        }
        count_live((long)(SIZE(b) - have));
        UNLOCK();
        return old;
      }
      if (!(b->head & PINUSE)) {
        /* grow into the end of the free block before (and all of the one
           after): the data moves down. Only what the block needs is taken,
           before the lock is left for the copy: the rest stays free for the
           other tasks, and a large block stays at the high end. */
        struct block *pv = (struct block *)((char *)b - b->prev_size);
        size_t all = SIZE(pv) + have + ((nx->head & INUSE) ? 0 : SIZE(nx));
        if (all >= size) {
          struct block *to = pv;
          unlink_free(a, pv);
          if (!(nx->head & INUSE))
            unlink_free(a, nx);
          if (all - size >= MINBLOCK) {
            /* size > have + SIZE(nx) here, so to is in the free block */
            to = (struct block *)((char *)pv + (all - size));
            make_free(a, pv, all - size, pv->head & PINUSE);
            to->head = size | INUSE;
          } else {
            to->head = all | INUSE | (pv->head & PINUSE);
          }
          NEXT(to)->head |= PINUSE;
          count_live((long)(SIZE(to) - have));
          UNLOCK();
          return memmove(PAYLOAD(to), old, have - HDR);
        }
      }
    }
    UNLOCK();
    have -= HDR;
  } else {
    struct ded *d = ded_find(old);
    UNLOCK();
    if (!d) {
      fail();
      return NULL;
    }
    have = d->size;
    if (n <= have)
      return old;
  }
  p = __mac_pool_alloc(n, 8, 0);
  if (!p)
    return NULL; /* old stays */
  memcpy(p, old, have < n ? have : n);
  __mac_pool_free(old);
  return p;
}

/* ---- large blocks for the program ---- */

void *__mac_temp_alloc(size_t n, void **out_handle) {
  OSErr err;
  Handle h = NULL;
  if (ON_TASK()) {
    errno = EPERM;
    return NULL;
  }
  if (have_temp && temp_free() >= n + keep_free) {
    h = TempNewHandle((Size)n, &err);
    if (h && err != noErr)
      h = NULL;
  }
  if (!h) {
    unsigned long mb = max_block();
    if (mb >= n && mb - n >= toolbox_reserve) {
      h = NewHandle((Size)n);
      if (h)
        move_high(h); /* locked at the heap's top: no island */
    }
  }
  if (!h) {
    errno = ENOMEM;
    return NULL;
  }
  HLock(h);
  if (out_handle)
    *out_handle = h;
  return handle_base(h);
}

void __mac_temp_free(void *handle) {
  if (!handle)
    return;
  if (ON_TASK()) {
    errno = EPERM;
    return;
  }
  DisposeHandle((Handle)handle);
}

/* ---- the plan and the start ---- */

/* What a program needs for a pool of pool bytes. */
static unsigned long fixed_of(unsigned long workers, unsigned long proxies, unsigned long stack,
                              unsigned long toolbox) {
  return workers * (stack + PER_STACK) + proxies * PROXY_COST + toolbox;
}

void __mac_mem_alert(unsigned long need_kb, unsigned long short_kb); /* memalert.c */

static unsigned long plan_pool;
static unsigned long plan_workers, plan_proxies, plan_stack;

/* Tells if threads can be had at all. */
static int threads_possible(void) {
  long attr;
#if TARGET_CPU_PPC
  const long bit = gestaltThreadsLibraryPresent;
#else
  const long bit = gestaltThreadMgrPresent;
#endif
  if (__mac_thread_config_mode() == MAC_THREAD_CONFIG_NONE)
    return 0;
#if TARGET_CPU_PPC
  if (__mac_thread_config_mode() == MAC_THREAD_CONFIG_AUTO)
    return 1; /* MP tasks maybe; decided by mp.c */
#endif
  return __mac_gestalt(gestaltThreadMgrAttr, &attr) == noErr && (attr & (1L << bit));
}

void __mac_mem_plan(void) {
  const volatile struct __mac_memory_config *c = &__mac_memory_config;
  unsigned long pool = D_POOL, pool_min = 0, toolbox = D_TOOLBOX, workers = 0, proxies = 0;
  unsigned long stack = D_THREAD_STACK, room, fixed, ovmax = 0;
  int linked = 0, declared = 0;
  long attr;
  if (c->magic == MAC_MEMORY_MAGIC && c->version >= 1) {
    flags = c->flags;
    linked = (flags & MEMC_LINKED) != 0;
    declared = (flags & MEMC_DECLARED) != 0;
    if (c->pool)
      pool = c->pool;
    pool_min = c->pool_min;
    if (c->toolbox)
      toolbox = c->toolbox;
    if (c->thread_stack)
      stack = c->thread_stack;
    ovmax = c->overflow_max;
    if (linked) {
      workers = c->threads == MEMC_AUTO ? 0 : c->threads;
      proxies = c->proxies == MEMC_AUTO ? 0 : c->proxies;
    }
  }
  if (!pool_min) {
    pool_min = pool / 4;
    if (pool_min < 64 * 1024UL)
      pool_min = 64 * 1024UL;
  }
  if (pool_min > pool)
    pool_min = pool;
  pool &= ~7UL;
  if (!threads_possible()) {
    workers = 0;
    proxies = 0;
  }
#if !TARGET_CPU_PPC
  proxies = 0;
#endif
  have_temp = __mac_gestalt(gestaltOSAttr, &attr) == noErr && (attr & TEMP_BITS) == TEMP_BITS;
#if !TARGET_CPU_PPC
  if (__mac_gestalt(gestaltAddressingModeAttr, &attr) != noErr || !(attr & (1L << gestalt32BitAddressing)))
    addr_mask = 0x00FFFFFFUL;
#endif
  room = max_block();
  info.room = room;
  info.toolbox_low = room;
  /* 68k, no plan given: the pool only spares main the Memory Manager's
     cost (main can always grow it), so it leaves the heap to thread stacks
     and large blocks. With temporary memory, where the pool grows outside
     the heap, it is 16 KB, for the first small blocks (with a 300 KB
     CODE, nine 64 KB threads at once in a 1024 K partition on System
     7.6.1, as on 085250f; fixer runs q800-tcap, FQ-mpcore);
     without it (the Plus) at most an eighth of the room (a 1 MB Plus has
     about 790 KB), at least 64 KB. */
  if (!TARGET_CPU_PPC && !declared) {
    unsigned long cap = have_temp ? 16 * 1024UL
                        : room / 8 > 64 * 1024UL ? (room / 8) & ~7UL : 64 * 1024UL;
    if (pool > cap)
      pool = cap;
  }
  fixed = fixed_of(workers, proxies, stack, toolbox);
  if (room >= fixed + pool) {
    unsigned long extra = room - fixed - pool;
    /* A program that declared its sizes and got a bigger partition (Get
       Info) gives the pool half of the extra room. An undeclared program
       leaves it in the heap: for thread stacks, which only the heap can
       hold, and the Toolbox; the pool grows from temporary memory instead
       (in MP mode the main thread keeps the tasks' headroom). */
    if (declared && !(flags & MEMC_POOL_FIXED))
      pool += extra / 2;
  } else {
    info.mode_reason = MAC_MEM_REASON_SHRUNK;
    while (workers && room < fixed + pool_min) {
      workers--;
      fixed = fixed_of(workers, proxies, stack, toolbox);
    }
    while (proxies && room < fixed + pool_min) {
      proxies--;
      fixed = fixed_of(workers, proxies, stack, toolbox);
    }
    if (room >= fixed + pool) {
      /* fewer stacks were enough */
    } else if (room >= fixed + pool_min + MM_SLACK) {
      pool = room - fixed - MM_SLACK;
    } else if (declared && !(flags & MEMC_NO_ALERT)) {
      unsigned long need = fixed + pool_min, short_by = need - room;
      unsigned long need_kb = linked && c->min_kb ? c->min_kb : (((need + 1023) / 1024) + 15) & ~15UL;
      __mac_mem_alert(need_kb, (short_by + 1023) / 1024);
      __mac_host_exit(1);       /* the host agent's program ends here (hostcon.c) */
      ExitToShell();
    } else {
      if (toolbox > room / 2)
        toolbox = room / 2;
      pool = room > toolbox + MM_SLACK ? room - toolbox - MM_SLACK : 0;
      if (pool < 16 * 1024UL)
        pool = 0;
    }
  }
  pool &= ~7UL;
  plan_pool = pool;
  /* The room above counts the plan's threads and proxies, but they are
     made at start-up only when the program gave their number (the linker
     sets MEMC_THREADS_SET, MEMC_PROXIES_SET). Otherwise they are made when
     first needed, and a program that never makes a thread keeps their room
     for the Toolbox: made at start-up, the default 4 workers and 2 proxies
     took 372 KB of a 2048 K partition's heap, and a 640x480 32-bit GWorld
     no longer fit (regressions2 runs C-tbrustt, CB-tbrustt). */
  plan_workers = (flags & MEMC_THREADS_SET) ? workers : 0;
  plan_proxies = (flags & MEMC_PROXIES_SET) ? proxies : 0;
  plan_stack = stack;
  toolbox_reserve = toolbox;
  info.toolbox = toolbox;
  info.flags = flags;
  if (ovmax)
    overflow_max = ovmax;
  else
    overflow_max = 0;
}

/* The pool's block, then the overflow limits. */
void __mac_pool_init(void) {
  unsigned long pool = plan_pool, tf;
  Ptr p = NULL;
  while (pool >= 16 * 1024UL && !(p = NewPtr((Size)pool)))
    pool = (pool - pool / 8) & ~7UL; /* cannot happen after MaxBlock; be safe */
  if (p) {
    char *lo = (char *)(((uintptr_t)p + 7) & ~(uintptr_t)7);
    size_t n = (pool - (size_t)(lo - (char *)p)) & ~7UL;
    add_range(&arenas[0], lo, n);
    pool_lo = lo;
    pool_hi = lo + n;
  } else {
    pool = 0;
  }
  info.pool = (uint32_t)(pool_hi - pool_lo);
  low_water = info.pool / 8;
  if (low_water < 64 * 1024UL)
    low_water = 64 * 1024UL;
  base_low_water = low_water;
  tf = temp_free();
  info.temp_free_start = tf;
  keep_free = tf / 8 > 128 * 1024UL ? tf / 8 : 128 * 1024UL;
  if (!overflow_max) {
    /* With temporary memory, half of what was free at launch (keep_free
       still leaves an eighth to the other programs): the earlier default,
       the larger of 4 x the pool and 8 MiB, made a program whose threads
       held 12 MB abort where 085250f, which had no limit, ran (regressions2
       runs C-ordbig12, C-bigmemw). Without it (heap chunks, which the
       Toolbox's reserve limits) the larger of 4 x the pool and 8 MiB. */
    unsigned long m = 4 * (unsigned long)info.pool;
    if (m < 8 * 1024 * 1024UL)
      m = 8 * 1024 * 1024UL;
    if (have_temp)
      m = tf / 2;
#ifdef __m68k__
    /* With segments, half would be for the code: that gives way to the heap. */
    if (have_temp && __mac_segment_config)
      m = tf;
#endif
    overflow_max = m;
  }
  info.overflow_max = overflow_max;
  /* MP mode needs a pool and room for one task stack beside it */
  mp_ok = info.pool >= MP_POOL_MIN &&
          max_block() >= plan_stack + PER_STACK;
}

/* For mp.c: MP mode is possible with this pool. */
int __mac_pool_mp_ok(void) {
  if (!mp_ok)
    info.mode_reason = MAC_MEM_REASON_SMALL_POOL;
  return mp_ok;
}

/* For the thread code: the pre-made threads and proxies the plan left room for. */
unsigned long __mac_pool_workers(void) {
  return plan_workers;
}
unsigned long __mac_pool_proxies(void) {
  return plan_proxies;
}
unsigned long __mac_pool_thread_stack(void) {
  return plan_stack;
}

unsigned long __mac_pool_toolbox_reserve(void) {
  return toolbox_reserve;
}
unsigned long __mac_pool_flags(void) {
  return flags;
}
/* The thread code's counts (mp.c, thread.c). */
void __mac_pool_note_workers(unsigned long made, unsigned long busy, int deferred) {
  info.workers = (uint32_t)made;
  if (busy > info.workers_busy_peak)
    info.workers_busy_peak = (uint32_t)busy;
  if (deferred)
    info.deferred_starts++;
}

void __mac_memory_info(struct __mac_memory_info *out) {
  int i;
  size_t largest = 0;
  struct block *b;
  LOCK();
  for (i = NBINS - 1; i >= 0 && !largest; i--)
    for (b = arenas[0].bins[i]; b; b = b->next)
      if (SIZE(b) > largest)
        largest = SIZE(b);
  info.pool_free = (uint32_t)arenas[0].free;
  info.live = (uint32_t)live_bytes;
  info.oldest_chunk_ticks = 0;
  for (i = 0; i < NCHUNKS; i++)
    if (chunks[i].kind && ticks() - chunks[i].taken > info.oldest_chunk_ticks)
      info.oldest_chunk_ticks = ticks() - chunks[i].taken;
  *out = info;
  UNLOCK();
  out->largest_free = (uint32_t)largest;
  out->mode = (uint32_t)__mac_thread_mode();
}

/* ---- reports ---- */

static void put(const char *s) {
  write(2, s, strlen(s));
}

static void put_number(unsigned long n) {
  char buf[12];
  int i = sizeof buf;
  do
    buf[--i] = (char)('0' + n % 10);
  while ((n /= 10) && i);
  write(2, buf + i, sizeof buf - i);
}

/* After an allocation failure, at exit (exit.c). */
void __mac_pool_oom_note(void) {
  struct __mac_memory_info m;
  __mac_memory_info(&m);
  put("pool of ");
  put_number(m.pool / 1024);
  put(" K used up (peak ");
  put_number(m.peak_live / 1024);
  put(" K, overflow ");
  put_number(m.overflow_held / 1024);
  put(" K); declare a larger pool with mac_memory! or --mac-pool\n");
}

void __mac_pool_report(void) {
  struct __mac_memory_info m;
  static const char *const names[] = {
      "room", "pool", "pool_free", "largest_free", "live", "peak_live", "overflow_held",
      "overflow_peak", "chunks", "oldest_chunk_ticks", "task_fails", "low_water_hits",
      "workers", "workers_busy_peak", "deferred_starts", "toolbox_low", "toolbox", "mode",
      "mode_reason", "grows", "returns", "temp_free_start", "overflow_max", "flags"};
  const uint32_t *v = (const uint32_t *)&m;
  unsigned i;
  __mac_memory_info(&m);
  put("memory:");
  for (i = 0; i < sizeof names / sizeof names[0]; i++) {
    put(" ");
    put(names[i]);
    put("=");
    put_number(v[i]);
  }
  put("\n");
}
