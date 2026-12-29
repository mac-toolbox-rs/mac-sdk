/* Preemptive threads over Multiprocessing Services (mp.c): what the rest of
 * the Mac layer needs to know about them.
 *
 * The thread mode is chosen once, at start-up (__mac_mp_init, called by
 * __crt_main before the first malloc), and never changes:
 *
 *   MAC_THREADS_MP    PowerPC, MPLibrary 2.0 or later loaded and initialised
 *                     (Mac OS 8.6 and later), DriverServicesLib's UpTime, and
 *                     the program did not ask for another mode. Every thread
 *                     that pthread_create makes is an MP task: it runs
 *                     preemptively, and in parallel on a Mac with more than
 *                     one processor.
 *   MAC_THREADS_COOPERATIVE  the Thread Manager's cooperative threads
 *                     (thread.c): every 68k program, PowerPC without MP 2.0,
 *                     or a program linked with __mac_thread_config asking
 *                     for it.
 *   MAC_THREADS_NONE  no Thread Manager, or asked for: pthread_create gives
 *                     EAGAIN.
 *
 * In MP mode the main thread is the only one that calls the Toolbox (the
 * "blue" task). A task calls only Multiprocessing Services, DriverServices'
 * clock, the File Manager and the .IPP driver where the system says they
 * are MP-safe (__mac_mp_fm, __mac_mp_net below), and C library code that
 * touches no Toolbox. Everything else a task asks of the C library (the
 * console, pipes, chdir, the resolver, exit, and the file calls on a
 * system without an MP-safe File Manager) is a request that the main
 * thread runs for it (__mac_blue_call): the main thread looks at the
 * requests whenever it waits (a lock, a condition variable, join, sleep,
 * sched_yield, a socket or a driver).
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#ifndef MAC_MP_H
#define MAC_MP_H

#include <stddef.h>
#include <stdint.h>

enum { MAC_THREADS_NONE = 0, MAC_THREADS_COOPERATIVE = 1, MAC_THREADS_MP = 2 };

/* What a program may ask for with a definition of __mac_thread_config
   (threadcfg.c has the default). */
#define MAC_THREAD_CONFIG_MAGIC 0x54485244UL /* 'THRD' */
enum { MAC_THREAD_CONFIG_AUTO = 0, MAC_THREAD_CONFIG_COOPERATIVE = 1, MAC_THREAD_CONFIG_NONE = 2 };
/* Bits a program may add to the mode (MP mode only):
   ROUTED_FILES: tasks never make File Manager calls themselves: the main
     thread makes them (at its next wait). For tests, and for a program
     that wants its file calls on the main thread.
   ROUTED_NET: tasks never make their own socket calls;
   DIRECT_FILES: tasks make their own File Manager calls where the system
     allows it (gestaltMPFileManager). The default since the parameter
     blocks of a task's calls live in the task's own slots (mp.c, "the File
     Manager calls of a task"); the bit is kept so that older programs
     still build. Before that, the system's late read of a block that the
     task had already reused made programs quit with an error of type 1
     (tests mpio, atkfile, mpfile N), so the calls were routed by default.
   EQUAL_WEIGHT: the threads' tasks get Multiprocessing Services' default
     weight (100, as the main task's) instead of 25. With 25 a main thread
     that runs (an event loop that draws, handles events) gets 4 times a
     computing thread's share of a processor, and a thread gets all of it
     while the main thread waits or sleeps in WaitNextEvent
     (docs/threads.md). */
enum {
  MAC_THREAD_CONFIG_ROUTED_FILES = 0x100,
  MAC_THREAD_CONFIG_ROUTED_NET = 0x200,
  MAC_THREAD_CONFIG_DIRECT_FILES = 0x400,
  MAC_THREAD_CONFIG_EQUAL_WEIGHT = 0x800
};
struct __mac_thread_config {
  unsigned long magic;
  unsigned long mode;
};
extern const struct __mac_thread_config __mac_thread_config;

/* The mode the program asked for (MAC_THREAD_CONFIG_...), and the extra
   bits (MAC_THREAD_CONFIG_ROUTED_...). */
