/* POSIX threads (pthread.h) over the Thread Manager, and the functions
 * that wait: sched_yield, nanosleep and usleep.
 *
 * The threads are cooperative. A function that waits gives the processor
 * to the next ready thread with YieldToAnyThread, until the condition it
 * waits for is true. A thread that does not wait keeps the processor.
 * errno is one variable for all threads, so the functions that wait keep
 * its value across the switch.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <Gestalt.h>
#include <Threads.h>
#include <Events.h>
#include <MacMemory.h>
#include <macstack.h>
#include "macos.h"
#include <macmem.h>
#include "mp.h"
#include "proc.h"

#if defined(__powerpc__)
/* The MP versions (mp.c), used in MP mode. */
int __mac_mp_pthread_create(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
int __mac_mp_pthread_join(pthread_t, void **);
int __mac_mp_pthread_detach(pthread_t);
void __mac_mp_pthread_exit(void *) __attribute__((__noreturn__));
pthread_t __mac_mp_pthread_self(void);
int __mac_mp_mutex_lock(pthread_mutex_t *, const struct timespec *, int);
int __mac_mp_mutex_unlock(pthread_mutex_t *);
int __mac_mp_cond_wait(pthread_cond_t *, pthread_mutex_t *, const struct timespec *);
int __mac_mp_cond_wake(pthread_cond_t *, int);
int __mac_mp_once(pthread_once_t *, void (*)(void));
int __mac_mp_key_create(pthread_key_t *, void (*)(void *));
int __mac_mp_key_delete(pthread_key_t);
void *__mac_mp_getspecific(pthread_key_t);
int __mac_mp_setspecific(pthread_key_t, const void *);
#define MP(call) do { if (__mac_mp) return call; } while (0)
#define MPV(call) do { if (__mac_mp) { call; return; } } while (0)
#else
#define MP(call) do { } while (0)
#define MPV(call) do { } while (0)
#endif

/* The Thread Manager calls are newer than the oldest Systems; this file
   checks with Gestalt before it uses them. */
#pragma clang diagnostic ignored "-Wuser-defined-warnings"

/* The stack of a new thread when the attributes give no size. The Thread
   Manager's default is too small for printf. */
#define DEFAULT_STACK (32 * 1024L)

/* One thread. The main thread has a static record; each other thread has
   a record from malloc, in the list "threads". */
struct __mac_thread {
  struct __mac_thread *next;
  ThreadID id;
  void *(*start)(void *);
  void *arg;
  void *result;
  int done;
  int detached;
  jmp_buf exit;
  const void **values;                 /* from malloc, nvalues long; NULL at first */
  unsigned nvalues;
  struct __mac_stack stack;            /* its stack, for the overflow checks (stack.c) */
  int stack_known;                     /* stack was set at the worker's start */
  int has_job;                         /* start and arg are set */
  int idle;                            /* on the idle list, no thread */
  unsigned long stack_size;            /* the worker's stack */
  struct __mac_thread *idle_next;
#if defined(__m68k__)
  const char *fp;                      /* the frame it waits in, for the segment loader; NULL: it has not begun or is idle */
  const char *top;                     /* the end of the stack that its functions use */
#endif
};

static struct __mac_thread main_thread;
static struct __mac_thread *threads;

/* 1 while there is a cooperative thread besides the main one, also an idle
   worker (segment.c). */
int __mac_threads_exist(void) {
  return threads != NULL;
}

#if defined(__m68k__)
/* For the segment loader (segment68.c): calls walk with the frame that each
   waiting thread is in and the end of its stack. Gives the end of the running
   thread's stack; NULL when that is the main thread. A thread waits in yield
   only: one that calls YieldToAnyThread itself is not seen, so a program with
   segments calls sched_yield. */
extern const struct __mac_stack *__mac_main_stack(void);
const char *__mac_thread_stacks(void (*walk)(const char *fp, const char *top)) {
  const struct __mac_thread *self = pthread_self(), *t;
  const struct __mac_stack *stack = __mac_main_stack();
  if (self != &main_thread && main_thread.fp)
    walk(main_thread.fp, stack->hi);
  for (t = threads; t; t = t->next)
    if (t != self && t->fp && !t->done)
      walk(t->fp, t->top);
  return self == &main_thread ? NULL : self->top;
}
#endif

static int manager;                    /* 0: not known, 1: present, -1: absent */
/* The keys, from malloc, nkeys long. Both tables grow when they are used, so
   a program pays only for the keys it makes, up to PTHREAD_KEYS_MAX. */
struct key {
  unsigned char used;
  void (*destructor)(void *);
};
static struct key *keys;
static unsigned nkeys;

/* The Gestalt bit that says the Thread Manager can be used: on PowerPC,
   ThreadsLib, which the application imports weakly. */
#if TARGET_CPU_PPC
#define MANAGER_BIT gestaltThreadsLibraryPresent
#else
#define MANAGER_BIT gestaltThreadMgrPresent
#endif

/* Tells if the Thread Manager is present. */
static int have_manager(void) {
  long attr;
  if (manager == 0 && __mac_thread_config_mode() == MAC_THREAD_CONFIG_NONE)
    manager = -1;
  if (manager == 0)
    manager = __mac_gestalt(gestaltThreadMgrAttr, &attr) == noErr && (attr & (1L << MANAGER_BIT))
                  ? 1
                  : -1;
  return manager > 0;
}

/* exit on a thread (exit.c): 1 once a thread other than the main one has
   called exit, with its status; 2 once the main thread has begun the exit. */
static volatile int exit_asked;
static int exit_asked_status;
static int idle_excess; /* a detached thread's worker went idle (trimmed at the next wait) */
static void trim_idle(void);

/* Gives the processor to the next ready thread, and keeps errno. Checks
   the current stack first (stack.c), and makes it current again when this
   thread runs again. On the main thread, a thread's exit that is pending
   runs here (exit.c). */
static void yield(void) {
  int saved = errno;
  struct __mac_stack *mine = __mac_stack_current;
  __mac_stack_check();
#if defined(__m68k__)
  if (threads)
    ((struct __mac_thread *)pthread_self())->fp = __builtin_frame_address(0);
#endif
  /* overflow memory that is free again goes back (pool.c); in MP mode the
     main thread's wait does it */
  if (!__mac_mp) {
    __mac_pool_service();
    if (idle_excess)
      trim_idle();
  }
  if (have_manager())
    YieldToAnyThread();
  __mac_stack_current = mine;
  errno = saved;
  if (exit_asked == 1 && pthread_self() == &main_thread)
    exit(exit_asked_status);
}

/* exit.c's __mac_exit_thread: exit on a thread that pthread_create made
   marks the exit pending (the first status wins) and stops the thread for
   good, naming the main thread to run next; the main thread runs the exit
   when its yield comes back. On the main thread: gives the status to exit
   with. */
static int exit_thread(int status) {
  if (pthread_self() != &main_thread) {
    if (!exit_asked) {
      exit_asked_status = status;
      exit_asked = 1;
    }
    for (;;)
      SetThreadState(kCurrentThreadID, kStoppedThreadState, kApplicationThreadID);
  }
  if (exit_asked == 1)
    status = exit_asked_status;
  exit_asked = 2;
  return status;
}

/* Tells if the time abstime (CLOCK_REALTIME) has passed. */
static int passed(const struct timespec *abstime) {
  struct timespec now;
  clock_gettime(CLOCK_REALTIME, &now);
  return now.tv_sec > abstime->tv_sec ||
         (now.tv_sec == abstime->tv_sec && now.tv_nsec >= abstime->tv_nsec);
}

/* Calls the key destructors for the values of thread t. */
static void run_destructors(struct __mac_thread *t) {
  int round, k, again = 1;
  for (round = 0; again && round < PTHREAD_DESTRUCTOR_ITERATIONS; round++) {
    again = 0;
    for (k = 0; k < (int)t->nvalues && k < (int)nkeys; k++) {
      void *v = (void *)t->values[k];
      if (keys[k].used && keys[k].destructor && v) {
        t->values[k] = NULL;
        keys[k].destructor(v);
        again = 1;
      }
    }
  }
}

/* Workers. A thread of pthread_create runs on a worker, a Thread Manager
   thread that, when its thread ends, stops itself and waits for the next one,
   keeping its stack (and record and key table). A thread that ends no longer
   gives its stack back to the heap, where it left a hole below any
   nonrelocatable block allocated after it (64 KB on a Quadra 800, up to 312
   KB under Mac OS 9, measured). The number the program declared
   (MEMC_THREADS_SET, pool.c) is made at start-up (__mac_workers_init), the
   first blocks after the pool; the others are made when none is idle. A thread gets the idle worker with the smallest stack that
   is at least the size it asked for. When none fits and the heap has no
   room for a new stack, idle workers are disposed of (the Thread Manager
   gives their stacks back) until it has. Records stay in the list "threads"
   for good; a disposed worker's record is used again for the next one. */
static struct __mac_thread *idle_workers;
static unsigned long worker_stack;
static unsigned long workers_made, workers_busy;
extern unsigned long __mac_pool_workers(void), __mac_pool_thread_stack(void);
extern unsigned long __mac_pool_toolbox_reserve(void);
extern unsigned long __mac_pool_flags(void);
extern void __mac_pool_note_workers(unsigned long made, unsigned long busy, int deferred);

/* Puts worker t (its thread joined, or ended detached) on the idle list. */
static void make_idle(struct __mac_thread *t) {
  t->idle = 1;
  t->idle_next = idle_workers;
  idle_workers = t;
  if (workers_busy)
    workers_busy--;
}

/* The stack of a thread whose attributes give no size. */
static unsigned long default_stack(void) {
  if ((__mac_pool_flags() & MEMC_DECLARED) && worker_stack)
    return worker_stack;
  return DEFAULT_STACK;
}

static int drop_idle(void);

/* Disposes of the idle workers beyond the ones the program declared, so
   that their stacks go back to the heap (the Thread Manager frees them):
   kept, four joined threads' stacks were 262592 bytes the program's own
   handles and GWorlds could not have (a-heap run H-R68t4-1 against
   H-B68t4-1). Called by a thread that joins, the ended thread's worker
   just made idle (any thread but that worker itself). */
static void trim_idle(void) {
  unsigned long idle = 0;
  struct __mac_thread *t;
  idle_excess = 0;
  for (t = idle_workers; t; t = t->idle_next)
    idle++;
  while (idle > __mac_pool_workers() && drop_idle())
    idle--;
}

/* Tells if t is a thread that pthread_create made and that is not
   joined or detached-and-ended. */
static int known(struct __mac_thread *t) {
  struct __mac_thread *p;
  for (p = threads; p; p = p->next)
    if (p == t)
      return !t->idle;
  return 0;
}

/* The Thread Manager starts each worker here; it never returns (a returning
   thread would give its stack back to the heap). */
static pascal void *thread_entry(void *param) {
  struct __mac_thread *t = param;
  ThreadID id;
  UInt32 free_bytes = 0;
  if (GetCurrentThread(&id) == noErr && ThreadCurrentStackSpace(id, &free_bytes) == noErr) {
    __mac_stack_thread_start(&t->stack, id, free_bytes);
    t->stack_known = t->stack.lo != NULL;
  }
#if defined(__m68k__)
  t->top = (const char *)__builtin_frame_address(0) + 8;
#endif
  for (;;) {
#if defined(__m68k__)
    t->fp = NULL;
#endif
    while (!t->has_job) {
      __mac_stack_current = NULL;
      SetThreadState(kCurrentThreadID, kStoppedThreadState, kNoThreadID);
    }
    __mac_stack_current = t->stack_known ? &t->stack : NULL;
    if (setjmp(t->exit) == 0)
      t->result = t->start(t->arg);
    run_destructors(t);
    if (t->values) {
      unsigned k;
      for (k = 0; k < t->nvalues; k++)
        t->values[k] = NULL; /* the table stays */
    }
    __mac_stack_check();
    __mac_stack_current = NULL;
    t->has_job = 0;
    __mac_thread_ended(t);
    t->done = 1;
    if (t->detached) {
      make_idle(t);
      idle_excess = 1; /* it cannot dispose of itself: the next wait trims */
    }
  }
  return NULL;
}

/* A new worker with a stack of size bytes, idle (start-up) or with a job;
   NULL when the Thread Manager cannot make one. */
static struct __mac_thread *dead_workers; /* records of disposed workers */

static struct __mac_thread *new_worker(unsigned long size) {
  struct __mac_thread *t = dead_workers;
  ThreadID id;
  int reused = t != NULL;
  if (reused) {
    dead_workers = t->idle_next;
    t->has_job = 0;
    t->done = 0;
    t->stack_known = 0;
  } else if (!(t = calloc(1, sizeof *t))) {
    return NULL;
  }
  t->stack_size = size;
  if (NewThread(kCooperativeThread, thread_entry, t, (Size)size, kCreateIfNeeded, NULL, &id) !=
      noErr) {
    if (reused) {
      t->idle_next = dead_workers;
      dead_workers = t;
    } else {
      free(t);
    }
    return NULL;
  }
  t->id = id;
  if (!reused) {
    t->next = threads;
    threads = t;
  }
  workers_made++;
  return t;
}

/* Tells if a new worker's stack of size bytes may be made. A program that
   declared its plan keeps the Toolbox's reserve: the heap must hold the
   stack, the Thread Manager's own 12 KB and the reserve. One that declared
   nothing was not given room for threads in its SIZE, so, as before the
   pool, its stacks may take the heap until NewThread itself fails (eleven
   64 KB threads at once in a 1024 K partition on System 7.6.1, as on
   085250f; fixer runs FQ-spawnmany). */
static int room_for(unsigned long size) {
  unsigned long mb;
  if (!(__mac_pool_flags() & MEMC_DECLARED))
    return 1;
  mb = (unsigned long)MaxBlock();
  return mb >= size + 12288 && mb - size - 12288 >= __mac_pool_toolbox_reserve();
}

/* Disposes of one idle worker (the one with the biggest stack); gives 0
   when there is none. Its record stays (idle) for the next new worker. */
static int drop_idle(void) {
  struct __mac_thread **l, **big = NULL, *t;
  for (l = &idle_workers; *l; l = &(*l)->idle_next)
    if (!big || (*l)->stack_size > (*big)->stack_size)
      big = l;
  if (!big)
    return 0;
  t = *big;
  *big = t->idle_next;
  DisposeThread(t->id, NULL, false);
  t->id = kNoThreadID;
  t->idle_next = dead_workers;
  dead_workers = t;
  if (workers_made)
    workers_made--;
  return 1;
}

/* Sets the attributes to their defaults: joinable, default stack. */
int pthread_attr_init(pthread_attr_t *attr) {
  attr->__detach = PTHREAD_CREATE_JOINABLE;
  attr->__stacksize = 0;
  return 0;
}

/* Ends the use of the attributes. */
int pthread_attr_destroy(pthread_attr_t *attr) {
  (void)attr;
  return 0;
}

/* Sets if a new thread is joinable or detached. */
int pthread_attr_setdetachstate(pthread_attr_t *attr, int state) {
  if (state != PTHREAD_CREATE_JOINABLE && state != PTHREAD_CREATE_DETACHED)
    return EINVAL;
  attr->__detach = state;
  return 0;
}

/* Gets if a new thread is joinable or detached. */
int pthread_attr_getdetachstate(const pthread_attr_t *attr, int *state) {
  *state = attr->__detach;
  return 0;
}

/* Sets the stack size of a new thread, in bytes. */
int pthread_attr_setstacksize(pthread_attr_t *attr, size_t size) {
  if (size < 4096)
    return EINVAL;
  attr->__stacksize = size;
  return 0;
}

/* Gets the stack size of a new thread, in bytes. */
int pthread_attr_getstacksize(const pthread_attr_t *attr, size_t *size) {
  *size = attr->__stacksize ? attr->__stacksize : (size_t)DEFAULT_STACK;
  return 0;
}

/* Makes a cooperative thread that calls start(arg). The thread starts
   when the current thread waits. */
int pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                   void *(*start)(void *), void *arg) {
  struct __mac_thread *t;
  MP(__mac_mp_pthread_create(thread, attr, start, arg));
  ThreadID id;
  /* no size given: the plan's (pool.c) when the program declared one, which
     the workers made at start-up have; otherwise 32 KB, as before the plan
     (64 KB stacks halved how many threads fit: 13 at once on the q800
     against 24, a-heap runs S68-R) and as pthread_attr_getstacksize says */
  Size stack = attr && attr->__stacksize ? (Size)((attr->__stacksize + 15) & ~15UL) : (Size)default_stack();
  static int heap_grown;
  if (!have_manager())
    return EAGAIN;
  /* The Memory Manager does not grow the application heap while the
     current stack is a thread's (a block inside that heap): a thread could
     then use only the heap's free space, and malloc failed in a thread for
     anything but small blocks. So the heap grows to its limit once, before
     the first thread, as the Thread Manager's documentation advises.
     __crt_main has done so already (stack.c); this is for a program whose
     start-up is not __crt_main. */
  if (!heap_grown) {
    if (TrapAvailable(0xA063 /* _MaxApplZone */))
      MaxApplZone();
    heap_grown = 1;
  }
  {
    /* the idle worker with the smallest stack that is big enough */
    struct __mac_thread **l, **best = NULL;
    t = NULL;
    for (l = &idle_workers; *l; l = &(*l)->idle_next)
      if ((*l)->stack_size >= (unsigned long)stack &&
          (!best || (*l)->stack_size < (*best)->stack_size))
        best = l;
    if (best) {
      t = *best;
      *best = t->idle_next;
    }
  }
  if (!t) {
    /* a new worker, only while room_for allows; idle workers whose stacks
       are too small make room, also when NewThread finds none */
    for (;;) {
      while (!room_for((unsigned long)stack))
        if (!drop_idle())
          return EAGAIN;
      t = new_worker((unsigned long)stack);
      if (t)
        break;
      if (!drop_idle())
        return EAGAIN;
    }
  }
  t->idle = 0;
  {
    extern int (*__mac_exit_thread)(int);
    __mac_exit_thread = exit_thread;
  }
  t->start = start;
  t->arg = arg;
  t->result = NULL;
  t->done = 0;
  t->detached = attr && attr->__detach == PTHREAD_CREATE_DETACHED;
  t->has_job = 1;
  workers_busy++;
  __mac_pool_note_workers(workers_made, workers_busy, 0);
  SetThreadState(t->id, kReadyThreadState, kNoThreadID);
  *thread = t;
  (void)id;
  return 0;
}

