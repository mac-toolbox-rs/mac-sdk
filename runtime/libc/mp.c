/* Preemptive POSIX threads over Multiprocessing Services (PowerPC). See
 * mp.h for the modes and the division of work between the main thread and
 * the tasks.
 *
 * The pieces:
 *
 *  - Detection (__mac_mp_init): MP mode needs MPLibrary 2.0 or later, loaded
 *    and initialised (_MPIsFullyInitialized, the test Apple's
 *    MPLibraryIsLoaded makes), and DriverServicesLib's clock. The library is
 *    imported weakly, so each function's address is tested first; the test
 *    goes through a volatile, so that clang cannot fold it to true also
 *    where a header does not declare the function weak.
 *  - The thread record (struct mp_thread): errno, the pthread key values,
 *    the stack bounds, the join state and a binary semaphore the task
 *    sleeps on. A task finds its record in a task storage slot. The main
 *    thread is told apart by its stack pointer (the main stack's bounds are
 *    known), and by MPTaskIsPreemptive when the pointer is elsewhere.
 *  - Low-level locks (__mac_ll_lock): a word, compare-and-swap, a short spin,
 *    then MPYield. They guard only short sections that call nothing else.
 *  - A futex (futex_wait, futex_wake): 64 hashed lists of waiters. A task
 *    waits on its semaphore; the main thread never blocks in MP (that would
 *    stop every application of the cooperative Mac), it polls: runs the
 *    tasks' requests, notices dead tasks, lets other programs run once a
 *    tick, and calls MPYield. Mutexes, condition variables, once, join and
 *    the requests' completion all wait on it.
 *  - Requests (__mac_blue_call, __mac_blue_call_wait): a task's call of a
 *    Toolbox-using function is queued for the main thread, which looks at
 *    the queue at its next wait. A call that never waits (files,
 *    directories, exit) runs there; a call that may wait (sockets, pipes, the
 *    console, the resolver) is handed to a proxy, a cooperative Thread
 *    Manager thread of the main task, which waits as the cooperative code
 *    always has, while the main thread goes on. route.c routes the POSIX
 *    entry points; routes.txt says which calls may wait.
 *  - Task death: every task posts to one termination queue. A task that
 *    returns posts TASK_DONE; anything else (an exception) means the task was
 *    killed, and the main thread reports it and ends the program, so no
 *    thread waits forever for it.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#if defined(__powerpc__)
#include <errno.h>
#include <stddef.h>
#include <limits.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <Events.h>
#include <Files.h>
#include <Gestalt.h>
#include <Multiprocessing.h>
#include <DriverServices.h>
#include <Threads.h>
#include <Processes.h>
#include <MixedMode.h>
#include <OSUtils.h>
#include <macstack.h>
#include "macos.h"
#include <macmem.h>
#include "mp.h"
#include "proc.h"

/* route.h renames write to the unrouted __mac_blue_write in this file; the
   reports below must use the routed one (route.c), which is safe on a task. */
#undef write
ssize_t write(int fd, const void *buf, size_t n);

#pragma clang diagnostic ignored "-Wuser-defined-warnings"

int __mac_mp;
int __mac_mp_fm;
int __mac_mp_net;
/* WakeUpProcess may be called from a task (the same Gestalt test as the
   File Manager's), and the program's serial number for it. */
static int can_wake;
static ProcessSerialNumber our_psn;

/* The status a task's entry function returns: the termination queue says a
   task ended normally with it. */
#define TASK_DONE 0x646F6E65L /* 'done' */

/* The stack of a task when the attributes give no size, and the least. */
#define DEFAULT_STACK (32 * 1024L)
#define MIN_STACK (16 * 1024L)
/* Room kept between the computed bottom of a task's stack and its real one
   (the stack pointer at entry is not quite the top), and the bytes the
   overflow report may use. */
#define LO_SLACK 2048
#define TASK_RESERVE 4096

enum { RUNNING = 0, DONE = 1, DETACHED = 2 };

struct kv {
  const void *value;
  uint32_t gen;
};

struct mp_thread {
  int err;                       /* errno */
  MPSemaphoreID sem;             /* the task sleeps on it; 0 for the main thread */
  void *(*start)(void *);
  void *arg;
  void *result;
  volatile uint32_t state;       /* RUNNING, DONE or DETACHED */
  unsigned long size;            /* the stack size asked of MPCreateTask */
  char *lo, *hi;                 /* the stack, for the checks; lo NULL: not checked */
  struct kv *values;             /* the key values, from malloc; nvalues long */
  unsigned nvalues;
  jmp_buf exit;                  /* pthread_exit */
  volatile uint32_t has_job;     /* a worker: start and arg are set */
  struct mp_thread *idle_next;   /* a worker: the idle or pending list */
  struct mp_thread *volatile adopt; /* a deferred start this worker's task takes over */
  volatile uint32_t retire;      /* a worker: end the task (make_idle) */
  struct fm_ring *fm;            /* the slots of its task's File Manager calls (moves with the task) */
  volatile uint32_t start_wait;  /* a task's deferred start: 1 waits for the main thread, 2 started, 3 no room, 4 on the reserve (no wait) */
  unsigned long long idle_since; /* a worker: when it went idle (now_us) */
  volatile uint32_t parked;      /* it sleeps in park(), its registers on its stack */
  char *volatile park_sp;        /* the lowest address of its stack in use then */
};

static struct mp_thread main_rec;
static TaskStorageIndex tls_index;
static MPQueueID term_queue;
static volatile uint32_t live;   /* tasks not yet ended */

static int scratch_errno;        /* for a task whose record is gone */
static const struct __mac_stack *main_stack;

/* ---- identity ---- */

static __attribute__((noinline)) char *stack_pointer(void) {
  volatile long here;
  unsigned long at = (unsigned long)&here;
  return (char *)at;
}

/* The stacks of the running tasks, so that a task finds its record by its
   stack pointer without calling MPLibrary (MPTaskIsPreemptive and
   MPGetTaskStorageValue together cost about 6 us a call under QEMU: malloc
   in a task took 12 times as long as on the main thread). A task enters its
   stack at its start and takes it out just before it returns. Tasks beyond
   NSLOTS, and any other stack, are told by MPLibrary.

   A slot is read without the lock, so each slot has a sequence number (a
   seqlock): odd while the slot is being changed, and bumped again when the
   change is done. A reader takes lo, hi and rec only from an unchanged,
   even sequence, so it never mixes one task's bounds with another task's
   record when a slot is reused under it (a preempted reader, or another
   processor). A task's own slot is written only by the task itself, so a
   slot that is being changed is never the reader's. The range kept in a slot
   lies inside the task's own stack block (the bottom starts LO_SLACK above
   the computed one; the top is the entry stack pointer plus a little), so
   the ranges of two live tasks do not overlap. */
#define NSLOTS 64
struct slot {
  volatile uint32_t seq;
  char *volatile lo, *volatile hi;
  struct mp_thread *volatile rec;
};
static struct slot slots[NSLOTS];
static volatile long slots_lock;

/* Writes a slot (under slots_lock). */
static void set_slot(struct slot *s, char *lo, char *hi, struct mp_thread *rec) {
  uint32_t q = __atomic_load_n(&s->seq, __ATOMIC_RELAXED);
  __atomic_store_n(&s->seq, q + 1, __ATOMIC_RELAXED);
  __atomic_thread_fence(__ATOMIC_RELEASE);
  __atomic_store_n(&s->lo, lo, __ATOMIC_RELAXED);
  __atomic_store_n(&s->hi, hi, __ATOMIC_RELAXED);
  __atomic_store_n(&s->rec, rec, __ATOMIC_RELAXED);
  __atomic_store_n(&s->seq, q + 2, __ATOMIC_RELEASE);
}

static void enter_stack(struct mp_thread *t, char *lo, char *hi) {
  int i;
  __mac_ll_lock(&slots_lock);
  for (i = 0; i < NSLOTS; i++)
    if (!slots[i].rec) {
      set_slot(&slots[i], lo, hi, t);
      break;
    }
  __mac_ll_unlock(&slots_lock);
}

/* The calling task's slot names record to from now on (it had from). */
static void retarget_stack(struct mp_thread *from, struct mp_thread *to) {
  int i;
  __mac_ll_lock(&slots_lock);
  for (i = 0; i < NSLOTS; i++)
    if (slots[i].rec == from) {
      set_slot(&slots[i], slots[i].lo, slots[i].hi, to);
      break;
    }
  __mac_ll_unlock(&slots_lock);
}

/* The calling task leaves its slot (it ends). */
static void leave_stack(struct mp_thread *t) {
  int i;
  __mac_ll_lock(&slots_lock);
  for (i = 0; i < NSLOTS; i++)
    if (slots[i].rec == t)
      set_slot(&slots[i], NULL, NULL, NULL);
  __mac_ll_unlock(&slots_lock);
}

/* The record of the slot whose range holds sp, from a consistent reading,
   or NULL. */
static struct mp_thread *slot_of(char *sp) {
  int i;
  for (i = 0; i < NSLOTS; i++) {
    struct slot *s = &slots[i];
    uint32_t q = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
    char *lo, *hi;
    struct mp_thread *rec;
    if (q & 1)
      continue; /* being changed: another task's */
    lo = __atomic_load_n(&s->lo, __ATOMIC_RELAXED);
    hi = __atomic_load_n(&s->hi, __ATOMIC_RELAXED);
    rec = __atomic_load_n(&s->rec, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&s->seq, __ATOMIC_RELAXED) != q)
      continue; /* changed while read: another task's */
    if (rec && lo && sp >= lo && sp <= hi)
      return rec;
  }
  return NULL;
}

/* Tells if sp is on the main thread's own stack. */
static int on_main_stack(char *sp) {
  return main_stack && sp <= main_stack->hi && sp >= main_stack->lo;
}

int __mac_on_main(void) {
  return main_stack ? on_main_stack(stack_pointer()) : !__mac_mp;
}

void __mac_mp_nap(int ms) {
  AbsoluteTime when = AddDurationToAbsolute(ms, UpTime());
  MPDelayUntil(&when);
}

/* ---- safepoints ----

   segment.c frees code that nothing uses. What a task uses is on its stack
   (return addresses, saved registers) and in its registers, which nobody else
   can read while the task is preempted. So a task that goes to sleep in the C
   library first writes its registers on its stack and says where the stack
   ends (parked). The main thread stops the world: it sets world_stop, and
   when all tasks are parked it may read their stacks. A task that wakes while
   world_stop is set stays parked until it is clear. A task that computes is
   not waited for longer than a few milliseconds: the main thread gives up. */
static volatile uint32_t world_stop;

/* Sleeps on t's semaphore for d at most, or until a time (sem 0). */
static __attribute__((noinline)) void park(struct mp_thread *t, MPSemaphoreID sem, Duration d,
                                           AbsoluteTime *until) {
  jmp_buf registers;
  setjmp(registers); /* never jumped to */
  __asm__ volatile("" : : "r"(registers) : "memory");
  t->park_sp = __builtin_frame_address(0);
  __atomic_store_n(&t->parked, 1, __ATOMIC_SEQ_CST);
  if (sem)
    MPWaitOnSemaphore(sem, d);
  else
    MPDelayUntil(until);
  for (;;) {
    __atomic_store_n(&t->parked, 0, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&world_stop, __ATOMIC_SEQ_CST))
      break;
    __atomic_store_n(&t->parked, 1, __ATOMIC_SEQ_CST);
    __mac_mp_nap(1);
  }
  __asm__ volatile("" : : "r"(registers) : "memory");
}

/* 0 on the main thread (and the C library's proxy threads, which are
   Thread Manager threads of the main task); 1 on a task, with its record
   (NULL when it has none any more) in *rec. */
static int whoami(struct mp_thread **rec) {
  char *sp = stack_pointer();
  struct mp_thread *t;
  /* the main stack's own range; the main thread below its stack's bottom
     (an overflow) falls to MPLibrary's answer */
  if (on_main_stack(sp))
    return 0;
  if ((t = slot_of(sp)) != NULL) {
    *rec = t;
    return 1;
  }
  if (!MPTaskIsPreemptive((MPTaskID)NULL))
    return 0;
  *rec = (struct mp_thread *)MPGetTaskStorageValue(tls_index);
  return 1;
}

int __mac_mp_task_running(void) {
  struct mp_thread *t;
  return whoami(&t);
}

/* The record of the calling task, or NULL on the main thread. */
static struct mp_thread *task_self(void) {
  struct mp_thread *t;
  if (!__mac_mp || !whoami(&t))
    return NULL;
  return t;
}

static struct mp_thread *self(void) {
  struct mp_thread *t = task_self();
  return t ? t : &main_rec;
}

int __mac_in_main_task(void) {
  return !__mac_mp_on_task();
}

/* errno: the task's own in MP mode, else one variable. */
int *__mac_errno_location(void) {
  struct mp_thread *t;
  if (__mac_mp && whoami(&t))
    return t ? &t->err : &scratch_errno;
  return &main_rec.err;
}

/* ---- low-level lock ---- */

void __mac_ll_lock_slow(volatile long *l) {
  int i;
  for (;;) {
    for (i = 0; i < 64 && __atomic_load_n(l, __ATOMIC_RELAXED); i++)
      ;
    if (!__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE))
      return;
    MPYield();
  }
}

/* ---- the clock ---- */

static unsigned long long now_us(void) {
  return __mac_microseconds();
}

/* A Duration (negative: microseconds, positive: milliseconds) for us
   microseconds, at least 1 microsecond. */
static Duration duration_of(unsigned long long us) {
  if (us == 0)
    return -1;
  if (us < 0x7FFFFFFFULL)
    return -(Duration)us;
  if (us / 1000 < 0x7FFFFFFEULL)
    return (Duration)(us / 1000);
  return kDurationForever - 1;
}

/* ---- the futex ---- */

struct waiter {
  struct waiter *next;
  volatile uint32_t *addr;
  MPSemaphoreID sem;
  volatile int woken;
};

struct bucket {
  volatile long lock;
  struct waiter *head;
};

#define NBUCKETS 64
static struct bucket buckets[NBUCKETS];

static struct bucket *bucket_of(volatile uint32_t *addr) {
  uint32_t h = (uint32_t)((uintptr_t)addr >> 2) * 2654435761u;
  return &buckets[h >> 26];
}

void __mac_mp_task_check(void);

/* Waits while *addr is expected, until a wake or the deadline (now_us; 0:
   none). Gives 0 (woken, or *addr was not expected: callers check again),
   or ETIMEDOUT. */