static __inline__ unsigned long __mac_thread_config_mode(void) {
  const volatile struct __mac_thread_config *c = &__mac_thread_config;
  return c->magic == MAC_THREAD_CONFIG_MAGIC ? (c->mode & 0xFF) : MAC_THREAD_CONFIG_AUTO;
}
static __inline__ unsigned long __mac_thread_config_bits(void) {
  const volatile struct __mac_thread_config *c = &__mac_thread_config;
  return c->magic == MAC_THREAD_CONFIG_MAGIC ? (c->mode & ~0xFFUL) : 0;
}

/* The mode, and whether the caller runs on the main thread (1 when not in MP
   mode). Exported for programs (mac-toolbox-rs, tests). */
int __mac_thread_mode(void);
int __mac_in_main_task(void);
/* How many threads that pthread_create made have not ended yet (detached
   ones included; the main thread is not counted). An event loop sleeps
   briefly in WaitNextEvent while this is not 0, so that what a thread hands
   to the main thread is seen soon (mac-toolbox-rs). Any thread may call it;
   it calls nothing. Exported for programs. */
int __mac_threads_running(void);

#if defined(__powerpc__)
/* 1 in MP mode. */
extern int __mac_mp;

/* What a task may do itself, decided once by __mac_mp_init (all 0 outside
   MP mode):
   __mac_mp_fm   File Manager calls (Gestalt gestaltMPCallableAPIsAttr bit
                 gestaltMPFileManager, and no CarbonLib older than 1.2.5,
                 TN2006), unless the program asks for
                 MAC_THREAD_CONFIG_ROUTED_FILES. The tasks' file calls are
                 then made by the tasks (route.c: the "fm" and "fd" classes
                 of routes.txt); otherwise the main thread makes them.
   __mac_mp_net  its own AF_INET socket calls: synchronous .IPP calls
                 (gestaltMPDeviceManager) and asynchronous ones started
                 from a deferred task (DTInstall, MP-safe from Mac OS 9.0),
                 whose completion routines wake the waiting task (socket.c).
   Either is cleared by the MAC_THREAD_CONFIG_ROUTED_ bits. */
extern int __mac_mp_fm;
extern int __mac_mp_net;

/* The calling task's semaphore (the one its waits sleep on), or 0 on the
   main thread. Completion routines may signal it (MPSignalSemaphore is
   interrupt-safe). */
unsigned long __mac_mp_self_sem(void);
/* Waits on the calling task's semaphore until a signal or the deadline
   (__mac_microseconds; 0: none). A task only; callers check again. */
void __mac_mp_block(unsigned long long deadline);

/* The library's current folder (path.c): in MP mode the main thread's
   default folder as it last saw it (each path call on the main thread
   reads it again, chdir sets it); a task uses that copy and never the
   default folder, which belongs to whichever process is current when the
   File Manager runs a task's call. Outside MP mode 0 and 0, the default
   folder. */
void __mac_cwd(short *vref, long *dir);
void __mac_cwd_set(short vref, long dir);

/* The File Manager calls of a task (mp.c). The system reads a task's
   parameter block again, through ioNamePtr, after the synchronous call has
   returned to the task, so neither the block nor its name may be on the
   task's stack or in memory the task reuses at once. FMPB(fn, pb) makes
   the synchronous call fn(pb) (a PB...Sync function, pb a pointer to its
   parameter block): on a task with a copy of the block and of its name in
   one of the task's own slots, which stay the task's and are used again
   only some calls later, and the results copied back to pb; elsewhere it
   is fn(pb). FMPB2 is the same for a call whose block names a second name
   at ioMisc (PBHRenameSync) or ioNewName (PBCatMoveSync).
   __mac_fm_flags (exported; tests set it before the first thread) chooses
   the scheme; mp.c says what each was measured to do. */
