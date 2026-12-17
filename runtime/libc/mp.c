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
 *    goes through a volatile, because the headers do not declare the
 *    functions weak and clang would fold it to true.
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
#include <limits.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <Events.h>
#include <Files.h>
#include <Multiprocessing.h>
#include <DriverServices.h>
#include <Threads.h>
#include <Processes.h>
#include <macstack.h>
#include "macos.h"
#include "mp.h"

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
      MPWaitOnSemaphore(t->sem, d); /* stale signals only cause another turn */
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

/* ---- the File Manager gate (mp.h) ----
   A futex mutex (0 free, 1 held, 2 held with waiters), taken by tasks only:
   the main thread's calls go through the trap dispatcher as they always
   did. A task holds it across one File Manager call and the barrier call
   that follows it.

   The barrier. A task's synchronous call returns to the task when the File
   Manager has set ioResult, but the main (blue) task, which runs the call,
   may not be done with the parameter block then: a patch that runs after the
   call reads it again. Measured on Mac OS 9.2.1 with a program that has no
   C library: when the task set ioNamePtr to a bad address right after
   PBGetCatInfoSync or PBHGetFInfoSync had returned, the program ended with
   an error of type 1 in 19 of 19 runs (not after every such call: 0 of 3
   after the call for a folder's first item), and never when the task first
   made one more call (4 of 4) or left the block alone (5 of 5). The create,
   delete and volume calls tried, and open, rename and PBSetCatInfoSync
   calls that failed, were not read again (3 or 4 runs each). The
   library's blocks and names are on the task's stack or in a block that is
   freed after the call, so the next lines of the task overwrote them:
   readdir freed its block, the next malloc gave it to a string, and the
   program died. So before the gate is released the task makes one more
   call, PBHGetVolSync with a block of its own that is never changed and has
   no name: the main task runs a task's calls one after the other, so when
   the barrier returns it is done with the call before it. */
static volatile uint32_t fm_gate;
static WDPBRec fm_barrier;