static int futex_wait(volatile uint32_t *addr, uint32_t expected, unsigned long long deadline) {
  struct bucket *b = bucket_of(addr);
  struct mp_thread *t = task_self();
  struct waiter w, **p;
  __mac_ll_lock(&b->lock);
  if (__atomic_load_n(addr, __ATOMIC_RELAXED) != expected) {
    __mac_ll_unlock(&b->lock);
    return 0;
  }
  w.addr = addr;
  w.sem = t ? t->sem : 0;
  w.woken = 0;
  w.next = NULL;
  for (p = &b->head; *p; p = &(*p)->next)
    ;
  *p = &w;
  __mac_ll_unlock(&b->lock);
  if (t) {
    __mac_mp_task_check();
    while (!__atomic_load_n(&w.woken, __ATOMIC_ACQUIRE)) {
      Duration d = kDurationForever;
      if (deadline) {
        unsigned long long now = now_us();
        if (now >= deadline)
          break;
        d = duration_of(deadline - now);
      }
      park(t, t->sem, d, NULL); /* stale signals only cause another turn */
    }
  } else {
    while (!__atomic_load_n(&w.woken, __ATOMIC_ACQUIRE)) {
      if (deadline && now_us() >= deadline)
        break;
      __mac_mp_blue_poll();
    }
  }
  if (!__atomic_load_n(&w.woken, __ATOMIC_ACQUIRE)) {
    __mac_ll_lock(&b->lock);
    if (!w.woken) {
      for (p = &b->head; *p; p = &(*p)->next)
        if (*p == &w) {
          *p = w.next;
          break;
        }
      __mac_ll_unlock(&b->lock);
      return ETIMEDOUT;
    }
    __mac_ll_unlock(&b->lock);
  }
  return 0;
}

/* Wakes up to n waiters on addr. */
static void futex_wake(volatile uint32_t *addr, int n) {
  struct bucket *b = bucket_of(addr);
  struct waiter **p, *w;
  __mac_ll_lock(&b->lock);
  for (p = &b->head; n > 0 && (w = *p) != NULL;) {
    if (w->addr == addr) {
      MPSemaphoreID sem = w->sem;
      *p = w->next;
      __atomic_store_n(&w->woken, 1, __ATOMIC_RELEASE); /* w may be gone after this */
      if (sem)
        MPSignalSemaphore(sem);
      n--;
    } else {
      p = &w->next;
    }
  }
  __mac_ll_unlock(&b->lock);
}

/* For pool.c's waiters: waits while *addr is expected (a task blocks on
   its semaphore; the main thread polls, serving the tasks), and wakes
   every waiter on addr. Callers check again after the wait. */
void __mac_mp_wait_word(volatile uint32_t *addr, uint32_t expected) {
  futex_wait(addr, expected, 0);
}

void __mac_mp_wake_word(volatile uint32_t *addr) {
  futex_wake(addr, INT_MAX);
}

/* ---- waking the main thread ----
   A task that leaves work for the main thread (a request, blue_call; a
   wait for memory, pool.c; a deferred thread start, pthread_create) wakes
   it from WaitNextEvent, so that an event loop that sleeps (the
   framework's sleeps up to 15 ticks) serves the task at once rather than
   when its sleep ends. This is the one way it is done:
   - One wake per turn of the main thread, however many tasks ask:
     wake_sent is set by the first task that asks and cleared at the start
     of the main thread's next service pass (serve_tasks), before it looks
     at the work. A task that asks after that sends another. Tasks that
     wait and fail in a loop (pool.c at overflow_max) therefore cannot keep
     several wakes going at once (fix2 runs os9-rvX8-Q*), and a task never
     wakes at every miss (the first review's wake storm).
   - The wake is WakeUpProcess, made by the waker, a small task of its own
     (made with the first worker, 16 KB of stack), never by the asking
     task: WakeUpProcess from a task does not come back until the main
     thread yields (one call held a task 1.07 to 1.18 s while the main
     thread computed, fixer runs os9-atk1-1, os9-atk1e-1; making it from a
     task of the allocating program's made its longest call 1.26 to 1.36 s
     against 0.07 to 0.63 s, os9-atk1one-F1/F2), so a task that spawns a
     thread and goes on is not held, and a task that waits is held no
     longer than its wait. Without a waker (it could not be made) the
     asking task makes the call itself.
   - Only on a task, and only when WakeUpProcess may be called from one
     (can_wake: the File Manager's Gestalt test). */
static MPSemaphoreID waker_sem;
static volatile uint32_t wake_sent;
static volatile uint32_t wake_own, wake_rest; /* whom the waker wakes: this program, others */
static volatile int hook_off;   /* _exit has begun its last part */

void __mac_mp_wake_main(void) {
  if (!can_wake || !task_self())
    return;
  if (__atomic_exchange_n(&wake_sent, 1, __ATOMIC_ACQ_REL))
    return;
  if (waker_sem) {
    __atomic_store_n(&wake_own, 1, __ATOMIC_RELEASE);
    MPSignalSemaphore(waker_sem);
  } else {
    WakeUpProcess(&our_psn);
  }
}

int __mac_mp_can_wake(void) {
  return can_wake;
}

/* Wakes the programs that sleep until something changes (proc.c). */
int __mac_mp_wake_others(void) {
  if (!__mac_mp || !task_self())
    return 0;
  if (!can_wake)
    return 1;                   /* they look again themselves */
  if (!waker_sem)
    return 0;
  if (!__atomic_exchange_n(&wake_rest, 1, __ATOMIC_ACQ_REL))
    MPSignalSemaphore(waker_sem);
  return 1;
}

/* ---- the main thread's share of the blue task (pacing) ----
   Mac OS 9 runs a task's synchronous File Manager call in the blue task,
   the main thread's: while it runs, the main thread's own code does not.
   Tasks that make such calls back to back took the main thread's whole
   share, so it stopped for as long as they went on: an event loop made no
   turn, exit never came, a main thread that waited in usleep never woke
   (reviews: a-files fmstarve, 0 or 1 turns of the main thread in 6 s;
   a-exit fstall and xq; a-e2e e2e_window, 4.5 to 7.4 s without a turn).
   The same holds for the network driver's work that a task's socket call
   brings about (socket.c, net_enter). So before each such call a task asks
   whether the main thread may be kept waiting (__mac_mp_pace):
   - The tasks make their File Manager calls one at a time (the turn,
     pace_turn): the File Manager runs one call at a time in the blue task
     anyway, and so the main thread waits behind one call at most, not one
     of each task (four of them kept it 0.1 s in one poll, e2e_window,
     diagnostic run D15-e2ew-1). A large read or write is made in pieces
     (fd.c, file_io).
   - The main thread waits in the library (a loop of polls,
     __mac_mp_blue_poll, each soon after the last: a lock, a join, a
     sleep, I/O), or sleeps in WaitNextEvent with time to spare for
     another call (the last one's length): the turns follow each other at
     once. A single poll of a thread that does not wait (sched_yield in an
     event loop) does not count.
   - The main thread runs its own code (it computes, draws, handles an
     event), or is in an event call that has run past its sleep: the
     tasks' calls may take half of the time, in runs of PACE_BURST_US at
     most (a call that took d is paid for with a gap of d, at most
     PACE_GAP_MAX_US); a quarter, in runs of PACE_BURST_UI_US, while the
     main thread runs an event loop (it made an event call in the last
     PACE_UI_US), so that it keeps three quarters and the loop turns.
     With bursts of calls instead the main thread stopped 0.6 to 0.7 s
     in one MPYield of its event loop (D12-e2ew-1 and D13-e2ew-1: 20
     calls of 128 KB in 736 ms); with 3 d for a main thread that only
     computes, 12 file threads took 196 to 200 s of fmstress's 200
     (runs V-stress-1..5; 37 to 43 s unpaced, 57 s routed on 085250f).
   - The main thread makes a File Manager call, opens the network driver
     or makes the spare streams (socket.c), or runs the tasks' requests
     (__mac_mp_blue_hold): the tasks start no new call until it is done
     (PACE_HOLD_MAX_US at most), so that it does not wait behind them.
     Open Transport reads the disk while it opens and makes streams, and
     the main thread's requests at the start of a program made it wait
     0.7 s behind four file threads (e2e_window, diagnostic run D9-e2ew-1).
   A socket call needs no turn (the driver's work comes later, at
   interrupt time, in the blue task). While the main thread is busy it
   takes PACE_SOCK_US of the same credit as the file calls: that work's
   length, which the library cannot see. Four tasks that connected and
   closed without a pause (a-exit xqN, about 90 calls a second) kept the
   main thread from its 2 s usleep for more than 450 s, on 085250f too
   (run V-xqN-1); it stopped wherever it was, in EventAvail, in the
   pool's lock, in a FlushVol (diagnostic runs D25-xqN to D31-xqN). It
   ran again with 10 ms a call (D32-xqN) and with 5 ms (S5-xqN-1, -2: five
   rounds each, 3 to 6 s a round); not with 1 ms (S4-xqN-1), nor with
   1 ms while the main thread ran the exit hooks (G-xqN-1). A read's call
   (TCPRcv, udpRead: no stream made, opened or closed) takes
   PACE_SOCK_CPU_US while the main thread computes (no poll in the
   library and no event call for PACE_CPU_US): with 5 ms, two threads'
   400 echo round trips beside a main thread that computed 8 s took the
   whole 8 s (mpnet G, run I-R-mpnet-1; 0.6 to 0.8 s unpaced; 0.83 to
   1.09 s with 1 ms, G-mpnet-1..3).
   A socket call also waits while the main thread is stuck in one poll,
   or in an event call past its sleep, for PACE_STARVE_US or more.
   Each change of the main thread's state wakes the tasks that hold
   (pace_epoch). Measured on Mac OS 9.2.1 under QEMU (one processor): see
   docs/threads.md. */
#define PACE_Q_US 20000ULL     /* a wait loop of the main thread lets the tasks go this long */
#define PACE_TIGHT_US 1000ULL  /* a poll this soon after the last is a wait loop */
#define PACE_P_US 20000ULL     /* a wait for the turn looks again after this long */
#define PACE_DUTY_UI 3         /* the gap after a call while an event loop is busy, in calls' lengths */
#define PACE_UI_US 1000000ULL  /* an event call this recent makes the main thread an event loop */
#define PACE_BURST_US 10000ULL /* the tasks' calls may go on this long before a gap */
#define PACE_BURST_UI_US 3000ULL /* this long while the main thread runs an event loop */
#define PACE_GAP_MAX_US 100000ULL
#define PACE_SLACK_US 2000ULL  /* past the sleep of an event call, the main thread is busy again */
#define PACE_SOCK_US 5000ULL   /* what a socket call costs of the tasks' credit */
#define PACE_SOCK_CPU_US 1000ULL /* a read's call while the main thread computes */
#define PACE_CPU_US 50000ULL   /* no poll and no event call this long: the main thread computes */
#define PACE_STARVE_US 30000ULL /* the main thread stuck this long in one wait: the socket calls hold */
#define PACE_HOLD_MAX_US 2000000ULL /* the most a task holds for the main thread's own call, or waits for a turn */
unsigned long __mac_pace_mode = 1; /* 0: no pacing (tests) */
unsigned long __mac_paced, __mac_paced_out; /* holds, and holds that timed out (tests) */
unsigned long __mac_paced_why[3];          /* holds for: main's own call, an event call, its own code (tests) */
volatile uint32_t __mac_main_hold;          /* (named for tests) */
#define main_hold __mac_main_hold
static volatile uint32_t pace_epoch;   /* changes with the main thread's state */
static volatile uint32_t pace_waiters;
static volatile uint32_t main_in_sys;
/* times in microseconds; written by the main thread, read by the tasks
   without a lock (a torn read only makes one hold longer or shorter) */
static volatile unsigned long long main_free_until, main_sleep_until, main_call_at, poll_end, main_ui_at;
static volatile uint32_t pace_turn;            /* a task makes a call in its turn */
static volatile unsigned long long turn_start, turn_next, turn_len;

static void pace_changed(void) {
  __atomic_fetch_add(&pace_epoch, 1, __ATOMIC_RELEASE);
  if (__atomic_load_n(&pace_waiters, __ATOMIC_ACQUIRE))
    futex_wake(&pace_epoch, INT_MAX);
}

/* The main thread polls at a wait (__mac_mp_blue_poll, main stack). */
static void main_at_wait(void) {
  unsigned long long now = now_us();
  if (now - poll_end < PACE_TIGHT_US) {
    main_free_until = now + PACE_Q_US;
    pace_changed();
  }
}

static void main_poll_done(void) {
  poll_end = now_us();
  if (__atomic_load_n(&pace_waiters, __ATOMIC_ACQUIRE))
    pace_changed();
}

/* The main thread's own disk or driver work (main thread or a proxy;
   nests): the tasks start no new call meanwhile. */
void __mac_mp_blue_hold(int on) {
  if (!__mac_mp || task_self())
    return;
  if (on)
    __atomic_fetch_add(&main_hold, 1, __ATOMIC_ACQ_REL);
  else if (__atomic_sub_fetch(&main_hold, 1, __ATOMIC_ACQ_REL) == 0)
    pace_changed();
}

/* The main thread enters an event call (sleep: WaitNextEvent's ticks) and
   comes back. They nest: WaitNextEvent calls GetNextEvent on Mac OS 9. */
static void main_sys_enter(long sleep) {
  int held = __atomic_load_n(&pace_waiters, __ATOMIC_ACQUIRE) != 0;
  if (__atomic_load_n(&main_in_sys, __ATOMIC_ACQUIRE)) {
    __atomic_fetch_add(&main_in_sys, 1, __ATOMIC_ACQ_REL);
    return;
  }
  main_ui_at = now_us();
  main_sleep_until = main_ui_at + (sleep > 0 ? (unsigned long long)sleep * 16667 : 0);
  __atomic_store_n(&main_in_sys, 1, __ATOMIC_RELEASE);
  pace_changed();
  /* the tasks that held start their calls now, while the main thread
     waits, not at the scheduler's next turn, which came after the main
     thread had left its event call and held them again (fmstarve with
     WaitNextEvent: 11 calls in 6 s with a 2 ms sleep between, run
     D5-starved2-1) */
  if (held)
    MPYield();
}

static void main_sys_leave(void) {
  if (__atomic_sub_fetch(&main_in_sys, 1, __ATOMIC_ACQ_REL) == 0)
    pace_changed();
}

static int main_free(unsigned long long now, int sys) {
  return now < main_free_until || (sys && now + turn_len < main_sleep_until + PACE_SLACK_US);
}

/* The main thread stuck in one of its polls (main_call_at), or in an
   event call long past its sleep (the reads may tear: a hint). */
static int main_stuck(unsigned long long now, int sys) {
  unsigned long long c = main_call_at;
  return (c && now - c >= PACE_STARVE_US) || (sys && now >= main_sleep_until + PACE_STARVE_US);
}