/* The workers the program declared (pool.c), made at start-up by
   __crt_main (exit.c), right after the pool. In MP mode they are MP tasks
   (mp.c). */
void __mac_workers_init(void) {
  unsigned long n, k;
#if defined(__powerpc__)
  extern void __mac_workers_init_mp(void);
  if (__mac_mp) {
    __mac_workers_init_mp();
    return;
  }
#endif
  worker_stack = __mac_pool_thread_stack();
  n = __mac_pool_workers();
  if (!n || !have_manager())
    return;
  for (k = 0; k < n; k++) {
    struct __mac_thread *t = new_worker(worker_stack);
    if (!t)
      break;
    make_idle(t);
    workers_busy++; /* make_idle counted it down */
  }
  workers_busy = 0;
  __mac_pool_note_workers(workers_made, 0, 0);
}

/* Waits until a thread ends, and gives its result. */
int pthread_join(pthread_t thread, void **result) {
  MP(__mac_mp_pthread_join(thread, result));
  if (thread == pthread_self())
    return EDEADLK;
  if (!known(thread))
    return ESRCH;
  if (thread->detached)
    return EINVAL;
  while (!thread->done)
    yield();
  if (result)
    *result = thread->result;
  make_idle(thread);
  trim_idle();
  return 0;
}