void __mac_fm_enter(void) {
  uint32_t c = 0;
  if (!__mac_mp || !task_self())
    return;
  if (__atomic_compare_exchange_n(&fm_gate, &c, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
    return;
  if (c != 2)
    c = __atomic_exchange_n(&fm_gate, 2, __ATOMIC_ACQUIRE);
  while (c != 0) {
    futex_wait(&fm_gate, 2, 0);
    c = __atomic_exchange_n(&fm_gate, 2, __ATOMIC_ACQUIRE);
  }
}

short __mac_fm_leave(short err) {
  if (__mac_mp && task_self()) {
    PBHGetVolSync(&fm_barrier);
    if (__atomic_exchange_n(&fm_gate, 0, __ATOMIC_RELEASE) == 2)
      futex_wake(&fm_gate, 1);
  }
  return err;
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
  MPWaitOnSemaphore(t->sem, d);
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
  __mac_ll_lock(&req_lock);
  *req_tail = &r;
  req_tail = &r.next;
  __mac_ll_unlock(&req_lock);
  /* A program that sleeps in WaitNextEvent (a GUI's event loop) runs the
     request at once rather than when its sleep ends. */
  if (can_wake)
    WakeUpProcess(&our_psn);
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

/* The number of proxies made, for tests. */
int __mac_mp_proxies(void) {
  return proxies_made;
}

/* Runs the queued requests (main thread only; not nested), or hands them to
   proxies. */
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
    if (r->wait && to_proxy(r))
      continue;
    run_request(r);
  }
  servicing = 0;
}

/* Called by a request that does not come back (exit, _exit): the main
   thread's waits in what it runs then service the other requests again. */
void __mac_mp_leave_service(void) {
  servicing = 0;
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

/* socket.c: makes spare TCP streams for the tasks when they are short
   (set when the .IPP driver is opened in MP mode). */
void (*__mac_sock_idle)(void);

void __mac_mp_blue_poll(void) {
  static unsigned long last;
  unsigned long now;
  /* Only the main thread runs the requests and handles dead tasks: an exit
     request then runs on the main thread's stack, not a proxy's. */
  if (on_main_stack(stack_pointer())) {
    service();
    poll_terminations();
    if (__mac_sock_idle)
      __mac_sock_idle();
  }
  now = TickCount();
  if (now != last) {
    long *a5 = *(long **)0x904;
    last = now;
    if (a5 && *a5) {
      EventRecord ev;
      int saved = errno;
      EventAvail(0, &ev);
      errno = saved;
    }
  }
  __mac_blue_yield(); /* the proxies, and the main thread from a proxy */
  MPYield();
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

int __mac_mp_nanosleep(const struct timespec *req) {
  unsigned long long us = (unsigned long long)req->tv_sec * 1000000 +
                          (unsigned long)((req->tv_nsec + 999) / 1000);
  unsigned long long end = now_us() + us;
  if (task_self()) {
    __mac_mp_task_check();
    while (now_us() < end) {
      unsigned long long left = end - now_us();
      AbsoluteTime when = AddDurationToAbsolute(duration_of(left), UpTime());
      MPDelayUntil(&when);
    }
    return 0;
  }
  __mac_mp_blue_poll();
  while (now_us() < end)
    __mac_mp_blue_poll();
  return 0;
}

/* ---- stacks ---- */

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
  /* Direct file calls only when the program asks (mp.h: they are not
     reliable yet). */
  __mac_mp_fm = fm && (bits & MAC_THREAD_CONFIG_DIRECT_FILES) && !(bits & MAC_THREAD_CONFIG_ROUTED_FILES);
  __mac_mp_net = dm && dt && !(bits & MAC_THREAD_CONFIG_ROUTED_NET);
  if (fm && GetCurrentProcess(&our_psn) == noErr)
    can_wake = 1;
  /* The current folder, for the tasks' path calls (path.c). */
  memset(&pb, 0, sizeof pb);
  if (PBHGetVolSync(&pb) == noErr)
    __mac_cwd_set(pb.ioWDVRefNum, pb.ioWDDirID);
}

/* The flags, for tests: bit 0 files, bit 1 sockets, bit 2 WakeUpProcess. */
int __mac_mp_io_flags(void) {
  return __mac_mp_fm | __mac_mp_net << 1 | can_wake << 2;
}

void __mac_mp_init(void) {
  extern const struct __mac_stack *__mac_main_stack(void);
  extern int __mac_mpheap_init(void);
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
  if (!__mac_mpheap_init())
    return;
  main_rec.state = RUNNING;
  __mac_time_init_mp();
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

static void release(struct mp_thread *t) {
  if (t->sem)
    MPDeleteSemaphore(t->sem);
  free(t->values);
  free(t);
}

static OSStatus task_entry(void *param) {
  struct mp_thread *t = param;
  char *sp = stack_pointer();
  uint32_t s;
  MPSetTaskStorageValue(tls_index, (TaskStorageValue)t);
  t->hi = sp + 64;
  t->lo = t->size > LO_SLACK + TASK_RESERVE + 1024 ? sp - t->size + LO_SLACK : NULL;
  /* the slot's range: inside the stack block (see slots) */
  enter_stack(t, sp - t->size + LO_SLACK, sp + 64);
  if (setjmp(t->exit) == 0)
    t->result = t->start(t->arg);
  run_destructors(t);
  free(t->values);
  t->values = NULL;
  t->nvalues = 0;
  /* From here the task is told by MPLibrary: once the state says DONE the
     joiner may free t, and another task may get the same address. */
  leave_stack(t);
  s = RUNNING;
  if (__atomic_compare_exchange_n(&t->state, &s, DONE, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    futex_wake(&t->state, INT_MAX); /* the joiner frees t */
  } else {
    /* detached: nobody will join */
    MPSetTaskStorageValue(tls_index, 0);
    release(t);
  }
  __atomic_fetch_sub(&live, 1, __ATOMIC_ACQ_REL);
  futex_wake(&live, INT_MAX);
  return TASK_DONE;
}

/* The last MPCreateTask result, for tests. */
long __mac_mp_create_status;

int __mac_mp_pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                            void *(*start)(void *), void *arg) {
  struct mp_thread *t;
  MPTaskID id;
  unsigned long size = attr && attr->__stacksize ? attr->__stacksize : DEFAULT_STACK;
  if (size < MIN_STACK)
    size = MIN_STACK;
  t = calloc(1, sizeof *t);
  if (!t)
    return EAGAIN;
  if (MPCreateSemaphore(1, 0, &t->sem) != noErr) {
    free(t);
    return EAGAIN;
  }
  t->start = start;
  t->arg = arg;
  t->size = size;
  t->state = attr && attr->__detach == PTHREAD_CREATE_DETACHED ? DETACHED : RUNNING;
  *thread = (pthread_t)t;
  __atomic_fetch_add(&live, 1, __ATOMIC_ACQ_REL);
  if ((__mac_mp_create_status = MPCreateTask(task_entry, t, size, term_queue, t, 0, 0, &id)) != noErr) {
    __atomic_fetch_sub(&live, 1, __ATOMIC_ACQ_REL);
    MPDeleteSemaphore(t->sem);
    free(t);
    return EAGAIN;
  }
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
    if (s == DETACHED)
      return EINVAL;
    if (s == DONE)
      break;
    futex_wait(&t->state, RUNNING, 0);
  }
  if (result)
    *result = t->result;
  release(t);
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
    release(t);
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
    if (c != 2)
      c = __atomic_exchange_n(state, 2, __ATOMIC_ACQUIRE);
    while (c != 0) {
      if (futex_wait(state, 2, deadline) == ETIMEDOUT &&
          __atomic_load_n(state, __ATOMIC_RELAXED) != 0)
        return ETIMEDOUT;
      c = __atomic_exchange_n(state, 2, __ATOMIC_ACQUIRE);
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