/* Before a task's File Manager call (fm 1) or socket call (fm 0; 2 for a
   read's call). Gives 1 when the task has the turn: then
   __mac_mp_pace_done must follow the call. */
static void pace_charge(unsigned long long now, unsigned long long d, int free);
int __mac_mp_pace(int fm) {
  unsigned long long first = 0;
  if (!(__mac_pace_mode & 1) || !__mac_mp || !task_self())
    return 0;
  for (;;) {
    uint32_t e = __atomic_load_n(&pace_epoch, __ATOMIC_ACQUIRE);
    unsigned long long now = now_us(), until;
    int sys = __atomic_load_n(&main_in_sys, __ATOMIC_ACQUIRE) != 0;
    int hold = __atomic_load_n(&main_hold, __ATOMIC_ACQUIRE) != 0 || (fm != 1 && main_stuck(now, sys));
    int fr = !hold && main_free(now, sys);
    if (!first)
      first = now;
    if (now - first >= PACE_HOLD_MAX_US) {
      __atomic_fetch_add(&__mac_paced_out, 1, __ATOMIC_RELAXED);
      return 0;
    }
    if (!hold && (fr || now >= turn_next)) {
      if (fm != 1) {
        if (!fr) {
          int cpu = fm == 2 && !sys && now - poll_end >= PACE_CPU_US && now - main_ui_at >= PACE_UI_US;
          pace_charge(now, cpu ? PACE_SOCK_CPU_US : PACE_SOCK_US, 0);
        }
        return 0;
      }
      /* the turn; one a task kept far too long (it ended in its call) is taken over */
      if (!__atomic_exchange_n(&pace_turn, 1, __ATOMIC_ACQ_REL) || now - turn_start > PACE_HOLD_MAX_US) {
        turn_start = now_us();
        return 1;
      }
    }
    if (first == now && !fr) {
      __atomic_fetch_add(&__mac_paced, 1, __ATOMIC_RELAXED);
      __mac_paced_why[hold ? 0 : sys ? 1 : 2]++;
    }
    __atomic_fetch_add(&pace_waiters, 1, __ATOMIC_ACQ_REL);
    until = now + PACE_P_US;
    if (!hold && !fr && turn_next > now && turn_next < until)
      until = turn_next;
    while (__atomic_load_n(&pace_epoch, __ATOMIC_ACQUIRE) == e && now_us() < until)
      futex_wait(&pace_epoch, e, until);
    __atomic_fetch_sub(&pace_waiters, 1, __ATOMIC_ACQ_REL);
  }
}

/* turn_next is a credit: the tasks' share 1/m of the time since it
   (PACE_BURST_US at most) is what their calls may still take, so that
   short calls go in runs and the tasks wait less often (a wait ends late:
   one gap of at least 1 ms after each call held fmstress's 12 threads to
   146 s, run F17-stress-1). A call that took d costs m d of it; a socket
   call, whose work comes later at interrupt time, PACE_SOCK_US. While the
   main thread waits the credit is full (free). */
static volatile long pace_lk;
static void pace_charge(unsigned long long now, unsigned long long d, int free) {
  int ui = now - main_ui_at < PACE_UI_US;
  long long m = 1 + (ui ? PACE_DUTY_UI : 1), burst = (long long)(ui ? PACE_BURST_UI_US : PACE_BURST_US) * m, cost, banked;
  __mac_ll_lock(&pace_lk);
  if (free) {
    turn_next = now - burst;
  } else {
    cost = m * (long long)d;
    if (cost > (long long)PACE_GAP_MAX_US)
      cost = PACE_GAP_MAX_US;
    banked = (long long)(now - turn_next);
    if (banked < 0)
      banked = 0;
    if (banked > burst)
      banked = burst;
    turn_next = now + cost - banked;
  }
  __mac_ll_unlock(&pace_lk);
}

/* After a call made in the task's turn. */
void __mac_mp_pace_done(void) {
  unsigned long long now = now_us(), d = now - turn_start;
  int sys = __atomic_load_n(&main_in_sys, __ATOMIC_ACQUIRE) != 0;
  turn_len = d;
  pace_charge(now, d, !__atomic_load_n(&main_hold, __ATOMIC_ACQUIRE) && main_free(now, sys));
  __atomic_store_n(&pace_turn, 0, __ATOMIC_RELEASE);
  pace_changed();
}

/* ---- the File Manager calls of a task (mp.h) ----

   Mac OS 9 runs a task's synchronous File Manager call in the main (blue)
   task and returns to the task when the File Manager has set ioResult; the
   main thread of the program need not run for it (the calls complete while
   it computes). But the system is not done with the parameter block then:
   it reads it again, through ioNamePtr, after the call has returned.
   Measured on Mac OS 9.2.1 under QEMU (one processor) with test fmreread
   (no C library calls: one task, 200 calls, its block and name in the
   heap; ioNamePtr set to a bad address for 20 ms after each call returns;
   a read in that window ends the program with an error of type 1):
     read again:      PBHGetFInfoSync, PBGetCatInfoSync of a file by name,
                      by index, and of a folder (index -1)
     not read again:  PBHCreateSync, PBHDeleteSync (also of a missing file),
                      PBHOpenSync, PBHSetFInfoSync, PBSetCatInfoSync,
                      PBHRenameSync, PBDirCreateSync, PBHGetVInfoSync,
                      PBGetFCBInfoSync, PBReadSync, PBHGetVolSync
   (one run each). When: PBGetCatInfoSync's block was still read when the
   bad address went in 1 ms or 10 ms after the return (PBHGetFInfoSync: 10
   ms), or was held for only 1 ms, and when the main thread spun without
   ever yielding (so it is not the main thread's own code that reads it);
   not when it went in 100 ms after (50 calls). And never once the task's
   next call has returned (below). Nothing is written late: blocks and
   names compared with a copy taken at the return were the same at the next
   call (probe fmlate, 948 calls a task, 1 to 4 tasks). The library's
   blocks and names were on the task's stack or in a block freed after the
   call, so the next lines of the task overwrote them, and the program died
   (tests mpio, atkfile, mpfile N).

   The cure: a task's block and name live in its own slots (struct
   fm_ring), from malloc's pool, made at its first call and kept for the
   task's life (they move with it to another thread record: worker_entry),
   never on the stack and never freed. When a worker's task ends (a big
   stack retired, make_idle) its ring stays with its record on the free
   list, and the next task to run that record uses it: its first call takes
   the slot after the last one used, so the old task's last slot is again
   written only after a later call has returned, as within one task. Each call takes the next slot, round
   the ring: the caller's block is copied in, with its name (and, for
   FMPB2, the second name), the call is made on the copy, and the block and
   the name are copied back. With two slots, a slot is written again only
   after the task's next call has returned, and by then the system has
   finished with the old call (measured below with MAC_FM_POISON_PREV; the
   same order the barrier call depends on). A ring is about 1.3 KB.

   The barrier (MAC_FM_BARRIER, and always for a call FMPB cannot copy):
   one more call, PBHGetVolSync with a block that is never changed and has
   no name, after each call: when it returns the system is done with the
   call before it. The block is the task's own (in its ring): one static
   block that two tasks hand to the File Manager at the same time is queued
   twice, and the program hangs (3 of 3 runs of atkfile with no gate). Only
   a task without a ring (no memory for it) uses the static block, inside
   the gate. With the slots the barrier is not needed (below), so it is not
   the default; it costs one more File Manager call for each call.

   The gate (MAC_FM_GATE): the tasks' calls one at a time, in the order
   they came (a ticket lock on the futex). Not needed either, and not the
   default. The first gate was a plain futex mutex, which one task could
   take again and again while the others waited: in atkfile's case C the
   main thread computed 15 rounds in 4 s instead of about 500 in 2 of 10
   runs, and its monitor thread (case D) waited 9.6 s. The main thread's
   own calls never take the gate: they go through the trap dispatcher as
   they always did.

   Measured with atkfile (P stripes of one file from 5 tasks, X no foreign
   data, C and R create/write/read/rename/stat/list/remove from 4 tasks
   while the main thread computes or waits, D 40 rounds of 4 tasks; every
   case passing counts as a pass) and mpfile, os9, one run each:
     slots, two a task (the default)       atkfile 10 of 10, mpfile 10 of 10
       and a bad ioNamePtr in the slot of
       the call before once a call returns atkfile 5 of 5
       and the barrier                     atkfile 10 of 10, mpfile 3 of 3
       and the gate                        atkfile 3 of 3
     one slot a task                       atkfile 3 of 3
     the caller's block and the barrier
       with the gate (the scheme before)   atkfile 3 of 3
     the caller's block, nothing else      atkfile: the program vanished in
                                           case D, 2 of 2
     slots, a bad ioNamePtr in the slot
       as soon as the call returns         error of type 1, 2 of 2
   So the system is done with a call once the task's next call has
   returned, and two slots a task, used in turn, are enough: the slot of a
   call is written again only after the call after it has returned. One
   slot also passed, but there the slot is overwritten before that.

   Multiple Users: while it is on, Mac OS 9 has a patch of its own on the File
   Manager's calls of every program, which makes more calls and waits until
   they are done. The system makes a task's call at interrupt level. When the
   patch then has to read the disk, the disk's interrupt is held off, the read
   never ends and the whole Mac hangs (the first git init after a login, of a
   limited user, of a normal one or of the owner; later the catalog is in the cache). So the
   main thread makes the tasks' calls then, as a cooperative program does
   (__mac_users_on, asked at each call: that can change while a program runs).
   MAC_FM_MAIN does it always.

   Virtual memory: while it is on, the same is done, for the same kind of
   hang. A big program (cargo, 50 MB, whose code Mac OS maps from its file)
   froze the whole Mac at its first open of a file after a start of the Mac:
   the task waited in PBHOpenSync, the main task waited inside the system for
   ever, and no disk was read any more (Mac OS 9.2.1 under QEMU, 512 MB and
   virtual memory of 990 MB; every run on one disk, with three builds of cargo,
   and none with virtual memory off). The likely reason is a page that has to
   come from the disk while the system makes the call at interrupt level. A
   small program, all of it in memory, does not show it. With the calls on the
   main thread, which may page, the same cargo works on the same disk. */
static volatile uint32_t fm_ticket, fm_turn;
static WDPBRec fm_barrier;

/* The scheme, chosen once (mp.h); 0, the default, is: slots, two a task,
   no barrier, no gate (measured above). */
unsigned long __mac_fm_flags;

#define FM_PB_MAX 128
#define FM_RING_MAX 2
#define FM_POISON ((StringPtr)0xDEAD0001UL)
struct fm_slot {
  union {
    char b[FM_PB_MAX];
    double align;
  } pb;
  unsigned char name[256];
  unsigned char name2[256];
};
struct fm_ring {
  unsigned next;
  unsigned long calls;
  WDPBRec barrier;
  struct fm_slot slot[FM_RING_MAX];
};

#define NAME_AT offsetof(HParamBlockRec, ioParam.ioNamePtr)
#define NAME2_AT offsetof(HParamBlockRec, ioParam.ioMisc)
_Static_assert(offsetof(CInfoPBRec, hFileInfo.ioNamePtr) == NAME_AT &&
                   offsetof(ParamBlockRec, ioParam.ioNamePtr) == NAME_AT &&
                   offsetof(WDPBRec, ioNamePtr) == NAME_AT && offsetof(FCBPBRec, ioNamePtr) == NAME_AT &&
                   offsetof(CMovePBRec, ioNamePtr) == NAME_AT && offsetof(CMovePBRec, ioNewName) == NAME2_AT,
               "the parameter blocks name their item at the same place");
_Static_assert(sizeof(HParamBlockRec) <= FM_PB_MAX && sizeof(CInfoPBRec) <= FM_PB_MAX &&
                   sizeof(ParamBlockRec) <= FM_PB_MAX,
               "a slot holds every parameter block the library uses");

static void gate_enter(void) {
  uint32_t me = __atomic_fetch_add(&fm_ticket, 1, __ATOMIC_ACQ_REL), t;
  while ((t = __atomic_load_n(&fm_turn, __ATOMIC_ACQUIRE)) != me)
    futex_wait(&fm_turn, t, 0);
}

static void gate_leave(void) {
  __atomic_fetch_add(&fm_turn, 1, __ATOMIC_RELEASE);
  futex_wake(&fm_turn, INT_MAX);
}

/* A task's call can fail with kMPInsufficientResourcesErr (-29298): the
   system had no room to pass the call to the blue task. Measured with
   atkdata (10 tasks: 8 appending small chunks, 2 path storms): 2 of 11
   runs failed with it, 4 and 6 calls at once (open, fstat, read, write),
   which the library reported as EIO. __mac_fm_pb waits and makes the call
   again (the block copied in afresh): 8 times after MPYield, then 1 ms
   apart, about 2 s in all before it gives up. With that, 16 of 16 runs
   passed, every file read back right; 4 of them made 6 or 7 calls again.
   __mac_fm_retries counts the calls made again (tests). */
unsigned long __mac_fm_retries;
#define FM_RETRY_MAX 2000

static void fm_backoff(unsigned n) {
  if (n < 8) {
    MPYield();
  } else {
    AbsoluteTime when = AddDurationToAbsolute(duration_of(1000), UpTime());
    MPDelayUntil(&when);
  }
  __atomic_fetch_add(&__mac_fm_retries, 1, __ATOMIC_RELAXED);
}

static StringPtr *name_in(void *pb, size_t at) {
  return (StringPtr *)((char *)pb + at);
}

/* The calling task's ring, made at its first call (NULL without memory). */
static struct fm_ring *ring_of(struct mp_thread *t) {
  if (!t->fm)
    t->fm = calloc(1, sizeof *t->fm);
  return t->fm;
}

/* A task's call made by the main thread (MAC_FM_MAIN). */
struct fm_main_call {
  short (*fn)(void *);
  void *pb;
  short err;
};

static void fm_on_main(void *arg) {
  struct fm_main_call *c = arg;
  c->err = c->fn(c->pb);
}

