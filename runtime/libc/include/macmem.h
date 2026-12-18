/* The memory a program reserves at start-up (pool.c), and what it reports.
 *
 * At start-up the C library takes one block, the pool, from the application
 * heap, and malloc, calloc, realloc, free, aligned_alloc and posix_memalign
 * serve every thread from it: the main thread, cooperative threads and, on
 * PowerPC with Multiprocessing Services, the MP tasks, which may never call
 * the Memory Manager themselves. What the pool cannot hold comes from
 * temporary memory (outside the partition, System 7 and later), taken by the
 * main thread only: a task whose request the pool cannot meet waits until
 * the main thread has added memory at its next wait or event-loop turn, and
 * gets NULL with ENOMEM only when no memory can be had (MEMC_NO_OVERFLOW,
 * overflow_max reached, temporary memory used up).
 *
 * The rest of the partition stays with the Memory Manager: the Toolbox's
 * windows, menus, resources and handles, thread stacks, and on 68k the code.
 *
 * A program may declare its sizes with a definition of __mac_memory_config
 * (memcfg.c has the default; mac-toolbox-rs has the macro mac_memory!), or
 * at link time (--pool, --pool-min, --toolbox, --threads, --thread-stack,
 * --proxies and --overflow-max of the SDK linkers, --mac-pool and so on of
 * the Rust linker driver, or MAC_POOL and so on in the environment). The
 * linker resolves every field, computes the SIZE resource from them, writes
 * both back here and sets MEMC_LINKED. A field of 0 means the default.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#ifndef MACMEM_H
#define MACMEM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MAC_MEMORY_MAGIC 0x4D454D43UL /* 'MEMC' */
#define MAC_MEMORY_VERSION 1

/* flags */
#define MEMC_POOL_FIXED 0x0001     /* do not give the pool a share of a bigger partition */
#define MEMC_NO_OVERFLOW 0x0002    /* never take temporary memory or heap chunks */
#define MEMC_STRICT_THREADS 0x0004 /* no threads beyond the pre-made ones: EAGAIN */
#define MEMC_NO_ALERT 0x0008       /* no alert when the partition is too small */
#define MEMC_REPORT 0x0010         /* print __mac_memory_info at exit */
#define MEMC_THREADS_SET 0x0020    /* threads was given (written by the linker): pre-make them */
#define MEMC_PROXIES_SET 0x0040    /* proxies was given (written by the linker): pre-make them */
#define MEMC_DECLARED 0x4000       /* the program or the link declared sizes */
#define MEMC_LINKED 0x8000         /* the linker resolved every field */

#define MEMC_AUTO 0xFFFF

/* 48 bytes, big-endian, the same on both CPUs. */
struct __mac_memory_config {
  uint32_t magic;        /* MAC_MEMORY_MAGIC */
  uint16_t version;      /* MAC_MEMORY_VERSION */
  uint16_t flags;        /* MEMC_... */
  uint32_t pool;         /* preferred pool bytes; 0: the default */
  uint32_t pool_min;     /* the least pool; 0: pool/4, at least 64 KiB */
  uint32_t toolbox;      /* heap left to the Memory Manager; 0: the default */
  uint16_t threads;      /* pre-made threads; MEMC_AUTO: the linker decides */
  uint16_t proxies;      /* pre-made proxies (MP mode); MEMC_AUTO: the linker decides */
  uint32_t thread_stack; /* bytes per pre-made thread; 0: 65536 */
  uint32_t overflow_max; /* temporary memory held at most; 0: the default
                            (half of what is free at launch; without
                            temporary memory the larger of 4 x the pool
                            and 8 MiB); 0xFFFFFFFF: only the keep-free rule */
  uint32_t size_kb;      /* written by the linker: the SIZE's preferred size */
  uint32_t min_kb;       /* written by the linker: the SIZE's minimum size */
  uint32_t reserved[2];
};
extern struct __mac_memory_config __mac_memory_config;

/* Why the thread mode is what it is (mode_reason). */
enum {
  MAC_MEM_REASON_NONE = 0,       /* the mode the program asked for, or the best there is */
  MAC_MEM_REASON_SMALL_POOL = 1, /* MP was possible, but the pool or the heap was too small */
  MAC_MEM_REASON_SHRUNK = 2      /* the partition was short: fewer threads, a smaller pool */
};

struct __mac_memory_info {
  uint32_t room;               /* MaxBlock after MaxApplZone, before the pool */
  uint32_t pool;               /* the pool's bytes */
  uint32_t pool_free;          /* free bytes in the pool */
  uint32_t largest_free;       /* the largest free block of the pool */
  uint32_t live;               /* bytes in use (pool, chunks and dedicated blocks) */
  uint32_t peak_live;          /* the most ever in use */
  uint32_t overflow_held;      /* bytes of chunks and dedicated blocks held now */
  uint32_t overflow_peak;      /* the most ever held */
  uint32_t chunks;             /* chunks held now */
  uint32_t oldest_chunk_ticks; /* ticks since the oldest chunk was taken */
  uint32_t task_fails;         /* allocations an MP task could not have at once
                                  (it waited for the main thread, or failed) */
  uint32_t low_water_hits;     /* times the pool fell below its low-water mark */
  uint32_t workers;            /* threads made at start-up */
  uint32_t workers_busy_peak;  /* most pre-made threads busy at once */
  uint32_t deferred_starts;    /* threads started later by the main thread */
  uint32_t toolbox_low;        /* the least MaxBlock seen by the main thread */
  uint32_t toolbox;            /* the heap reserve the plan left */
  uint32_t mode;               /* MAC_THREADS_... (mp.h) */
  uint32_t mode_reason;        /* MAC_MEM_REASON_... */
  uint32_t grows;              /* chunks and dedicated blocks taken */
  uint32_t returns;            /* chunks and dedicated blocks given back */
  uint32_t temp_free_start;    /* TempFreeMem at start-up (0: no temporary memory) */
  uint32_t overflow_max;       /* the resolved cap */
  uint32_t flags;              /* the resolved MEMC_ flags */
};

/* Fills *out. Any thread may call it. */
void __mac_memory_info(struct __mac_memory_info *out);

/* The main thread's memory step: serves the tasks that wait for memory,
   adds a chunk when the pool runs low, and gives back chunks that are wholly
   free. The C library
   calls it whenever the main thread waits; an event loop may call it once a
   turn (it costs one comparison when there is nothing to do). Does nothing on
   an MP task. */
void __mac_pool_service(void);

/* The waits of MP tasks for memory: [0] waits, [1] served by the main
   thread, [2] served by a free on another thread, [3] failed after waiting
   (no memory anywhere), [4] misses that failed at once (MEMC_NO_OVERFLOW,
   larger than overflow_max), [5] the longest wait in microseconds, [6] all
   waits in milliseconds, [7] the most tasks waiting at once. Any thread. */
void __mac_pool_wait_info(unsigned long out[8]);

/* A block of n bytes in temporary memory (System 7 and later) or, failing
   that, the application heap, locked, for large data that the program hands
   to the Toolbox or to threads. *out gets its handle. Main thread only:
   NULL with EPERM on an MP task. */
void *__mac_temp_alloc(size_t n, void **out_handle);
void __mac_temp_free(void *handle);

#ifdef __cplusplus
}
#endif

#endif