/* Lets a thread release its record itself when it ends. */
int pthread_detach(pthread_t thread) {
  MP(__mac_mp_pthread_detach(thread));
  if (!known(thread))
    return ESRCH;
  if (thread->detached)
    return EINVAL;
  if (thread->done) {
    make_idle(thread);
    trim_idle();
  } else {
    thread->detached = 1;
  }
  return 0;
}

/* Ends the current thread with a result. In the main thread, it waits
   until all other threads end, then ends the program. */
void pthread_exit(void *result) {
  pthread_t self;
#if defined(__powerpc__)
  if (__mac_mp)
    __mac_mp_pthread_exit(result);
#endif
  self = pthread_self();
  if (self == &main_thread) {
    run_destructors(self);
    for (;;) {
      struct __mac_thread *t;
      int running = 0;
      for (t = threads; t; t = t->next)
        running |= t->has_job && !t->done;
      if (!running)
        break;
      yield();
    }
    exit(0);
  }
  self->result = result;
  longjmp(self->exit, 1);
}

/* Cancels a thread. A cooperative thread cannot be stopped from outside,
   thus cancellation is not available. */
int pthread_cancel(pthread_t thread) {
  (void)thread;
  return ENOTSUP;
}

/* Gives the current thread. */
pthread_t pthread_self(void) {
  ThreadID id;
  struct __mac_thread *t;
  MP(__mac_mp_pthread_self());
  if (!threads || !have_manager() || GetCurrentThread(&id) != noErr)
    return &main_thread;
  for (t = threads; t; t = t->next)
    if (t->id == id && !t->done)
      return t;
  return &main_thread;
}