short __mac_fm_pb(short (*fn)(void *), void *pb, unsigned long size, int name2);
#define FMPB(fn, pb) __mac_fm_pb((short (*)(void *))(fn), (pb), sizeof *(pb), 0)
#define FMPB2(fn, pb) __mac_fm_pb((short (*)(void *))(fn), (pb), sizeof *(pb), 1)
extern unsigned long __mac_fm_flags;
extern unsigned long __mac_fm_retries; /* calls made again after kMPInsufficientResourcesErr */
enum {
  MAC_FM_BARRIER = 0x1,     /* a barrier call (PBHGetVolSync on a block of the task's) after each call */
  MAC_FM_NO_SLOTS = 0x2,    /* the caller's block (implies MAC_FM_BARRIER unless MAC_FM_BARE) */
  MAC_FM_GATE = 0x4,        /* the tasks' calls one at a time, in turn (the gate) */
  MAC_FM_BARE = 0x8,        /* with MAC_FM_NO_SLOTS: no barrier either (experiments only) */
  MAC_FM_POISON_NOW = 0x10, /* experiment: a bad ioNamePtr in the slot as soon as the call returns */
  MAC_FM_POISON_PREV = 0x20,/* experiment: a bad ioNamePtr in the slot of the call before, once this one returns */
  MAC_FM_MAIN = 0x40,       /* the main thread makes the tasks' calls, as while Multiple Users or virtual memory is on (mp.c) */
  MAC_FM_RING_SHIFT = 8     /* bits 8-11: slots per task (1 or 2; 0 is the default, 2) */
};
/* The old form: FMSYNC(call) makes the call on a task with a barrier call
   after it (inside the gate with MAC_FM_GATE), for a block that FMPB
   cannot copy. */
void __mac_fm_enter(void);
short __mac_fm_leave(short err);
#define FMSYNC(call) (__mac_fm_enter(), __mac_fm_leave(call))

/* A task calls this before a call that the system runs in the main (blue)
   task (a File Manager or .IPP driver call): it holds off while the main
   thread shows no progress (mp.c, "pacing"). Nothing on the main thread. */
int __mac_mp_pace(int fm); /* fm: 1 a File Manager call, 0 a socket call, 2 a read's socket call */
void __mac_mp_pace_done(void);
void __mac_mp_blue_hold(int on);

/* Folder listings against changes of the folder tree (mp.c): a delete, a
   rename or a create (with __mac_create_begin, below) is made between
   __mac_cat_change_begin and _end (never nested), a listing's reading between __mac_cat_list_begin and
   _end, which waits for the changes in progress and keeps new ones out.
   Nothing outside MP mode. */
void __mac_cat_change_begin(void);
void __mac_cat_change_end(void);
void __mac_cat_list_begin(void);
void __mac_cat_list_end(void);
/* Renames against lookups (mp.c): rename makes its steps between
   __mac_replace_lock(1) and (0); a lookup, or a delete or another call by
   path, that finds no file (fnfErr) after reading g = __mac_replace_gen()
   before it calls __mac_replace_overlap(g): 1 means a rename overlapped,
   and the caller makes the call again and then calls __mac_replace_lock(0).
   Who needs both locks takes this one before __mac_cat_change_begin.
   Nothing outside MP mode. */
void __mac_replace_lock(int on);
unsigned long __mac_replace_gen(void);
int __mac_replace_overlap(unsigned long g);
/* A create (of a file or a folder) is made between these two, not while a
   rename is in progress: between two steps of the rename nothing is at the
   new path, and an item made there would stop it. */
void __mac_create_begin(void);
void __mac_create_end(void);

/* 1 when the caller is an MP task (not the main thread). */
int __mac_mp_task_running(void);
static __inline__ int __mac_mp_on_task(void) {
  return __mac_mp && __mac_mp_task_running();
}

/* Chooses the mode; the first thing after __mac_stack_init. */
void __mac_mp_init(void);

/* Runs fn(arg) on the main thread: at once when called there, otherwise as
   a request the main thread runs at its next wait; the caller's errno goes
   in and comes back. */
void __mac_blue_call(void (*fn)(void *), void *arg);
/* On a task: ends the main thread's sleep in an event call, so that it looks
   at what there is to do. */
void __mac_mp_wake_main(void);
/* The same for a call that may wait (a socket, a pipe, the console, the
   resolver): on a task it is made by a proxy, a Thread Manager thread of the
   main task, so that the main thread goes on running the other requests while
   it waits. */
