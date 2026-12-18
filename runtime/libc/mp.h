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
 * clock and C library code that touches no Toolbox. Everything else a task
 * asks of the C library (files, the console, sockets, the directory calls,
 * exit) is a request that the main thread runs for it (__mac_blue_call):
 * the main thread looks at the requests whenever it waits (a lock, a
 * condition variable, join, sleep, sched_yield, a socket or a driver).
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
   ROUTED_FILES: tasks never make File Manager calls themselves (the
     default; kept so that a program can say so);
   ROUTED_NET: tasks never make their own socket calls;
   DIRECT_FILES: tasks make their own File Manager calls where the system
     allows it (gestaltMPFileManager). Not the default: on Mac OS 9.2.1
     under QEMU, programs whose threads made their own file calls sometimes
     ended with an access fault inside the File Manager ("unexpectedly
     quit, error of type 1"; tests mpio, atkfile, mpfile N), also with one
     task call at a time (the gate below); the cause is not known. With the
     calls routed to the main thread they never did. */
enum {
  MAC_THREAD_CONFIG_ROUTED_FILES = 0x100,
  MAC_THREAD_CONFIG_ROUTED_NET = 0x200,
  MAC_THREAD_CONFIG_DIRECT_FILES = 0x400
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
                 TN2006), when the program asks for them with
                 MAC_THREAD_CONFIG_DIRECT_FILES. The tasks' file calls are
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

/* The File Manager gate (MAC_THREAD_CONFIG_DIRECT_FILES only): an MP
   task's File Manager calls are made one at a time (mp.c). Measured on Mac
   OS 9.2.1: test mpio, which died in 15 of 15 runs with three tasks in
   PBHDeleteSync and one in PBGetCatInfoSync at once, passed 3 of 3 with the
   gate; but atkfile still died in 3 of 3, with one task alone in a File
   Manager call (PBHDeleteSync) at the time. So the gate narrows the fault
   and does not remove it. What remained was the parameter block: the main
   task may read it again after the call has returned to the task, so a task
   follows each call with a barrier call before it leaves the gate (mp.c).
   FMSYNC(call) makes the call inside the gate on a task, with the barrier
   after it, and as it is elsewhere. */
void __mac_fm_enter(void);
short __mac_fm_leave(short err);
#define FMSYNC(call) (__mac_fm_enter(), __mac_fm_leave(call))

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

/* The number of MP tasks not yet ended (thread.c's __mac_threads_running). */
int __mac_mp_threads_running(void);

/* The MP versions of thread.c's functions (thread.c calls them in MP mode). */
struct timespec;
int __mac_mp_sched_yield(void);
int __mac_mp_nanosleep(const struct timespec *req);
void __mac_mp_wait(void);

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
static __inline__ void __mac_cwd(short *vref, long *dir) {
  *vref = 0;
  *dir = 0;
}
#define FMSYNC(call) (call)
static __inline__ void __mac_cwd_set(short vref, long dir) {
  (void)vref;
  (void)dir;
}
#endif

#endif