/* Tells if two thread values are the same thread. */
int pthread_equal(pthread_t a, pthread_t b) {
  return a == b;
}

/* Sets the mutex attributes to their defaults: a normal mutex. */
int pthread_mutexattr_init(pthread_mutexattr_t *attr) {
  attr->__type = PTHREAD_MUTEX_DEFAULT;
  return 0;
}

/* Ends the use of the mutex attributes. */
int pthread_mutexattr_destroy(pthread_mutexattr_t *attr) {
  (void)attr;
  return 0;
}

/* Sets the mutex type: normal, recursive or error-checking. */
int pthread_mutexattr_settype(pthread_mutexattr_t *attr, int type) {
  if (type < PTHREAD_MUTEX_NORMAL || type > PTHREAD_MUTEX_ERRORCHECK)
    return EINVAL;
  attr->__type = type;
  return 0;
}

/* Gets the mutex type. */
int pthread_mutexattr_gettype(const pthread_mutexattr_t *attr, int *type) {
  *type = attr->__type;
  return 0;
}

/* Makes an unlocked mutex. */
int pthread_mutex_init(pthread_mutex_t *mutex, const pthread_mutexattr_t *attr) {
  mutex->__type = attr ? attr->__type : PTHREAD_MUTEX_DEFAULT;
  mutex->__count = 0;
  mutex->__owner = NULL;
  return 0;
}