short __mac_fm_pb(short (*fn)(void *), void *pb, unsigned long size, int name2) {
  struct mp_thread *t;
  unsigned long fl = __mac_fm_flags;
  struct fm_ring *r, *slots = NULL;
  short err;
  int barrier = (fl & MAC_FM_BARRIER) != 0, gate, turn;
  if (!__mac_mp)
    return fn(pb);
  if (!(t = task_self())) {
    /* the main thread's own call: the tasks hold theirs until it is done */
    __mac_mp_blue_hold(1);
    err = fn(pb);
    __mac_mp_blue_hold(0);
    return err;
  }
  if ((fl & MAC_FM_MAIN) || __mac_users_on()) {
    struct fm_main_call c = {fn, pb, 0};
    __mac_blue_call(fm_on_main, &c);
    return c.err;
  }
  r = ring_of(t);
  turn = __mac_mp_pace(1);
  if (r && !(fl & MAC_FM_NO_SLOTS) && size <= FM_PB_MAX)
    slots = r;
  if (!slots && !(fl & MAC_FM_BARE))
    barrier = 1; /* the caller's block: the barrier keeps it safe */
  gate = (fl & MAC_FM_GATE) || (barrier && !r);
  if (gate)
    gate_enter();
  if (slots) {
    unsigned n = (fl >> MAC_FM_RING_SHIFT) & 0xF, k = r->next;
    struct fm_slot *s = &r->slot[k];
    StringPtr nm = *name_in(pb, NAME_AT), nm2 = name2 ? *name_in(pb, NAME2_AT) : NULL;
    if (n == 0)
      n = 2;
    if (n > FM_RING_MAX)
      n = FM_RING_MAX;
    r->next = k + 1 >= n ? 0 : k + 1;
    for (unsigned tries = 0;; tries++) {
      memcpy(s->pb.b, pb, size);
      if (nm) {
        memcpy(s->name, nm, (size_t)nm[0] + 1);
        *name_in(s->pb.b, NAME_AT) = s->name;
      }
      if (nm2) {
        memcpy(s->name2, nm2, (size_t)nm2[0] + 1);
        *name_in(s->pb.b, NAME2_AT) = s->name2;
      }
      err = fn(s->pb.b);
      if (err != kMPInsufficientResourcesErr || tries >= FM_RETRY_MAX)
        break;
      fm_backoff(tries);
    }
    memcpy(pb, s->pb.b, size);
    *name_in(pb, NAME_AT) = nm;
    if (nm)
      memcpy(nm, s->name, (size_t)s->name[0] + 1); /* the calls that give a name */
    if (name2)
      *name_in(pb, NAME2_AT) = nm2;
    if (fl & MAC_FM_POISON_NOW)
      *name_in(s->pb.b, NAME_AT) = FM_POISON;
    if ((fl & MAC_FM_POISON_PREV) && r->calls > 0 && n > 1)
      *name_in(r->slot[k == 0 ? n - 1 : k - 1].pb.b, NAME_AT) = FM_POISON;
    r->calls++;
  } else {
    for (unsigned tries = 0;; tries++) {
      err = fn(pb);
      if (err != kMPInsufficientResourcesErr || tries >= FM_RETRY_MAX)
        break;
      fm_backoff(tries);
    }
  }
  if (barrier)
    PBHGetVolSync(r ? &r->barrier : &fm_barrier);
  if (gate)
    gate_leave();
  if (turn)
    __mac_mp_pace_done();
  return err;
}

/* FMSYNC's halves (mp.h): the gate, and the barrier before it is left. */
void __mac_fm_enter(void) {
  struct mp_thread *t;
  if (!__mac_mp || !(t = task_self()))
    return;
  if ((__mac_fm_flags & MAC_FM_GATE) || !ring_of(t))
    gate_enter();
}

short __mac_fm_leave(short err) {
  struct mp_thread *t;
  if (__mac_mp && (t = task_self())) {
    struct fm_ring *r = t->fm;
    PBHGetVolSync(r ? &r->barrier : &fm_barrier);
    if ((__mac_fm_flags & MAC_FM_GATE) || !r)
      gate_leave();
  }
  return err;
}

/* ---- folder listings against changes (mp.h) ----
   A listing reads a folder by index, one call an item; a create, delete or
   rename by another thread between two of those calls shifts the indexes,
   so the listing misses an item or gives one twice (a-files runs
   S1-direct: 119 missing and 119 twice in 3077 listings), which the
   routed calls never did (the main thread made them one at a time). So the
   changes of the folder tree share one word with the listings: a change
   counts itself in (any number at once), and a listing sets the top bit,
   which keeps new changes out, and waits until the ones in progress are
   done. One listing at a time. Turns alternate: a listing does not start
   while changes wait that an earlier listing kept out (cat_waiting), so
   two threads that list again and again cannot keep the changes out for
   good (a first version without it kept the main thread's fopen waiting
   for more than 60 s behind two listers, run F2-listd-2). */
#define CAT_LISTING 0x80000000u
volatile uint32_t __mac_cat_word; /* (named for tests) */
#define cat_word __mac_cat_word
static volatile uint32_t cat_waiting; /* changes waiting for a listing to end */