void __mac_blue_call_wait(void (*fn)(void *), void *arg);
/* How long, in microseconds, a task has been waiting for the main thread
   to run its request (the oldest of the requests not yet done; 0: none).
   socket.c's tasks back off while it is long (mp.c, "owed"). */
unsigned long __mac_mp_main_owed_us(void);
/* A request that does not come back (exit) calls this first. */
void __mac_mp_leave_service(void);

/* thread.c: tells if the Thread Manager is there; gives the processor to the
   next ready Thread Manager thread (keeping errno and the current stack). */
int __mac_have_thread_manager(void);
void __mac_blue_yield(void);

/* The main thread's wait step in MP mode: runs the tasks' requests, notices
   tasks that died, lets the other programs run about once a tick, and gives
   the processor to the tasks. */
void __mac_mp_blue_poll(void);
/* The same without the event call: the caller makes one that sleeps. */
void __mac_mp_serve_poll(void);

/* The number of MP tasks not yet ended (thread.c's __mac_threads_running). */
int __mac_mp_threads_running(void);

/* The MP versions of thread.c's functions (thread.c calls them in MP mode). */
struct timespec;
int __mac_mp_sched_yield(void);
int __mac_mp_nanosleep(const struct timespec *req);
/* On a task: 1, with its stack, less the reserve (NULL when not known). */
int __mac_mp_task_stack(char **lo, char **hi);
void __mac_mp_wait(void);
void __mac_mp_wait_quiet(void); /* the same for a wait that may sleep (__mac_wait_ticks) */

/* The stack check of a task (stack.c calls it): gives 1 when the caller is
   a task (and checks its stack), 0 when it is the main thread. */
int __mac_mp_task_stack_check(void);

/* A lock word for short sections that call nothing: spins, then yields. */
static __inline__ void __mac_ll_lock(volatile long *l) {
  extern void __mac_ll_lock_slow(volatile long *l);
  if (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE))
    __mac_ll_lock_slow(l);
}
static __inline__ void __mac_ll_unlock(volatile long *l) {
  __atomic_store_n(l, 0, __ATOMIC_RELEASE);
}

/* Time in MP mode (time.c): reads the zone, chooses the fine clock and
   takes the base of CLOCK_REALTIME, on the main thread at start-up. */
void __mac_time_init_mp(void);
/* random.c: seeds the pool on the main thread at start-up. */
void __mac_entropy_init_mp(void);
#else
#define __mac_mp 0
#define __mac_mp_fm 0
#define __mac_mp_net 0
#define __mac_mp_on_task() 0
/* The locks of the shared tables (proc.h): one thread of one program runs at a
   time, and none gives the processor away while it holds a lock. */
#define __mac_ll_lock(l) ((void)(*(l) = 1))
#define __mac_ll_unlock(l) ((void)(*(l) = 0))
#define MPYield() ((void)0)
#define __mac_mp_block(deadline) ((void)(deadline))
#define __mac_mp_serve_poll() ((void)0)
#define __mac_mp_task_stack(lo, hi) (*(lo) = *(hi) = NULL, 0)
#define __mac_blue_call(fn, arg) ((fn)(arg))
static __inline__ void __mac_cwd(short *vref, long *dir) {
  *vref = 0;
  *dir = 0;
}
#define FMSYNC(call) (call)
#define FMPB(fn, pb) (fn(pb))
#define FMPB2(fn, pb) (fn(pb))
#define __mac_cat_change_begin() ((void)0)
#define __mac_cat_change_end() ((void)0)
#define __mac_cat_list_begin() ((void)0)
#define __mac_cat_list_end() ((void)0)
#define __mac_mp_blue_hold(on) ((void)0)
#define __mac_replace_lock(on) ((void)0)
#define __mac_replace_gen() 0UL
#define __mac_replace_overlap(g) ((void)(g), 0)
#define __mac_create_begin() ((void)0)
#define __mac_create_end() ((void)0)
static __inline__ void __mac_cwd_set(short vref, long dir) {
  (void)vref;
  (void)dir;
}
#endif

#endif