/* Ends the use of a mutex. A locked mutex gives EBUSY. */
int pthread_mutex_destroy(pthread_mutex_t *mutex) {
  MP(mutex->__count ? EBUSY : 0);
  return mutex->__owner ? EBUSY : 0;
}

/* Locks a mutex, and waits until the deadline (NULL: no deadline). */
static int lock(pthread_mutex_t *mutex, const struct timespec *abstime) {
  pthread_t self = pthread_self();
  if (mutex->__owner == self) {
    if (mutex->__type != PTHREAD_MUTEX_RECURSIVE)
      return EDEADLK;
    mutex->__count++;
    return 0;
  }
  while (mutex->__owner) {
    if (abstime && passed(abstime))
      return ETIMEDOUT;
    yield();
  }
  mutex->__owner = self;
  mutex->__count = 1;
  return 0;
}

/* Locks a mutex, and waits while another thread has it. A thread that
   locks a non-recursive mutex again gets EDEADLK. */
int pthread_mutex_lock(pthread_mutex_t *mutex) {
  MP(__mac_mp_mutex_lock(mutex, NULL, 0));
  return lock(mutex, NULL);
}

/* Locks a mutex, or gives EBUSY when it is locked. */
int pthread_mutex_trylock(pthread_mutex_t *mutex) {
  pthread_t self;
  MP(__mac_mp_mutex_lock(mutex, NULL, 1));
  self = pthread_self();
  if (mutex->__owner && (mutex->__owner != self ||
                         mutex->__type != PTHREAD_MUTEX_RECURSIVE))
    return EBUSY;
  return lock(mutex, NULL);
}