void __mac_cat_change_begin(void) {
  int counted = 0;
  if (!__mac_mp)
    return;
  for (;;) {
    uint32_t s = __atomic_load_n(&cat_word, __ATOMIC_ACQUIRE);
    if (s & CAT_LISTING) {
      if (!counted) {
        counted = 1;
        __atomic_fetch_add(&cat_waiting, 1, __ATOMIC_ACQ_REL);
      }
      futex_wait(&cat_word, s, 0);
    } else if (__atomic_compare_exchange_n(&cat_word, &s, s + 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      if (counted && __atomic_sub_fetch(&cat_waiting, 1, __ATOMIC_ACQ_REL) == 0)
        futex_wake(&cat_waiting, INT_MAX);
      return;
    }
  }
}

void __mac_cat_change_end(void) {
  if (!__mac_mp)
    return;
  if (__atomic_sub_fetch(&cat_word, 1, __ATOMIC_ACQ_REL) == CAT_LISTING)
    futex_wake(&cat_word, INT_MAX);
}

void __mac_cat_list_begin(void) {
  uint32_t s, w;
  if (!__mac_mp)
    return;
  for (;;) {
    s = __atomic_load_n(&cat_word, __ATOMIC_ACQUIRE);
    if (s & CAT_LISTING)
      futex_wait(&cat_word, s, 0);
    else if ((w = __atomic_load_n(&cat_waiting, __ATOMIC_ACQUIRE)) != 0)
      futex_wait(&cat_waiting, w, 0); /* the changes' turn */
    else if (__atomic_compare_exchange_n(&cat_word, &s, s | CAT_LISTING, 0, __ATOMIC_ACQ_REL,
                                         __ATOMIC_ACQUIRE))
      break;
  }
  while ((s = __atomic_load_n(&cat_word, __ATOMIC_ACQUIRE)) != CAT_LISTING)
    futex_wait(&cat_word, s, 0);
}

void __mac_cat_list_end(void) {
  if (!__mac_mp)
    return;
  __atomic_fetch_and(&cat_word, ~CAT_LISTING, __ATOMIC_ACQ_REL);
  futex_wake(&cat_word, INT_MAX);
}

/* ---- renames against lookups (mp.h) ----
   rename over an existing file puts it aside and then renames the new one
   to its place; a thread that looked the name up in between found nothing
   (a-files runs S3-atomic2: readers missed the target 4 times in 2300
   opens), and two renames onto one name mixed their steps (ENOENT). So
   renames are made one at a time (repl_lock, a mutex: any thread, the main
   thread polling as in its other waits), with repl_gen odd while one is in
   progress, and a lookup that finds no file looks again, under the lock,
   when a rename overlapped it. */
static int mlock(pthread_mutex_t *m, const struct timespec *abstime, int try);
int __mac_mp_mutex_unlock(pthread_mutex_t *m);
static pthread_mutex_t repl_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile uint32_t repl_gen;

void __mac_replace_lock(int on) {
  if (!__mac_mp)
    return;
  if (on) {
    mlock(&repl_lock, NULL, 0);
    __atomic_fetch_add(&repl_gen, 1, __ATOMIC_ACQ_REL);
  } else {
    if (repl_gen & 1)
      __atomic_fetch_add(&repl_gen, 1, __ATOMIC_ACQ_REL);
    __mac_mp_mutex_unlock(&repl_lock);
  }
}

unsigned long __mac_replace_gen(void) {
  return __mac_mp ? __atomic_load_n(&repl_gen, __ATOMIC_ACQUIRE) : 0;
}

int __mac_replace_overlap(unsigned long g) {
  if (!__mac_mp || (!(g & 1) && __atomic_load_n(&repl_gen, __ATOMIC_ACQUIRE) == g))
    return 0;
  mlock(&repl_lock, NULL, 0); /* the rename is done: look again, none starts meanwhile */
  return 1;
}

/* A create without this came between two steps of a rename: the old item
   was already aside and the new one not yet in its place, so the rename
   failed with EEXIST, and the old item stayed under the name ~renameN (75
   of 1500 renames beside a thread that opened the path with O_CREAT). */
void __mac_create_begin(void) {
  if (!__mac_mp)
    return;
  mlock(&repl_lock, NULL, 0);
  __mac_cat_change_begin();
}

void __mac_create_end(void) {
  if (!__mac_mp)
    return;
  __mac_cat_change_end();
  __mac_replace_lock(0); /* repl_gen has not changed: no lookup looks again */
}

/* The calls the calling task made through its slots (tests). */
unsigned long __mac_fm_task_calls(void) {
  struct mp_thread *t = __mac_mp ? task_self() : NULL;
  return t && t->fm ? t->fm->calls : 0;
}

unsigned long __mac_mp_self_sem(void) {
  struct mp_thread *t = task_self();
  return t ? (unsigned long)t->sem : 0;
}

void __mac_mp_block(unsigned long long deadline) {
  struct mp_thread *t = task_self();
  Duration d = kDurationForever;
  if (!t)
    return;
  __mac_mp_task_check();
  if (deadline) {
    unsigned long long now = now_us();
    if (now >= deadline)
      return;
    d = duration_of(deadline - now);
  }
  park(t, t->sem, d, NULL);
}

/* ---- requests to the main thread ---- */

/* A request: a call that a task asks the main thread to make. It lives on
   the task's stack until done is set. A request that may wait (wait set: a
   socket, a pipe, the console, the resolver) runs in a proxy, a Thread
   Manager thread of the main task, so that it waits as cooperative code
   does (__mac_wait) while the main thread goes on and runs the other
   requests; the others (files, directories, exit) never wait and run on the
   main thread itself, at its next wait. */
struct request {
  struct request *next;
  void (*fn)(void *);
  void *arg;
  int err;
  int wait;
  volatile uint32_t done;
};

static volatile long req_lock;
static struct request *req_head, **req_tail = &req_head;
static int servicing;
static int in_hook; /* the main thread is in event_hook (below) */

/* Owed: the number of requests queued that the main thread has not yet
   taken up (service), and since when there has been at least one (now_us;
   an approximation of the oldest request's age, kept without a lock: it is
   only a hint). A request a proxy is making (a socket's or the console's
   wait) is no longer owed: the main thread is not what it waits for. The main (blue) task can be starved:
   under Mac OS 9 the completions and deferred tasks of the network driver
   run in it, ahead of the program, and tasks that start driver calls as
   fast as they end (gxexit: connections made and dropped without a pause,
   about 300 a second) can leave it no time at all. Its code then stops
   wherever it is (in EventAvail, in a File Manager call of a proxy, in a
   TCPCreate: dbg copy, runs J-1, K-1, Q-1, R-1), for a minute or for good,
   and the requests wait with it: the exit's among them. socket.c's tasks
   back off while a request has waited long (net_enter). */
static volatile long owed;
static volatile unsigned long long owed_since;

unsigned long __mac_mp_main_owed_us(void) {
  unsigned long long since = owed_since, now;
  if (!__atomic_load_n(&owed, __ATOMIC_ACQUIRE) || !since)
    return 0;
  now = now_us();
  return now > since ? (unsigned long)(now - since) : 0;
}

static void blue_call(void (*fn)(void *), void *arg, int wait) {
  struct mp_thread *t = task_self();
  struct request r;
  if (!t) {
    fn(arg);
    return;
  }
  r.fn = fn;
  r.arg = arg;
  r.err = t->err;
  r.wait = wait;
  r.done = 0;
  r.next = NULL;
  if (__atomic_fetch_add(&owed, 1, __ATOMIC_ACQ_REL) == 0)
    owed_since = now_us();
  __mac_ll_lock(&req_lock);
  *req_tail = &r;
  req_tail = &r.next;
  __mac_ll_unlock(&req_lock);
  /* A program that sleeps in WaitNextEvent (a GUI's event loop) runs the
     request at once rather than when its sleep ends. */
  __mac_mp_wake_main();
  while (!__atomic_load_n(&r.done, __ATOMIC_ACQUIRE))
    futex_wait(&r.done, 0, 0);
  t->err = r.err;
}

void __mac_blue_call(void (*fn)(void *), void *arg) {
  blue_call(fn, arg, 0);
}

void __mac_blue_call_wait(void (*fn)(void *), void *arg) {
  blue_call(fn, arg, 1);
}

/* Makes a request's call on the current (blue) thread and tells the task.
   errno is the blue errno, which each thread of the main task keeps across
   its switches (thread.c's yield). */
static void run_request(struct request *r) {
  int saved = main_rec.err;
  main_rec.err = r->err;
  r->fn(r->arg);
  r->err = main_rec.err;
  main_rec.err = saved;
  __atomic_store_n(&r->done, 1, __ATOMIC_RELEASE);
  futex_wake(&r->done, 1); /* r may be gone after this */
}

/* ---- proxies ---- */

/* A proxy is a cooperative Thread Manager thread of the main task that
   makes the requests that may wait. One proxy makes one request at a time;
   a proxy with nothing to do waits in the stopped state on the idle list,
   and is reused. They are made when needed and never freed (at most as many
   as tasks wait in such calls at once). Without the Thread Manager a
   request that may wait runs on the main thread, as the others do. */
#define PROXY_STACK (48 * 1024L)

struct proxy {
  struct proxy *next;           /* the idle list */
  ThreadID id;
  struct request *volatile req; /* the request to make */
  int stack_known;
  struct __mac_stack stack;     /* for the stack checks (stack.c) */
};

static struct proxy *idle_proxies;
static int proxies_made;

static pascal void *proxy_entry(void *param) {
  struct proxy *px = param;
  ThreadID id;
  UInt32 free_bytes = 0;
  if (GetCurrentThread(&id) == noErr && ThreadCurrentStackSpace(id, &free_bytes) == noErr) {
    __mac_stack_thread_start(&px->stack, id, free_bytes);
    px->stack_known = px->stack.lo != NULL;
  }
  __mac_stack_current = px->stack_known ? &px->stack : NULL;
  for (;;) {
    struct request *r = px->req;
    if (r) {
      px->req = NULL;
      run_request(r);
    }
    /* No switch can come between these two steps (the threads are
       cooperative), so a proxy on the list is always stopped. */
    px->next = idle_proxies;
    idle_proxies = px;
    SetThreadState(kCurrentThreadID, kStoppedThreadState, kNoThreadID);
    __mac_stack_current = px->stack_known ? &px->stack : NULL;
  }
  return NULL;
}

/* Gives a request to a proxy; 0 when there is none to be had. */
static int to_proxy(struct request *r) {
  struct proxy *px = idle_proxies;
  if (px) {
    idle_proxies = px->next;
    px->req = r;
    if (SetThreadState(px->id, kReadyThreadState, kNoThreadID) == noErr)
      return 1;
    px->req = NULL; /* cannot happen; keep the proxy out of use */
    return 0;
  }
  if (!__mac_have_thread_manager())
    return 0;
  px = calloc(1, sizeof *px);
  if (!px)
    return 0;
  px->req = r;
  if (NewThread(kCooperativeThread, proxy_entry, px, PROXY_STACK, kCreateIfNeeded, NULL,
                &px->id) != noErr) {
    free(px);
    return 0;
  }
  proxies_made++;
  return 1;
}

/* Makes an idle proxy ahead of need (start-up): it parks itself on the idle
   list the first time the main thread yields. */
static int make_proxy(void) {
  struct proxy *px;
  if (!__mac_have_thread_manager())
    return 0;
  px = calloc(1, sizeof *px);
  if (!px)
    return 0;
  if (NewThread(kCooperativeThread, proxy_entry, px, PROXY_STACK, kCreateIfNeeded, NULL,
                &px->id) != noErr) {
    free(px);
    return 0;
  }
  proxies_made++;
  return 1;
}

/* The number of proxies made, for tests. */
int __mac_mp_proxies(void) {
  return proxies_made;
}

/* Runs the queued requests (main thread only; not nested), or hands them to
   proxies. */
static int serve_hold; /* service() holds the tasks (__mac_mp_blue_hold) */
static void service(void) {
  struct request *r;
  if (servicing)
    return;
  servicing = 1;
  for (;;) {
    __mac_ll_lock(&req_lock);
    r = req_head;
    if (r) {
      req_head = r->next;
      if (!req_head)
        req_tail = &req_head;
    }
    __mac_ll_unlock(&req_lock);
    if (!r)
      break;
    if (__atomic_fetch_sub(&owed, 1, __ATOMIC_ACQ_REL) == 1)
      owed_since = 0;
    if (r->wait && to_proxy(r))
      continue;
    /* The tasks start no new File Manager call while the main thread runs
       a request for one of them: its own disk or driver work would wait
       behind theirs (pacing, above). */
    if (!serve_hold) {
      serve_hold = 1;
      __mac_mp_blue_hold(1);
    }
    run_request(r);
  }
  if (serve_hold) {
    serve_hold = 0;
    __mac_mp_blue_hold(0);
  }
  servicing = 0;
}

/* Called by a request that does not come back (exit, _exit): the main
   thread's waits in what it runs (the exit hooks) then service the other
   requests again, also when the request was run from event_hook. */
void __mac_mp_leave_service(void) {
  servicing = 0;
  in_hook = 0;
  if (serve_hold) {
    serve_hold = 0;
    __mac_mp_blue_hold(0);
  }
}

/* ---- task death ---- */

/* Writes to the console through the routed write (route.c): from a task it
   is a request, so the console window is drawn by the main thread. */
static void put(const char *s) {
  write(2, s, strlen(s));
}

static void put_hex(unsigned long v) {
  char buf[11];
  int i;
  buf[0] = '0';
  buf[1] = 'x';
  for (i = 0; i < 8; i++)
    buf[2 + i] = "0123456789abcdef"[(v >> (28 - 4 * i)) & 15];
  buf[10] = 0;
  put(buf);
}

static void poll_terminations(void) {
  void *p1, *p2, *p3;
  while (term_queue &&
         MPWaitOnQueue(term_queue, &p1, &p2, &p3, kDurationImmediate) == noErr) {
    if ((long)p3 != TASK_DONE) {
      put("\nthread crashed: an MP task ended with status ");
      put_hex((unsigned long)p3);
      put(" (an exception); the program ends\n");
      _exit(134);
    }
  }
}

/* ---- the main thread's wait ---- */

static void workers_service(void);
static int in_poll; /* the main thread's own EventAvail (__mac_mp_blue_poll) */
static unsigned long poll_tick; /* TickCount at the main thread's last library wait */

/* socket.c: makes spare TCP streams for the tasks when they are short
   (set when the .IPP driver is opened in MP mode). */
void (*__mac_sock_idle)(void);

/* What the main thread does for the tasks at each of its waits, in the
   library (__mac_mp_blue_poll) and in the program's event calls
   (event_hook): it is the same list in both. Main thread's own stack only,
   so that an exit request runs there and not on a proxy's. The wake flag
   is cleared first, so that a task that leaves work after this point wakes
   the main thread again (__mac_mp_wake_main). */
static void serve_tasks(void) {
  __atomic_store_n(&wake_sent, 0, __ATOMIC_RELEASE);
  service();
  poll_terminations();
  if (__mac_sock_idle)
    __mac_sock_idle();
  __mac_pool_service();
  workers_service();
}

static void blue_poll(int events);

void __mac_mp_blue_poll(void) {
  blue_poll(1);
}

void __mac_mp_serve_poll(void) {
  blue_poll(0);
}

void __mac_mp_wait_quiet(void) {
  if (task_self())
    MPYield();
  else
    blue_poll(2);
}

/* events: 0, no event call; 1, one at every tick; 2, a wait: when no task
   needs the main thread, it gives the other programs their turn at once and
   sleeps, instead of looking again and again until the next tick (an idle server
   kept the processor busy). */
static void blue_poll(int events) {
  static unsigned long last;
  unsigned long now;
  unsigned long long outer = 0;
  int on_main = on_main_stack(stack_pointer());
  int quiet = events == 2 && on_main && !hook_off && !__mac_mp_threads_running() &&
              (__mac_me || __mac_children || __mac_wait_events());
  now = TickCount();
  if (on_main) {
    /* the whole poll counts for main_stuck: the blue task can stop
       anywhere in it (in EventAvail, in a lock of the pool, in a proxy's
       turn: diagnostic runs D25-xqN to D28-xqN) */
    outer = main_call_at;
    if (!outer)
      main_call_at = now_us();
    poll_tick = now;
    main_at_wait();
    serve_tasks();
  }
  if (now != last || quiet) {
    long *a5 = *(long **)0x904;
    int saved = errno;
    short take = on_main && !hook_off ? __mac_wait_events() : 0;
    last = now;
    if (on_main && !hook_off)
      __mac_proc_hook();        /* signals, and the children's output (proc.c) */
    if (events && a5 && *a5) {
      EventRecord ev;
      Boolean got = false;
      in_poll = 1;
      if (quiet) {
        got = WaitNextEvent(take, &ev, __mac_wait_ticks(), NULL);
        __mac_waited();
      } else if (take || __mac_me || __mac_children)
        got = WaitNextEvent(take, &ev, __mac_me || __mac_children, NULL); /* EventAvail gives a child no time */
      else
        EventAvail(0, &ev);
      in_poll = 0;
      if (got)
        __mac_wait_event(&ev);
    }
    errno = saved;
  }
  __mac_blue_yield(); /* the proxies, and the main thread from a proxy */
  MPYield();
  if (on_main) {
    main_call_at = outer;
    main_poll_done();
  }
}

/* ---- the main thread's service inside the program's event calls ----
   The main thread serves the tasks at its waits inside the library. A
   program that waits only in the Toolbox (an event loop of WaitNextEvent
   alone, ModalDialog, an alert, Standard File) would leave them waiting
   until it next called the library: a routed file call made 0.5 s into
   4 s of WaitNextEvent, ModalDialog or CustomGetFile returned 3.5 s
   later, after the program's next library wait, and a deferred thread
   start the same (w-heap runs H0-modal-1, H3-modal-4). So in MP mode the
   library patches GetNextEvent and WaitNextEvent, the event calls the
   Toolbox's modal loops make (EventAvail is left alone: a loop that only
   polls it must not see memory move): the patch serves the tasks
   (requests, memory waiters, deferred starts, ended tasks, and a turn for
   the proxies that are busy), then makes the call, then serves again (a
   task's WakeUpProcess ends the sleep of WaitNextEvent). These calls may
   move memory, so the Memory Manager may be called there; they are never
   made at interrupt time. The service runs only on the main thread's own
   stack (not in a proxy), never inside the library's own service, and not
   nested. The patches are the application's own: the Process Manager
   swaps them out with the program and drops them when it quits.
   MenuSelect and DragWindow make event calls of their own while they
   track the mouse on Mac OS 9, so the service runs inside them too (a-heap
   run TR-X-1: 4 calls, all served, in 4 s of MenuSelect; 2 in DragWindow;
   the Toolbox itself may move memory there). Not covered: what tracks the
   mouse without an event call (a StillDown loop: 0 calls in TR-X-1). */
static UniversalProcPtr old_gne, old_wne;

/* _exit (exit.c), before the console's last wait: the patches serve no
   more, as that wait does not (console.c). */
void __mac_mp_service_off(void) {
  hook_off = 1;
}
/* ProcInfo: pascal, a Boolean result, the parameters' sizes */
enum {
  GNE_INFO = kPascalStackBased | (1 << 4) | (2 << 6) | (3 << 8),
  WNE_INFO = kPascalStackBased | (1 << 4) | (2 << 6) | (3 << 8) | (3 << 10) | (3 << 12)
};

/* Tells if a proxy has a request (main thread). */
static int proxy_busy(void) {
  struct proxy *px;
  int idle = 0;
  for (px = idle_proxies; px; px = px->next)
    idle++;
  return idle < proxies_made;
}

int __mac_mp_serving(void) {
  return in_hook || in_poll || servicing;
}

static void event_hook(void) {
  int saved;
  if (hook_off || in_hook || in_poll || servicing || !on_main_stack(stack_pointer()))
    return;
  in_hook = 1;
  saved = errno;
  serve_tasks();
  /* The proxies get a turn here only when the main thread has not waited
     in the library for two ticks (a modal loop, or an event loop that
     never yields): a framework event loop yields to them at its
     sched_yield, and a turn at each event call as well cost that loop
     half its turns: stress_window made 183 idle calls in its run against
     412 on the library before the patches (w-heap runs T-sw6-1, T-swc-1),
     and 378 to 386 with this rule (T-sw7-1..4). */
  if (proxy_busy() && TickCount() - poll_tick >= 2)
    __mac_blue_yield();
  errno = saved;
  in_hook = 0;
}

static pascal Boolean gne_patch(short mask, EventRecord *ev) {
  Boolean r;
  int top = on_main_stack(stack_pointer()) && !in_poll;
  event_hook();
  if (top && !hook_off)
    __mac_proc_hook();
  if (top)
    main_sys_enter(0);
  r = (Boolean)CallUniversalProc(old_gne, GNE_INFO, mask, ev);
  if (top)
    main_sys_leave();
  event_hook();
  return r;
}

static pascal Boolean wne_patch(short mask, EventRecord *ev, long sleep, RgnHandle rgn) {
  Boolean r;
  int top = on_main_stack(stack_pointer()) && !in_poll;
  event_hook();
  if (top && !hook_off)
    __mac_proc_hook();
  if (top)
    main_sys_enter(sleep);
  r = (Boolean)CallUniversalProc(old_wne, WNE_INFO, mask, ev, sleep, rgn);
  if (top)
    main_sys_leave();
  event_hook();
  return r;
}

static void patch(UniversalProcPtr *old, ProcPtr fn, ProcInfoType info, unsigned short trap) {
  UniversalProcPtr upp = NewRoutineDescriptor(fn, info, GetCurrentArchitecture());
  if (!upp)
    return;
  *old = (UniversalProcPtr)GetToolTrapAddress(trap);
  SetToolTrapAddress((ProcPtr)upp, trap);
}

/* MP mode, at start-up (main thread). */
static void install_event_hooks(void) {
  patch(&old_gne, (ProcPtr)gne_patch, GNE_INFO, 0xA970 /* _GetNextEvent */);
  patch(&old_wne, (ProcPtr)wne_patch, WNE_INFO, 0xA860 /* _WaitNextEvent */);
}

void __mac_mp_wait(void) {
  if (task_self())
    MPYield();
  else
    __mac_mp_blue_poll();
}

int __mac_mp_sched_yield(void) {
  __mac_mp_wait();
  return 0;
}

#define NAP_US 50000ULL
int __mac_mp_nanosleep(const struct timespec *req) {
  unsigned long long us = (unsigned long long)req->tv_sec * 1000000 +
                          (unsigned long)((req->tv_nsec + 999) / 1000);
  unsigned long long end = now_us() + us;
  struct mp_thread *t = task_self();
  if (t) {
    __mac_mp_task_check();
    while (now_us() < end) {
      unsigned long long left = end - now_us();
      AbsoluteTime when;
      if (__mac_canceled() || __mac_thread_signal())
        return -1;
      if (left > NAP_US)
        left = NAP_US;          /* neither of the two wakes it */
      when = AddDurationToAbsolute(duration_of(left), UpTime());
      park(t, 0, 0, &when);
    }
    return 0;
  }
  __mac_wait_over();
  if (us < 0x7FFFFFFFULL * 16000) {
    unsigned long till = TickCount() + (unsigned long)(us * 60 / 1000000);
    __mac_wait_till(till | !till);
  }
  __mac_mp_wait_quiet();
  while (now_us() < end) {
    if (__mac_canceled() || __mac_thread_signal()) {
      __mac_wait_over();
      return -1;
    }
    __mac_mp_wait_quiet();
  }
  __mac_wait_over();
  return 0;
}

/* ---- stacks ---- */

/* On a task: its stack, without the reserve below it. 0 on another thread. */
int __mac_mp_task_stack(char **lo, char **hi) {
  struct mp_thread *t;
  if (!__mac_mp || !whoami(&t))
    return 0;
  *lo = t && t->lo ? t->lo + TASK_RESERVE : NULL;
  *hi = t ? t->hi : NULL;
  return 1;
}

void __mac_mp_task_check(void) {
  struct mp_thread *t = task_self();
  char *sp;
  if (!t || !t->lo)
    return;
  sp = stack_pointer();
  if (sp < t->lo + TASK_RESERVE) {
    unsigned long size = t->size;
    t->lo = NULL;
    put("\nstack overflow: fewer than 4096 bytes left (stack of ");
    put_hex(size);
    put(" bytes, an MP task)\n");
    abort();
  }
}

int __mac_mp_task_stack_check(void) {
  struct mp_thread *t;
  char *sp;
  if (!__mac_mp || !whoami(&t))
    return 0;
  if (t && t->lo && (sp = stack_pointer()) < t->lo + TASK_RESERVE)
    __mac_mp_task_check();
  return 1;
}

/* ---- start-up ---- */

/* Tells if a weakly imported function is there. */
#define PRESENT(f) present((void *)(f))
static int present(void *f) {
  void *volatile p = f;
  return p != NULL;
}

/* What the tasks may call themselves (mp.h): TN2006 says to test
   gestaltMPCallableAPIsAttr rather than the system version, and that with a
   CarbonLib older than 1.2.5 the File Manager, Device Manager, Process
   Manager and Deferred Task Manager calls crash from a task once a CarbonLib
   program has run. gestaltMPTrapCalls (bit 2) is not used: nothing says
   which calls it covers. Deferred tasks are MP-safe from Mac OS 9.0. */
static void io_init(void) {
  long mpsc = 0, cbon = 0, sysv = 0;
  unsigned long bits = __mac_thread_config_bits();
  int carbon_ok = __mac_gestalt('cbon', &cbon) != noErr || cbon >= 0x125;
  int fm, dm, dt;
  WDPBRec pb;
  if (__mac_gestalt('mpsc', &mpsc) != noErr)
    mpsc = 0;
  if (__mac_gestalt(gestaltSystemVersion, &sysv) != noErr)
    sysv = 0;
  fm = (mpsc & (1L << 0)) && carbon_ok;
  dm = (mpsc & (1L << 1)) && carbon_ok;
  dt = dm && sysv >= 0x900;
  /* The tasks make their own file calls unless the program routes them
     (mp.h; the slots above make the calls safe). */
  __mac_mp_fm = fm && !(bits & MAC_THREAD_CONFIG_ROUTED_FILES);
  __mac_mp_net = dm && dt && !(bits & MAC_THREAD_CONFIG_ROUTED_NET);
  if (fm && GetCurrentProcess(&our_psn) == noErr)
    can_wake = 1;
  /* The current folder, for the tasks' path calls (path.c). */
  memset(&pb, 0, sizeof pb);
  if (PBHGetVolSync(&pb) == noErr)
    __mac_cwd_set(pb.ioWDVRefNum, pb.ioWDDirID);
}

/* AltiVec: at a switch between tasks Mac OS keeps only the vector registers
   whose bit in VRSAVE is set. The main thread starts with one of them and a
   task with none, and a compiler for this target need not set the bits
   (LLVM's does not without its PPCMacVRSAVE pass). Code with vector
   registers then loses their values now and then. So every thread marks all
   of them. The Thread Manager leaves VRSAVE alone: the cooperative threads
   have the main thread's. */
/* Gestalt.h does not name them */
enum { PROCESSOR_FEATURES = 'ppcf', HAS_VECTORS = 4 };
static int has_vectors;

static void keep_vectors(void) {
  if (has_vectors)
    __asm__ volatile("mtspr 256, %0" : : "r"(0xFFFFFFFFul));
}

/* The flags, for tests: bit 0 files, bit 1 sockets, bit 2 WakeUpProcess. */
int __mac_mp_io_flags(void) {
  return __mac_mp_fm | __mac_mp_net << 1 | can_wake << 2;
}

void __mac_mp_init(void) {
  extern const struct __mac_stack *__mac_main_stack(void);
  extern int __mac_pool_mp_ok(void);
  long features;
  has_vectors = Gestalt(PROCESSOR_FEATURES, &features) == noErr &&
                (features & 1L << HAS_VECTORS);
  keep_vectors();
  main_stack = __mac_main_stack();
  if (__mac_thread_config_mode() != MAC_THREAD_CONFIG_AUTO)
    return;
  if (!PRESENT(_MPIsFullyInitialized) || !PRESENT(MPTaskIsPreemptive) ||
      !PRESENT(MPAllocateAligned) || !PRESENT(MPFree) || !PRESENT(MPGetAllocatedBlockSize) ||
      !PRESENT(MPRemoteCall) || !PRESENT(MPDelayUntil) ||
      !PRESENT(MPAllocateTaskStorageIndex) || !PRESENT(MPSetTaskStorageValue) ||
      !PRESENT(MPGetTaskStorageValue) || !PRESENT(MPCreateTask) ||
      !PRESENT(MPCreateSemaphore) || !PRESENT(MPSignalSemaphore) ||
      !PRESENT(MPWaitOnSemaphore) || !PRESENT(MPDeleteSemaphore) ||
      !PRESENT(MPCreateQueue) || !PRESENT(MPWaitOnQueue) || !PRESENT(MPCurrentTaskID) ||
      !PRESENT(MPYield) || !PRESENT(MPProcessorsScheduled) || !PRESENT(UpTime) ||
      !PRESENT(AddDurationToAbsolute) || !PRESENT(AbsoluteToNanoseconds))
    return;
  if (!_MPIsFullyInitialized())
    return;
  if (MPAllocateTaskStorageIndex(&tls_index) != noErr)
    return;
  if (MPCreateQueue(&term_queue) != noErr) {
    term_queue = 0;
    return;
  }
  /* malloc's pool (pool.c) is shared with the tasks: MP mode needs one of
     64 KiB at least, and room in the heap for a task's stack. */
  if (!__mac_pool_mp_ok())
    return;
  main_rec.state = RUNNING;
  __mac_time_init_mp();
  /* Gestalt, whose answer it keeps, gives a task a wrong one (longname.c). */
  (void)__mac_long_names();
  (void)__mac_root();           /* the Toolbox calls that find it (root.c) */
  (void)__mac_users_on();
  {
    /* whether virtual memory is on does not change until the Mac restarts */
    long vm;
    if (__mac_gestalt(gestaltVMAttr, &vm) == noErr && (vm & 1L << gestaltVMPresent))
      __mac_fm_flags |= MAC_FM_MAIN;
  }
  __mac_mp = 1;
  __mac_entropy_init_mp();
  io_init();
}

/* ---- pthreads in MP mode (thread.c calls these) ---- */

struct mpkey {
  volatile uint32_t gen;
  volatile int used;
  void (*destructor)(void *);
};
static struct mpkey keys[PTHREAD_KEYS_MAX];
static volatile long keys_lock;

static void run_destructors(struct mp_thread *t) {
  int round, again = 1;
  unsigned k;
  for (round = 0; again && round < PTHREAD_DESTRUCTOR_ITERATIONS; round++) {
    again = 0;
    for (k = 0; k < t->nvalues; k++) {
      void *v = (void *)t->values[k].value;
      void (*d)(void *) = keys[k].destructor;
      if (v && keys[k].used && t->values[k].gen == keys[k].gen && d) {
        t->values[k].value = NULL;
        d(v);
        again = 1;
      }
    }
  }
}

/* ---- workers (pthread_create's tasks) ----
   A thread of pthread_create runs on a worker: an MP task that, when its
   thread ends, parks on its semaphore and waits for the next one, keeping
   its stack. MPLibrary takes task stacks from the application heap and never
   gives them back (measured), and creating a task from a task waits until the
   main thread next waits (3 s while the main thread computed, 6 of 6
   trials), so workers are made by the main thread: at start-up only the
   number the program declared (__mac_workers_init; MEMC_THREADS_SET), and
   otherwise when the main thread creates a thread and none is idle. A thread
   gets the idle worker with the smallest stack that is at least the size it
   asked for.

   A task that creates a thread when no idle worker fits gets a record at
   once (a deferred start), and the caller does not wait for the start (the
   first such caller in a turn of the main thread wakes it, a call that
   returns when the main thread yields): the first worker
   that goes idle with a stack big enough takes the job over (make_idle), or
   the main thread makes a worker for it at its next wait (workers_service).
   With MEMC_STRICT_THREADS, or when the main thread found no room for
   another stack, the task gets EAGAIN instead.

   The record is the thread's pthread_t; the task that runs it is not tied
   to it. A worker that takes over a deferred start moves to that record
   (its stack slot and task storage name the new one) and leaves its old
   record on the free list, where the next deferred start finds it. A
   record goes back on the idle list (with its task) when its thread is
   joined or detached and has ended. Records are never freed (type-stable). */
enum { IDLE = 3 };
static struct mp_thread *idle_workers;
static struct mp_thread *pending_workers;   /* deferred starts, oldest last */
static struct mp_thread *free_records;      /* records without a task */
static volatile long workers_lock;
static volatile uint32_t workers_made, workers_busy;

/* Main thread: 1 when every task is parked, and stays so until
   __mac_mp_start_world; 0 when one is not (the world runs on). */
int __mac_mp_stop_world(void) {
  int turn;
  if (!__mac_mp)
    return 1;
  if (__mac_mp_on_task())
    return 0;
  __atomic_store_n(&world_stop, 1, __ATOMIC_SEQ_CST);
  for (turn = 0; turn < 8; turn++) {
    uint32_t tasks = 0;
    int i, running = 0;
    for (i = 0; i < NSLOTS; i++) {
      struct mp_thread *t = slots[i].rec;
      if (!t)
        continue;
      tasks++;
      /* a stack pointer elsewhere: the program runs on a stack of its own */
      if (!__atomic_load_n(&t->parked, __ATOMIC_SEQ_CST) || t->park_sp < slots[i].lo ||
          t->park_sp >= slots[i].hi)
        running = 1;
    }
    /* fewer: a task that has not entered its slot, or found none */
    if (!running && tasks >= __atomic_load_n(&workers_made, __ATOMIC_SEQ_CST))
      return 1;
    __mac_mp_nap(1);
  }
  __atomic_store_n(&world_stop, 0, __ATOMIC_SEQ_CST);
  return 0;
}

void __mac_mp_start_world(void) {
  __atomic_store_n(&world_stop, 0, __ATOMIC_SEQ_CST);
}

/* The part of the i-th stack that is in use, while the world is stopped; 0
   past the last, and lo NULL where there is none. */
int __mac_mp_stopped_stack(int i, char **lo, char **hi) {
  struct mp_thread *t;
  if (!__mac_mp || i >= NSLOTS)
    return 0;
  t = slots[i].rec;
  *lo = t ? t->park_sp : NULL;
  *hi = slots[i].hi;
  return 1;
}
/* 0 when the main thread could not make a worker (no room for its stack). */
int __mac_can_grow = 1;
static unsigned long worker_stack_default = 65536;
/* The stack of a thread whose attributes give no size: the plan's when the
   program declared one (pool.c), else DEFAULT_STACK, as before the plan:
   64 KB doubled what a thread of a C program cost and halved how many fit
   (22 at once against 46, a-heap runs S-R-1, S-B-1). */
static unsigned long pthread_default_stack = DEFAULT_STACK;
static unsigned long can_grow_retry;
extern unsigned long __mac_pool_workers(void), __mac_pool_proxies(void);
extern unsigned long __mac_pool_thread_stack(void), __mac_pool_toolbox_reserve(void);
extern unsigned long __mac_pool_flags(void);
extern void __mac_pool_note_workers(unsigned long made, unsigned long busy, int deferred);
extern void __mac_pool_threads(unsigned long running, int grow);
#define STACK_COST 4096UL

/* The idle worker with the smallest stack of size bytes or more, taken off
   the idle list, or NULL (under workers_lock). */
static struct mp_thread *take_idle_locked(unsigned long size) {
  struct mp_thread **l, **best = NULL;
  for (l = &idle_workers; *l; l = &(*l)->idle_next)
    if ((*l)->size >= size && (!best || (*l)->size < (*best)->size))
      best = l;
  if (best) {
    struct mp_thread *t = *best;
    *best = t->idle_next;
    workers_busy++;
    return t;
  }
  return NULL;
}

/* The oldest deferred start whose stack fits in size bytes, taken off the
   pending list, or NULL (under workers_lock). */
static struct mp_thread *take_pending_locked(unsigned long size) {
  struct mp_thread **l, **found = NULL;
  for (l = &pending_workers; *l; l = &(*l)->idle_next)
    if ((*l)->size <= size)
      found = l; /* the list is newest first: keep the last match */
  if (found) {
    struct mp_thread *p = *found;
    *found = p->idle_next;
    return p;
  }
  return NULL;
}

/* Tells the task that created deferred start p whether it has a worker (2)
   or none could be had (3); p may be reused once this is stored. */
static void start_verdict(struct mp_thread *p, uint32_t v) {
  if (__atomic_load_n(&p->start_wait, __ATOMIC_ACQUIRE) != 1)
    return;
  __atomic_store_n(&p->start_wait, v, __ATOMIC_RELEASE);
  futex_wake(&p->start_wait, INT_MAX);
}

/* Gives worker t the deferred start p (its task moves to p's record). */
static void hand_over(struct mp_thread *t, struct mp_thread *p) {
  t->adopt = p;
  __atomic_store_n(&t->has_job, 1, __ATOMIC_RELEASE);
  MPSignalSemaphore(t->sem);
  start_verdict(p, 2);
}

/* Worker t's thread was joined or ended detached: t takes a deferred start
   that fits its stack, or goes on the idle list (any thread). A worker
   whose stack is bigger than the default ends instead (retire): its task
   ends and MPLibrary keeps the stack for the next tasks it makes, of any
   size (measured: after a 512 KB and three 256 KB tasks had ended,
   085250f made twelve 32 KB tasks and two 512 KB ones without the heap
   losing a byte, w-heap run H-stk-base-1), whereas an idle worker keeps it
   for threads as big. Kept idle, the big stacks left no room for the
   default stacks of later threads (regressions2 capx: three 256 KB and one
   512 KB worker idle, and 8 threads at once then failed 2 of 8, w-heap run
   H2-capx-1). Default stacks stay idle, so the common case makes no
   task. */
static void make_idle(struct mp_thread *t) {
  struct mp_thread *p;
  int retire = 0;
  __atomic_store_n(&t->state, IDLE, __ATOMIC_RELEASE);
  t->idle_since = now_us();
  __mac_ll_lock(&workers_lock);
  workers_busy--; /* p was counted busy when it was queued */
  p = take_pending_locked(t->size);
  if (!p) {
    if (t->size > worker_stack_default) {
      retire = 1;
    } else {
      t->idle_next = idle_workers;
      idle_workers = t;
    }
  }
  __mac_ll_unlock(&workers_lock);
  if (p) {
    hand_over(t, p);
    return;
  }
  if (retire) {
    t->retire = 1;
    __atomic_store_n(&t->has_job, 1, __ATOMIC_RELEASE);
    MPSignalSemaphore(t->sem);
  }
  __mac_pool_threads(workers_busy, 0); /* the main thread may give back headroom */
}

/* An idle worker with a stack of size bytes at least, or NULL. */
static struct mp_thread *take_idle(unsigned long size) {
  struct mp_thread *t;
  __mac_ll_lock(&workers_lock);
  t = take_idle_locked(size);
  __mac_ll_unlock(&workers_lock);
  if (t)
    __mac_pool_note_workers(workers_made, workers_busy, 0);
  return t;
}

static OSStatus worker_entry(void *param) {
  struct mp_thread *t = param;
  char *sp = stack_pointer();
  uint32_t s;
  keep_vectors();
  MPSetTaskStorageValue(tls_index, (TaskStorageValue)t);
  t->hi = sp + 64;
  t->lo = t->size > LO_SLACK + TASK_RESERVE + 1024 ? sp - t->size + LO_SLACK : NULL;
  /* the slot's range: inside the stack block (see slots); a worker keeps it */
  enter_stack(t, sp - t->size + LO_SLACK, sp + 64);
  for (;;) {
    while (!__atomic_load_n(&t->has_job, __ATOMIC_ACQUIRE))
      park(t, t->sem, kDurationForever, NULL); /* stale signals only cause another turn */
    if (t->retire) {
      /* the task ends; its record goes on the free list, which it no
         longer touches after this */
      t->retire = 0;
      __atomic_store_n(&t->has_job, 0, __ATOMIC_RELEASE);
      leave_stack(t);
      t->lo = t->hi = NULL;
      __atomic_fetch_sub(&workers_made, 1, __ATOMIC_ACQ_REL);
      __mac_ll_lock(&workers_lock);
      t->idle_next = free_records;
      free_records = t;
      __mac_ll_unlock(&workers_lock);
      return TASK_DONE;
    }
    if (t->adopt) {
      /* a deferred start: this task runs record p from now on */
      struct mp_thread *p = t->adopt;
      t->adopt = NULL;
      __atomic_store_n(&t->has_job, 0, __ATOMIC_RELEASE);
      p->size = t->size;
      p->lo = t->lo;
      p->hi = t->hi;
      if (t->fm) {
        /* the slots stay with the task; p's own (a record from the free
           list keeps the ring of the task that ran it before: a retired
           worker's) stays with record t, for the task that next takes it */
        struct fm_ring *had = p->fm;
        p->fm = t->fm;
        t->fm = had;
      }
      MPSetTaskStorageValue(tls_index, (TaskStorageValue)p);
      retarget_stack(t, p);
      __mac_ll_lock(&workers_lock);
      t->idle_next = free_records;
      free_records = t;
      __mac_ll_unlock(&workers_lock);
      t = p;
      continue; /* p's job is set (give_job) */
    }
    if (setjmp(t->exit) == 0)
      t->result = t->start(t->arg);
    run_destructors(t);
    if (t->values)
      memset(t->values, 0, t->nvalues * sizeof *t->values); /* the table stays */
    t->err = 0;
    __mac_thread_ended(t);
    __atomic_store_n(&t->has_job, 0, __ATOMIC_RELEASE);
    s = RUNNING;
    if (__atomic_compare_exchange_n(&t->state, &s, DONE, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
      futex_wake(&t->state, INT_MAX); /* the joiner makes the worker idle */
    else
      make_idle(t); /* detached: nobody will join */
    __atomic_fetch_sub(&live, 1, __ATOMIC_ACQ_REL);
    futex_wake(&live, INT_MAX);
  }
  return TASK_DONE;
}

/* The last MPCreateTask result, for tests. */
long __mac_mp_create_status;

/* A record for a thread with a stack of size bytes (any thread): one
   without a task from the free list, or a new one. */
static struct mp_thread *new_record(unsigned long size) {
  struct mp_thread *t;
  __mac_ll_lock(&workers_lock);
  t = free_records;
  if (t)
    free_records = t->idle_next;
  __mac_ll_unlock(&workers_lock);
  if (t) {
    t->has_job = 0;
    t->retire = 0;
    t->start_wait = 0;
    t->adopt = NULL;
    t->lo = t->hi = NULL;
    t->err = 0;
  } else {
    t = calloc(1, sizeof *t);
    if (!t)
      return NULL;
    if (MPCreateSemaphore(1, 0, &t->sem) != noErr) {
      free(t);
      return NULL;
    }
  }
  t->size = size;
  t->state = IDLE;
  return t;
}

/* Puts back a record new_record gave that got no task. */
static void drop_record(struct mp_thread *t) {
  __mac_ll_lock(&workers_lock);
  t->idle_next = free_records;
  free_records = t;
  __mac_ll_unlock(&workers_lock);
}

/* The waker (see "waking the main thread"): made by the main thread with
   its first worker. */
static int waker_tried;

static OSStatus waker_entry(void *param) {
  (void)param;
  for (;;) {
    MPWaitOnSemaphore(waker_sem, kDurationForever);
    if (__atomic_exchange_n(&wake_own, 0, __ATOMIC_ACQ_REL))
      WakeUpProcess(&our_psn);
    if (__atomic_exchange_n(&wake_rest, 0, __ATOMIC_ACQ_REL))
      __mac_wake_sleepers();
  }
  return TASK_DONE;
}

static void make_waker(void) {
  MPTaskID id;
  waker_tried = 1;
  if (!can_wake || MPCreateSemaphore(1, 0, &waker_sem) != noErr) {
    waker_sem = 0;
    return;
  }
  if (MPCreateTask(waker_entry, NULL, MIN_STACK, 0, NULL, NULL, 0, &id) != noErr) {
    MPDeleteSemaphore(waker_sem);
    waker_sem = 0;
  }
}

/* Makes t's task (main thread). */
#define TASK_WEIGHT 25 /* a thread's task (MPSetTaskWeight); mp.h, MAC_THREAD_CONFIG_EQUAL_WEIGHT */
static int start_worker(struct mp_thread *t) {
  MPTaskID id;
  if ((__mac_mp_create_status = MPCreateTask(worker_entry, t, t->size, term_queue, t, 0, 0, &id)) != noErr)
    return 0;
  /* The main task keeps the default weight, 100: a thread that computes
     took two thirds of the processor from an event loop beside four file
     threads, and the loop's first turn came after 1.0 to 1.3 s; 0.67 to
     0.82 s with weight 25 (e2e_window, runs F15-e2ew-P3 and -P3W25). */
  if (!(__mac_thread_config_bits() & MAC_THREAD_CONFIG_EQUAL_WEIGHT) && PRESENT(MPSetTaskWeight))
    MPSetTaskWeight(id, TASK_WEIGHT);
  __atomic_fetch_add(&workers_made, 1, __ATOMIC_ACQ_REL);
  if (!waker_tried)
    make_waker();
  return 1;
}

/* Room in the heap for another stack of size bytes (main thread). A
   program that declared its plan keeps the Toolbox's reserve. One that
   declared nothing was not given room for threads in its SIZE, so, as
   before the pool and as thread.c's cooperative threads, its stacks may
   take the heap until MPCreateTask itself fails: with the reserve kept, a
   2048 K partition ran 20 threads of 64 KB at once against 22 on 085250f
   (the reserve's 128 KB are two stacks; w-heap runs H-spawnmany). */
static int room_for_stack(unsigned long size) {
  unsigned long mb;
  if (!(__mac_pool_flags() & MEMC_DECLARED))
    return 1;
  mb = (unsigned long)MaxBlock();
  return mb >= size + STACK_COST && mb - size - STACK_COST >= __mac_pool_toolbox_reserve();
}

static void give_job(struct mp_thread *t, void *(*start)(void *), void *arg, int detached) {
  t->start = start;
  t->arg = arg;
  t->result = NULL;
  t->err = 0;
  __atomic_store_n(&t->state, detached ? DETACHED : RUNNING, __ATOMIC_RELEASE);
  __atomic_fetch_add(&live, 1, __ATOMIC_ACQ_REL);
  __atomic_store_n(&t->has_job, 1, __ATOMIC_RELEASE);
}

/* Room kept for a task's deferred start (main thread). A program that
   declared its threads (pool.c) was promised that a task's pthread_create
   does not wait for the main thread (pool-tests pspawn: a create from a
   task while main computes returns within 100 ms, and the thread starts at
   main's next wait). Yet a create must not say yes to a thread that can
   never run (a-heap runs D-R: at full heap, parents' children never
   started and their joins hung). So while every worker is busy, the main
   thread holds a block the size of a default stack: a task's create claims
   it (start_credit) and returns 0 at once, and the main thread frees the
   block just before it makes that worker, so the stack has its room.
   Without a claimable reserve (another task took it, a bigger stack, or no
   room) the task waits for main's answer, EAGAIN at full heap. The block is
   freed once a worker is idle or no thread runs, and main's own create
   takes it when the heap has no other room, so it costs neither capacity
   nor memory at rest. */
static Ptr start_reserve;               /* main thread only */
static unsigned long start_reserve_size;
static volatile uint32_t start_credit;  /* 1: the reserve may be claimed */

/* Takes back an unclaimed reserve; 1 if this call freed it (main thread). */
static int reserve_free(void) {
  uint32_t one = 1;
  if (!start_reserve || !__atomic_compare_exchange_n(&start_credit, &one, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    return 0;
  DisposePtr(start_reserve);
  start_reserve = NULL;
  return 1;
}

/* Makes or frees the reserve as the workers stand (main thread, in the
   library: at its waits, and after its own creates). */
static int room_for_stack(unsigned long size);
static void reserve_update(void) {
  int need;
  if (!(__mac_pool_flags() & MEMC_DECLARED) || (__mac_pool_flags() & 0x0004 /* MEMC_STRICT_THREADS */))
    return;
  if (start_reserve && !__atomic_load_n(&start_credit, __ATOMIC_ACQUIRE))
    return; /* claimed: workers_service spends it */
  need = __atomic_load_n(&workers_busy, __ATOMIC_ACQUIRE) > 0 &&
         !__atomic_load_n(&idle_workers, __ATOMIC_ACQUIRE);
  if (!need) {
    reserve_free();
    return;
  }
  if (start_reserve || !room_for_stack(pthread_default_stack))
    return;
  start_reserve = NewPtr((Size)(pthread_default_stack + STACK_COST));
  if (!start_reserve)
    return;
  start_reserve_size = pthread_default_stack;
  __atomic_store_n(&start_credit, 1, __ATOMIC_RELEASE);
}

/* The main thread's part: gives the deferred starts to idle workers that
   fit, else makes their tasks while the heap has room; retries a full heap
   once a second. */
static void trim_workers(void);

static void workers_service(void) {
  struct mp_thread *t, *w;
  if (!__mac_can_grow && TickCount() - can_grow_retry >= 60) {
    can_grow_retry = TickCount();
    if (room_for_stack(worker_stack_default))
      __mac_can_grow = 1;
  }
  if (!__atomic_load_n(&pending_workers, __ATOMIC_ACQUIRE)) {
    trim_workers();
    reserve_update();
    return;
  }
  for (;;) {
    __mac_ll_lock(&workers_lock);
    t = take_pending_locked(0xFFFFFFFFUL);
    w = t ? take_idle_locked(t->size) : NULL;
    if (w)
      workers_busy--; /* t was counted busy when it was queued */
    __mac_ll_unlock(&workers_lock);
    if (!t)
      break;
    if (w) {
      if (t->start_wait == 4 && start_reserve)
        __atomic_store_n(&start_credit, 1, __ATOMIC_RELEASE); /* not spent: claimable again */
      hand_over(w, t);
      continue;
    }
    if (t->start_wait == 4) {
      /* its create returned 0 on the reserve: free it, then make the task */
      if (start_reserve) {
        DisposePtr(start_reserve);
        start_reserve = NULL;
      }
      if (start_worker(t)) {
        __mac_pool_note_workers(workers_made, workers_busy, 0);
        continue;
      }
      /* not expected (the stack had its room): it waits for an idle
         worker, as every deferred start did before the reserve */
      __mac_ll_lock(&workers_lock);
      t->idle_next = pending_workers;
      pending_workers = t;
      __mac_ll_unlock(&workers_lock);
      break;
    }
    if (!room_for_stack(t->size) || !start_worker(t)) {
      /* no room: the creating task gets EAGAIN (it waits for this answer:
         a start that waited here for a worker to go idle never ran when
         every worker's thread waited for its own child, a-heap runs D-R) */
      __mac_ll_lock(&workers_lock);
      workers_busy--;
      __mac_ll_unlock(&workers_lock);
      __mac_can_grow = 0;
      can_grow_retry = TickCount();
      start_verdict(t, 3);
      continue;
    }
    start_verdict(t, 2);
  }
  reserve_update();
}

/* Ends one worker that has been idle for IDLE_KEEP_US, beyond the ones the
   program declared (main thread, at its waits), so that a burst of threads
   does not keep its stacks for good (a-heap runs T3-Rc: 1000 spawns kept
   about 71 KB a thread they had run at once). */
#define IDLE_KEEP_US 2000000ULL
static void trim_workers(void) {
  struct mp_thread **l, **old = NULL, *t;
  unsigned long idle = 0;
  unsigned long long now = now_us();
  if (!__atomic_load_n(&idle_workers, __ATOMIC_ACQUIRE))
    return;
  __mac_ll_lock(&workers_lock);
  for (l = &idle_workers; *l; l = &(*l)->idle_next) {
    idle++;
    if (now - (*l)->idle_since >= IDLE_KEEP_US && (!old || (*l)->idle_since < (*old)->idle_since))
      old = l;
  }
  t = NULL;
  if (old && idle > __mac_pool_workers()) {
    t = *old;
    *old = t->idle_next;
  }
  __mac_ll_unlock(&workers_lock);
  if (t) {
    t->retire = 1;
    __atomic_store_n(&t->has_job, 1, __ATOMIC_RELEASE);
    MPSignalSemaphore(t->sem);
  }
}

/* The workers and proxies of the plan, made at start-up (exit.c). */
void __mac_workers_init_mp(void) {
  unsigned long n = __mac_pool_workers(), k, size = __mac_pool_thread_stack(), px;
  if (size < MIN_STACK)
    size = MIN_STACK;
  worker_stack_default = size;
  if (__mac_pool_flags() & MEMC_DECLARED)
    pthread_default_stack = size;
  for (k = 0; k < n; k++) {
    struct mp_thread *t = new_record(size);
    if (!t || !start_worker(t)) {
      if (t) {
        MPDeleteSemaphore(t->sem);
        free(t);
      }
      break;
    }
    __mac_ll_lock(&workers_lock);
    t->idle_next = idle_workers;
    idle_workers = t;
    __mac_ll_unlock(&workers_lock);
  }
  for (px = __mac_pool_proxies(); px > 0; px--)
    if (!make_proxy())
      break;
  __mac_pool_note_workers(workers_made, 0, 0);
  install_event_hooks();
}

int __mac_mp_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                            void *(*start)(void *), void *arg) {
  struct mp_thread *t, *w;
  /* no size given: the plan's (pool.c), which the workers made at start-up have */
  unsigned long size = attr && attr->__stacksize ? attr->__stacksize : pthread_default_stack;
  int detached = attr && attr->__detach == PTHREAD_CREATE_DETACHED;
  if (size < MIN_STACK)
    size = MIN_STACK;
  size = (size + 15) & ~15UL;   /* the stack starts at its end, and the compiler
                                   counts on an address that 16 divides */
  /* pool.c keeps free memory for each running thread: on the main thread
     it is added now, before the thread starts allocating */
  __mac_pool_threads(workers_busy + 1, !task_self());
  /* the idle worker with the smallest stack that is big enough */
  t = take_idle(size);
  if (t) {
    give_job(t, start, arg, detached);
    *thread = (pthread_t)t;
    MPSignalSemaphore(t->sem);
    if (on_main_stack(stack_pointer()))
      reserve_update();
    return 0;
  }
  if (!task_self()) {
    /* the main thread (or a proxy) makes a new worker itself, with the
       reserve's room when the heap has no other */
    if (!room_for_stack(size) && !(on_main_stack(stack_pointer()) && size <= start_reserve_size && reserve_free()))
      return EAGAIN;
    if (!(t = new_record(size)))
      return EAGAIN;
    give_job(t, start, arg, detached);
    if (!start_worker(t)) {
      __atomic_fetch_sub(&live, 1, __ATOMIC_ACQ_REL);
      __atomic_store_n(&t->has_job, 0, __ATOMIC_RELEASE);
      drop_record(t);
      return EAGAIN;
    }
    __mac_ll_lock(&workers_lock);
    workers_busy++;
    __mac_ll_unlock(&workers_lock);
    __mac_pool_note_workers(workers_made, workers_busy, 0);
    *thread = (pthread_t)t;
    if (on_main_stack(stack_pointer()))
      reserve_update();
    return 0;
  }
  /* a task: a deferred start, unless the program asked for none or the heap
     has no room for another stack */
  if ((__mac_pool_flags() & 0x0004 /* MEMC_STRICT_THREADS */) || !__mac_can_grow)
    return EAGAIN;
  if (!(t = new_record(size)))
    return EAGAIN;
  give_job(t, start, arg, detached);
  __mac_ll_lock(&workers_lock);
  /* a worker may have gone idle since take_idle */
  w = take_idle_locked(size);
  if (!w) {
    uint32_t one = 1;
    /* the reserve (above): no wait for the main thread */
    t->start_wait = __atomic_load_n(&start_credit, __ATOMIC_ACQUIRE) && size <= start_reserve_size &&
                            __atomic_compare_exchange_n(&start_credit, &one, 0, 0, __ATOMIC_ACQ_REL,
                                                        __ATOMIC_ACQUIRE)
                        ? 4
                        : 1;
    t->idle_next = pending_workers;
    pending_workers = t;
    workers_busy++;
  }
  __mac_ll_unlock(&workers_lock);
  if (w) {
    hand_over(w, t);
    *thread = (pthread_t)t;
    __mac_pool_note_workers(workers_made, workers_busy, 0);
    return 0;
  }
  __mac_pool_note_workers(workers_made, workers_busy, 1);
  if (t->start_wait == 4) {
    __mac_mp_wake_main();
    *thread = (pthread_t)t;
    return 0;
  }
  /* Workers are made when first needed (pool.c), so a task's spawn may
     find none: the main thread makes its task at its next wait (a main
     thread asleep in WaitNextEvent is woken for it), or a worker that goes
     idle takes it. The task waits for that answer, so that it gets EAGAIN
     when the heap has no room for another stack, as a create on the main
     thread does, rather than a thread that never runs. */
  __mac_mp_wake_main();
  {
    uint32_t v;
    while ((v = __atomic_load_n(&t->start_wait, __ATOMIC_ACQUIRE)) == 1)
      futex_wait(&t->start_wait, 1, 0);
    if (v == 3) {
      __atomic_store_n(&t->has_job, 0, __ATOMIC_RELEASE);
      __atomic_store_n(&t->state, IDLE, __ATOMIC_RELEASE);
      __atomic_fetch_sub(&live, 1, __ATOMIC_ACQ_REL);
      futex_wake(&live, INT_MAX);
      drop_record(t);
      return EAGAIN;
    }
  }
  *thread = (pthread_t)t;
  return 0;
}

int __mac_mp_pthread_join(pthread_t thread, void **result) {
  struct mp_thread *t = (struct mp_thread *)thread;
  uint32_t s;
  if (t == self())
    return EDEADLK;
  if (t == &main_rec)
    return EINVAL;
  for (;;) {
    s = __atomic_load_n(&t->state, __ATOMIC_ACQUIRE);
    if (s == DETACHED || s == IDLE)
      return EINVAL;
    if (s == DONE)
      break;
    futex_wait(&t->state, RUNNING, 0);
  }
  if (result)
    *result = t->result;
  make_idle(t);
  return 0;
}

int __mac_mp_pthread_detach(pthread_t thread) {
  struct mp_thread *t = (struct mp_thread *)thread;
  uint32_t s = RUNNING;
  if (t == &main_rec)
    return EINVAL;
  if (__atomic_compare_exchange_n(&t->state, &s, DETACHED, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    return 0;
  if (s == DONE) {
    make_idle(t);
    return 0;
  }
  return EINVAL;
}

void __mac_mp_pthread_exit(void *result) {
  struct mp_thread *t = task_self();
  uint32_t n;
  if (!t) {
    run_destructors(&main_rec);
    while ((n = __atomic_load_n(&live, __ATOMIC_ACQUIRE)) != 0)
      futex_wait(&live, n, 0);
    exit(0);
  }
  t->result = result;
  longjmp(t->exit, 1);
}

int __mac_mp_threads_running(void) {
  return (int)__atomic_load_n(&live, __ATOMIC_ACQUIRE);
}

pthread_t __mac_mp_pthread_self(void) {
  return (pthread_t)self();
}

/* Mutex: __count is the futex word (0 free, 1 locked, 2 locked and maybe
   waited for), __owner the owner, __type the type in its low 8 bits and
   the recursion count above. */
#define MTYPE(m) ((m)->__type & 0xFF)
#define MDEPTH(m) ((unsigned)(m)->__type >> 8)

static int deadline_of(const struct timespec *abstime, unsigned long long *deadline) {
  struct timespec now;
  long long d;
  *deadline = 0;
  if (!abstime)
    return 0;
  clock_gettime(CLOCK_REALTIME, &now);
  d = ((long long)abstime->tv_sec - now.tv_sec) * 1000000LL +
      (abstime->tv_nsec - now.tv_nsec) / 1000;
  if (d <= 0)
    return ETIMEDOUT;
  *deadline = now_us() + (unsigned long long)d;
  return 0;
}

/* The main thread's turn at a mutex. A task that unlocks a mutex takes
   it again at once if it wants it (the lock is not fair), while the main
   thread, which polls and serves the tasks rather than sleeping on a
   semaphore, notices a free mutex only at its next turn: it waited 0.2 to
   15 s for a mutex that tasks took again and again, and exit's flush of
   the stdio FILEs (picolibc's stdio-exit-flush, a FILE lock each) never
   finished while a task kept writing to a FILE (a-exit runs R7-xqH-rt). So
   when the main thread waits for a mutex, the next unlock hands the mutex
   to it, still locked: main_wait names the mutex, and main_wait_state is
   1 while the main thread waits, 2 once the mutex is its own. Only the main
   thread on its own stack does this (not a proxy, which is a thread of the
   main task too). */
static pthread_mutex_t *volatile main_wait;
static volatile uint32_t main_wait_state;

static int main_mlock(pthread_mutex_t *m, unsigned long long deadline) {
  volatile uint32_t *state = (volatile uint32_t *)&m->__count;
  uint32_t one = 1;
  main_wait = m;
  __atomic_store_n(&main_wait_state, 1, __ATOMIC_SEQ_CST);
  for (;;) {
    if (__atomic_exchange_n(state, 2, __ATOMIC_ACQ_REL) == 0 ||
        __atomic_load_n(&main_wait_state, __ATOMIC_ACQUIRE) == 2)
      break;
    if (deadline && now_us() >= deadline) {
      if (__atomic_compare_exchange_n(&main_wait_state, &one, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        main_wait = NULL;
        return ETIMEDOUT;
      }
      break; /* handed over meanwhile */
    }
    __mac_mp_blue_poll();
    /* a handover leaves the word at 2: the exchange above sees it locked */
    if (__atomic_load_n(&main_wait_state, __ATOMIC_ACQUIRE) == 2)
      break;
  }
  __atomic_store_n(&main_wait_state, 0, __ATOMIC_RELEASE);
  main_wait = NULL;
  return 0;
}

static int mlock(pthread_mutex_t *m, const struct timespec *abstime, int try) {
  pthread_t me = (pthread_t)self();
  volatile uint32_t *state = (volatile uint32_t *)&m->__count;
  uint32_t c = 0;
  unsigned long long deadline;
  if (m->__owner == me) {
    if (MTYPE(m) == PTHREAD_MUTEX_RECURSIVE) {
      m->__type += 0x100;
      return 0;
    }
    return try ? EBUSY : EDEADLK;
  }
  if (!__atomic_compare_exchange_n(state, &c, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
    if (try)
      return EBUSY;
    if (deadline_of(abstime, &deadline))
      return ETIMEDOUT;
    if (me == (pthread_t)&main_rec && on_main_stack(stack_pointer())) {
      int err = main_mlock(m, deadline);
      if (err)
        return err;
    } else {
      if (c != 2)
        c = __atomic_exchange_n(state, 2, __ATOMIC_ACQUIRE);
      while (c != 0) {
        if (futex_wait(state, 2, deadline) == ETIMEDOUT &&
            __atomic_load_n(state, __ATOMIC_RELAXED) != 0)
          return ETIMEDOUT;
        c = __atomic_exchange_n(state, 2, __ATOMIC_ACQUIRE);
      }
    }
  }
  m->__owner = me;
  return 0;
}

int __mac_mp_mutex_lock(pthread_mutex_t *m, const struct timespec *abstime, int try) {
  return mlock(m, abstime, try);
}

int __mac_mp_mutex_unlock(pthread_mutex_t *m) {
  volatile uint32_t *state = (volatile uint32_t *)&m->__count;
  if (m->__owner != (pthread_t)self())
    return EPERM;
  if (MDEPTH(m)) {
    m->__type -= 0x100;
    return 0;
  }
  m->__owner = NULL;
  if (__atomic_fetch_sub(state, 1, __ATOMIC_RELEASE) != 1) {
    uint32_t one = 1;
    /* waited for: the main thread first, still locked (mlock) */
    if (main_wait == m && (pthread_t)self() != (pthread_t)&main_rec &&
        __atomic_compare_exchange_n(&main_wait_state, &one, 2, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      m->__owner = (pthread_t)&main_rec;
      __atomic_store_n(state, 2, __ATOMIC_RELEASE);
      return 0;
    }
    __atomic_store_n(state, 0, __ATOMIC_RELEASE);
    futex_wake(state, 1);
  }
  return 0;
}

int __mac_mp_cond_wait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *abstime) {
  volatile uint32_t *seq = (volatile uint32_t *)&c->__seq;
  uint32_t s;
  unsigned depth;
  unsigned long long deadline;
  int err = 0, timed;
  if (m->__owner != (pthread_t)self())
    return EPERM;
  timed = deadline_of(abstime, &deadline);
  s = __atomic_load_n(seq, __ATOMIC_ACQUIRE);
  depth = MDEPTH(m);
  m->__type &= 0xFF;
  __mac_mp_mutex_unlock(m);
  if (timed)
    err = ETIMEDOUT;
  else if (futex_wait(seq, s, deadline) == ETIMEDOUT)
    err = ETIMEDOUT;
  mlock(m, NULL, 0);
  m->__type |= depth << 8;
  return err;
}

int __mac_mp_cond_wake(pthread_cond_t *c, int all) {
  volatile uint32_t *seq = (volatile uint32_t *)&c->__seq;
  __atomic_fetch_add(seq, 1, __ATOMIC_RELEASE);
  futex_wake(seq, all ? INT_MAX : 1);
  return 0;
}

int __mac_mp_once(pthread_once_t *once, void (*init)(void)) {
  volatile uint32_t *done = (volatile uint32_t *)&once->__done;
  uint32_t s;
  for (;;) {
    s = __atomic_load_n(done, __ATOMIC_ACQUIRE);
    if (s == 2)
      return 0;
    if (s == 0) {
      if (__atomic_compare_exchange_n(done, &s, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        init();
        __atomic_store_n(done, 2, __ATOMIC_RELEASE);
        futex_wake(done, INT_MAX);
        return 0;
      }
      continue;
    }
    futex_wait(done, 1, 0);
  }
}

int __mac_mp_key_create(pthread_key_t *key, void (*destructor)(void *)) {
  unsigned k;
  __mac_ll_lock(&keys_lock);
  for (k = 0; k < PTHREAD_KEYS_MAX && keys[k].used; k++)
    ;
  if (k == PTHREAD_KEYS_MAX) {
    __mac_ll_unlock(&keys_lock);
    return EAGAIN;
  }
  keys[k].gen++;
  keys[k].destructor = destructor;
  keys[k].used = 1;
  __mac_ll_unlock(&keys_lock);
  *key = k;
  return 0;
}

int __mac_mp_key_delete(pthread_key_t key) {
  if (key >= PTHREAD_KEYS_MAX)
    return EINVAL;
  __mac_ll_lock(&keys_lock);
  if (!keys[key].used) {
    __mac_ll_unlock(&keys_lock);
    return EINVAL;
  }
  keys[key].used = 0;
  keys[key].gen++;
  __mac_ll_unlock(&keys_lock);
  return 0;
}

void *__mac_mp_getspecific(pthread_key_t key) {
  struct mp_thread *t = self();
  if (key >= t->nvalues || t->values[key].gen != keys[key].gen)
    return NULL;
  return (void *)t->values[key].value;
}

int __mac_mp_setspecific(pthread_key_t key, const void *value) {
  struct mp_thread *t = self();
  if (key >= PTHREAD_KEYS_MAX || !keys[key].used)
    return EINVAL;
  if (key >= t->nvalues) {
    unsigned n = (key + 16) & ~15u;
    struct kv *grown;
    if (!value)
      return 0;
    if (n > PTHREAD_KEYS_MAX)
      n = PTHREAD_KEYS_MAX;
    grown = realloc(t->values, n * sizeof *grown);
    if (!grown)
      return ENOMEM;
    memset(grown + t->nvalues, 0, (n - t->nvalues) * sizeof *grown);
    t->values = grown;
    t->nvalues = n;
  }
  t->values[key].value = value;
  t->values[key].gen = keys[key].gen;
  return 0;
}

long __mac_mp_processors(void) {
  return (long)MPProcessorsScheduled();
}
#endif