/* Locks a mutex, and gives ETIMEDOUT at the time abstime. */
int pthread_mutex_timedlock(pthread_mutex_t *mutex, const struct timespec *abstime) {
  MP(__mac_mp_mutex_lock(mutex, abstime, 0));
  return lock(mutex, abstime);
}

/* Unlocks a mutex that the current thread has. */
int pthread_mutex_unlock(pthread_mutex_t *mutex) {
  MP(__mac_mp_mutex_unlock(mutex));
  if (mutex->__owner != pthread_self())
    return EPERM;
  if (--mutex->__count == 0)
    mutex->__owner = NULL;
  return 0;
}

/* Sets the condition variable attributes to their defaults. */
int pthread_condattr_init(pthread_condattr_t *attr) {
  attr->__reserved = 0;
  return 0;
}

/* Ends the use of the condition variable attributes. */
int pthread_condattr_destroy(pthread_condattr_t *attr) {
  (void)attr;
  return 0;
}

/* Makes a condition variable. */
int pthread_cond_init(pthread_cond_t *cond, const pthread_condattr_t *attr) {
  (void)attr;
  cond->__seq = 0;
  return 0;
}

/* Ends the use of a condition variable. */
int pthread_cond_destroy(pthread_cond_t *cond) {
  (void)cond;
  return 0;
}

/* Unlocks the mutex, waits for a signal or the deadline (NULL: none),
   then locks the mutex again. */
static int wait(pthread_cond_t *cond, pthread_mutex_t *mutex,
                const struct timespec *abstime) {
  unsigned long seq = cond->__seq;
  unsigned count = mutex->__count;
  pthread_t self = pthread_self();
  int err = 0;
  if (mutex->__owner != self)
    return EPERM;
  mutex->__owner = NULL;
  mutex->__count = 0;
  while (cond->__seq == seq) {
    if (abstime && passed(abstime)) {
      err = ETIMEDOUT;
      break;
    }
    yield();
  }
  while (mutex->__owner)
    yield();
  mutex->__owner = self;
  mutex->__count = count;
  return err;
}

/* Waits for a signal on the condition variable. */
int pthread_cond_wait(pthread_cond_t *cond, pthread_mutex_t *mutex) {
  MP(__mac_mp_cond_wait(cond, mutex, NULL));
  return wait(cond, mutex, NULL);
}

/* Waits for a signal, and gives ETIMEDOUT at the time abstime. */
int pthread_cond_timedwait(pthread_cond_t *cond, pthread_mutex_t *mutex,
                           const struct timespec *abstime) {
  MP(__mac_mp_cond_wait(cond, mutex, abstime));
  return wait(cond, mutex, abstime);
}

/* Wakes the threads that wait on the condition variable. POSIX permits
   this to wake more than one. */
int pthread_cond_signal(pthread_cond_t *cond) {
  MP(__mac_mp_cond_wake(cond, 0));
  cond->__seq++;
  return 0;
}

/* Wakes all threads that wait on the condition variable. */
int pthread_cond_broadcast(pthread_cond_t *cond) {
  MP(__mac_mp_cond_wake(cond, 1));
  cond->__seq++;
  return 0;
}

/* Makes a key for a value per thread, with a destructor (or NULL). */
int pthread_key_create(pthread_key_t *key, void (*destructor)(void *)) {
  unsigned k;
  struct __mac_thread *t;
  MP(__mac_mp_key_create(key, destructor));
  for (k = 0; k < nkeys && keys[k].used; k++)
    ;
  if (k == nkeys) {
    unsigned n = nkeys ? nkeys * 2 : 16;
    struct key *grown;
    if (nkeys >= PTHREAD_KEYS_MAX)
      return EAGAIN;
    if (n > PTHREAD_KEYS_MAX)
      n = PTHREAD_KEYS_MAX;
    grown = realloc(keys, n * sizeof *keys);
    if (!grown)
      return ENOMEM;
    while (nkeys < n) {
      grown[nkeys].used = 0;
      grown[nkeys].destructor = NULL;
      nkeys++;
    }
    keys = grown;
  }
  keys[k].used = 1;
  keys[k].destructor = destructor;
  if (k < main_thread.nvalues)
    main_thread.values[k] = NULL;
  for (t = threads; t; t = t->next)
    if (k < t->nvalues)
      t->values[k] = NULL;
  *key = k;
  return 0;
}

/* Ends the use of a key. The destructor is not called. */
int pthread_key_delete(pthread_key_t key) {
  MP(__mac_mp_key_delete(key));
  if (key >= nkeys || !keys[key].used)
    return EINVAL;
  keys[key].used = 0;
  return 0;
}

/* Gives the current thread's value for a key. */
void *pthread_getspecific(pthread_key_t key) {
  struct __mac_thread *t;
  MP(__mac_mp_getspecific(key));
  t = pthread_self();
  if (key >= t->nvalues)
    return NULL;
  return (void *)t->values[key];
}

/* Sets the current thread's value for a key. */
int pthread_setspecific(pthread_key_t key, const void *value) {
  struct __mac_thread *t;
  MP(__mac_mp_setspecific(key, value));
  t = pthread_self();
  if (key >= nkeys || !keys[key].used)
    return EINVAL;
  if (key >= t->nvalues) {
    /* The thread's table grows to the size of the key table. */
    const void **grown;
    unsigned n = nkeys;
    if (!value)
      return 0;
    grown = realloc((void *)t->values, n * sizeof *grown);
    if (!grown)
      return ENOMEM;
    while (t->nvalues < n)
      grown[t->nvalues++] = NULL;
    t->values = grown;
  }
  t->values[key] = value;
  return 0;
}

/* Calls init one time. A second thread waits until the first call
   ends. */
int pthread_once(pthread_once_t *once, void (*init)(void)) {
  MP(__mac_mp_once(once, init));
  if (once->__done == 0) {
    once->__done = 1;
    init();
    once->__done = 2;
  }
  while (once->__done != 2)
    yield();
  return 0;
}

/* Gives the processor to the next ready thread. */
int sched_yield(void) {
  MP(__mac_mp_sched_yield());
  yield();
  return 0;
}

/* Waits for a time, and lets the other threads run. The clock is the
   fine clock (__mac_microseconds, in time.c): microseconds, or ticks on
   System 6. A wait of more than 0 always lets the other threads run one
   time, also when the time ends at once. */
int nanosleep(const struct timespec *req, struct timespec *rem) {
  unsigned long long us, end, left;
  if (req->tv_nsec < 0 || req->tv_nsec >= 1000000000L) {
    errno = EINVAL;
    return -1;
  }
#if defined(__powerpc__)
  if (__mac_mp) {
    if (__mac_mp_nanosleep(req)) /* before rem: std passes the same timespec for both */
      return -1;
    if (rem) {
      rem->tv_sec = 0;
      rem->tv_nsec = 0;
    }
    return 0;
  }
#endif
  us = (unsigned long long)req->tv_sec * 1000000 +
       (unsigned long)((req->tv_nsec + 999) / 1000);
  end = __mac_microseconds() + us;
  if (us >= 1000) {
    /* The other programs get a turn in a short sleep too: a loop of these
       may wait for one of them, which could not run otherwise. */
    unsigned long at = TickCount();
    __mac_wait_till(at | !at);
    __mac_wait();
    __mac_wait_till(0);
  } else if (us) {
    yield();
  }
  while (__mac_microseconds() < end) {
    if (__mac_canceled())
      return -1;
    if (__mac_thread_signal())
      return -1;
    left = end - __mac_microseconds();
    if ((long long)left > 20000) { /* the other programs too, and signals from them */
      unsigned long at = TickCount() + (left < 60000000 ? (unsigned long)left / 16667 : 3600);
      __mac_wait_till(at | !at);
      __mac_wait();
      __mac_wait_till(0);
    } else {
      yield();
    }
  }
  if (rem) {
    rem->tv_sec = 0;
    rem->tv_nsec = 0;
  }
  return 0;
}

/* Waits for a number of microseconds. */
int usleep(useconds_t usec) {
  struct timespec t;
  t.tv_sec = (time_t)(usec / 1000000);
  t.tv_nsec = (long)(usec % 1000000) * 1000;
  return nanosleep(&t, NULL);
}

/* Lets the other threads run, and about once a tick the other programs
   too: a cooperative Mac switches programs only in the Event Manager's
   calls. EventAvail with an empty mask takes no event from the program.
   It is called only when the program has started QuickDraw (CurrentA5
   points to a port), because the Event Manager needs it. */
static void wait_turn(void);
void __mac_wait(void) {
  __mac_doze_not();
  wait_turn();
}

/* The same for a wait that is woken when it may end (__mac_changed). */
void __mac_wait_woken(void) {
  wait_turn();
}

static void wait_turn(void) {
  static unsigned long last;
  unsigned long now;
  if (!__mac_mp)
    __mac_proc_hook();          /* MP mode: __mac_mp_blue_poll does it */
  MPV(__mac_mp_wait_quiet());
  yield();
  if ((__mac_me || __mac_children || __mac_wait_events()) && !__mac_threads_running()) {
    EventRecord ev;
    int saved = errno;
    __mac_need_quickdraw();
    if (WaitNextEvent(__mac_wait_events(), &ev, __mac_wait_ticks(), NULL))
      __mac_wait_event(&ev);
    __mac_waited();
    errno = saved;
    return;
  }
  now = TickCount();
  if (now != last) {
    long *a5 = *(long **)0x904;
    short take = __mac_wait_events();
    last = now;
    if (a5 && *a5) {
      EventRecord ev;
      int saved = errno;
      if (take || __mac_me || __mac_children) { /* EventAvail gives a child no time */
        if (WaitNextEvent(take, &ev, __mac_me || __mac_children, NULL))
          __mac_wait_event(&ev);
      } else
        EventAvail(0, &ev);
      errno = saved;
    }
  }
}

#if defined(__powerpc__)
/* For mp.c's proxies and its main-thread wait (mp.h). */
int __mac_have_thread_manager(void) {
  return have_manager();
}

void __mac_blue_yield(void) {
  if (have_manager())
    yield();
}
#endif

/* The threads that pthread_create made and that have not ended (mp.h). A
   cooperative thread that is running counts until its start function
   returns. */
int __mac_threads_running(void) {
  struct __mac_thread *t;
  int n = 0;
#if defined(__powerpc__)
  if (__mac_mp)
    return __mac_mp_threads_running();
#endif
  for (t = threads; t; t = t->next)
    n += !t->done && !t->idle && t->has_job;
  return n;
}

/* The thread mode (mp.h). */
int __mac_thread_mode(void) {
#if defined(__powerpc__)
  if (__mac_mp)
    return MAC_THREADS_MP;
#endif
  return have_manager() ? MAC_THREADS_COOPERATIVE : MAC_THREADS_NONE;
}

#if !defined(__powerpc__)
/* Every thread may call the Toolbox when threads are cooperative. */
int __mac_in_main_task(void) {
  return 1;
}

/* The call that a preemptive task has the main thread make (mp.h): for programs
   that name it. */
#undef __mac_blue_call
void __mac_blue_call(void (*fn)(void *), void *arg);
void __mac_blue_call(void (*fn)(void *), void *arg) {
  fn(arg);
}

/* On the main thread, not on one that pthread_create made. */
int __mac_on_main(void) {
  return pthread_self() == (pthread_t)&main_thread;
}
#endif
