/* The atomic operations that clang calls when the CPU cannot do them
 * itself: the __sync_* functions (on the 68000, which has no CAS) and
 * the __atomic_* functions (8-byte and odd-size objects, and the generic
 * ones for any size).
 *
 * On 68k the classic Mac OS threads are cooperative (runtime/libc/thread.c):
 * a thread switch occurs only in a call that waits. Thus a plain read,
 * change and write is atomic between threads. On PowerPC the threads may
 * be preemptive MP tasks (runtime/libc/mp.c), so every function here takes
 * one spin lock (lwarx/stwcx., held for a few instructions); clang makes
 * the 1-, 2- and 4-byte operations itself there, so these are the 8-byte
 * and the generic ones. These functions are not atomic with respect to
 * interrupt code, such as a completion routine; do not use the same object
 * from interrupt code and from a thread (on PowerPC that could spin for
 * ever).
 *
 * clang knows these names as builtins, so each function has a C name
 * and an assembler label that gives it the real name.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <stddef.h>

/* From string.c; the runtime has no C library headers. */
void *memcpy(void *restrict dst, const void *restrict src, size_t n);
int memcmp(const void *a, const void *b, size_t n);

#if defined(__powerpc__)
/* The lock of the PowerPC functions. A task that finds it held spins: the
   holder is a task that was preempted inside one of these functions, and
   runs again within its time slice. */
static volatile int atomic_lock;
static void lock(void) {
  while (__atomic_exchange_n(&atomic_lock, 1, __ATOMIC_ACQUIRE))
    while (__atomic_load_n(&atomic_lock, __ATOMIC_RELAXED))
      ;
}
static void unlock(void) { __atomic_store_n(&atomic_lock, 0, __ATOMIC_RELEASE); }
#define LOCK() lock()
#define UNLOCK() unlock()
#else
#define LOCK() ((void)0)
#define UNLOCK() ((void)0)
#endif

typedef unsigned char u1;
typedef unsigned short u2;
typedef unsigned int u4;
typedef unsigned long long u8;

/* The __sync_ functions for one size N with type T:
   fetch_and_OP and OP_and_fetch for add, sub, or, and, xor and nand,
   the two compare-and-swap functions, lock_test_and_set and
   lock_release. */
#define SYNC_OP(N, T, OP, EXPR)                                                \
  T sync_fetch_and_##OP##_##N(volatile T *p, T v)                              \
      __asm__("__sync_fetch_and_" #OP "_" #N);                                 \
  /* Changes *p and gives the old value. */                                    \
  T sync_fetch_and_##OP##_##N(volatile T *p, T v) {                            \
    T old;                                                                     \
    LOCK();                                                                    \
    old = *p;                                                                  \
    *p = (T)(EXPR);                                                            \
    UNLOCK();                                                                  \
    return old;                                                                \
  }                                                                            \
  T sync_##OP##_and_fetch_##N(volatile T *p, T v)                              \
      __asm__("__sync_" #OP "_and_fetch_" #N);                                 \
  /* Changes *p and gives the new value. */                                    \
  T sync_##OP##_and_fetch_##N(volatile T *p, T v) {                            \
    T old, new;                                                                \
    LOCK();                                                                    \
    old = *p;                                                                  \
    *p = new = (T)(EXPR);                                                      \
    UNLOCK();                                                                  \
    return new;                                                                \
  }

#define SYNC(N, T)                                                             \
  SYNC_OP(N, T, add, old + v)                                                  \
  SYNC_OP(N, T, sub, old - v)                                                  \
  SYNC_OP(N, T, or, old | v)                                                   \
  SYNC_OP(N, T, and, old & v)                                                  \
  SYNC_OP(N, T, xor, old ^ v)                                                  \
  SYNC_OP(N, T, nand, ~(old & v))                                              \
  T sync_val_cas_##N(volatile T *p, T expected, T desired)                     \
      __asm__("__sync_val_compare_and_swap_" #N);                              \
  /* Sets *p to desired if it holds expected; gives the old value. */          \
  T sync_val_cas_##N(volatile T *p, T expected, T desired) {                   \
    T old;                                                                     \
    LOCK();                                                                    \
    old = *p;                                                                  \
    if (old == expected)                                                       \
      *p = desired;                                                            \
    UNLOCK();                                                                  \
    return old;                                                                \
  }                                                                            \
  _Bool sync_bool_cas_##N(volatile T *p, T expected, T desired)                \
      __asm__("__sync_bool_compare_and_swap_" #N);                             \
  /* Sets *p to desired if it holds expected; tells if it did. */              \
  _Bool sync_bool_cas_##N(volatile T *p, T expected, T desired) {              \
    _Bool done = 0;                                                            \
    LOCK();                                                                    \
    if (*p == expected) {                                                      \
      *p = desired;                                                            \
      done = 1;                                                                \
    }                                                                          \
    UNLOCK();                                                                  \
    return done;                                                               \
  }                                                                            \
  T sync_lock_test_and_set_##N(volatile T *p, T v)                             \
      __asm__("__sync_lock_test_and_set_" #N);                                 \
  /* Sets *p to v and gives the old value. */                                  \
  T sync_lock_test_and_set_##N(volatile T *p, T v) {                           \
    T old;                                                                     \
    LOCK();                                                                    \
    old = *p;                                                                  \
    *p = v;                                                                    \
    UNLOCK();                                                                  \
    return old;                                                                \
  }                                                                            \
  void sync_lock_release_##N(volatile T *p) __asm__("__sync_lock_release_" #N); \
  /* Sets *p to 0. */                                                          \
  void sync_lock_release_##N(volatile T *p) {                                  \
    LOCK();                                                                    \
    *p = 0;                                                                    \
    UNLOCK();                                                                  \
  }

SYNC(1, u1)
SYNC(2, u2)
SYNC(4, u4)
SYNC(8, u8)

void sync_synchronize(void) __asm__("__sync_synchronize");
/* A full memory barrier. One processor runs all threads, so it only
   keeps the compiler from moving memory accesses across it. */
void sync_synchronize(void) { __asm__ __volatile__("" ::: "memory"); }

/* The sized __atomic_ functions for one size N with type T. The memory
   order arguments do not matter on one processor. */
#define ATOMIC_OP(N, T, OP, EXPR)                                              \
  T atomic_fetch_##OP##_##N(volatile T *p, T v, int order)                     \
      __asm__("__atomic_fetch_" #OP "_" #N);                                   \
  /* Changes *p and gives the old value. */                                    \
  T atomic_fetch_##OP##_##N(volatile T *p, T v, int order) {                   \
    T old;                                                                     \
    (void)order;                                                               \
    LOCK();                                                                    \
    old = *p;                                                                  \
    *p = (T)(EXPR);                                                            \
    UNLOCK();                                                                  \
    return old;                                                                \
  }

#define ATOMIC(N, T)                                                           \
  ATOMIC_OP(N, T, add, old + v)                                                \
  ATOMIC_OP(N, T, sub, old - v)                                                \
  ATOMIC_OP(N, T, or, old | v)                                                 \
  ATOMIC_OP(N, T, and, old & v)                                                \
  ATOMIC_OP(N, T, xor, old ^ v)                                                \
  ATOMIC_OP(N, T, nand, ~(old & v))                                            \
  T atomic_load_##N(const volatile T *p, int order) __asm__("__atomic_load_" #N); \
  /* Gives *p. */                                                              \
  T atomic_load_##N(const volatile T *p, int order) {                          \
    T v;                                                                       \
    (void)order;                                                               \
    LOCK();                                                                    \
    v = *p;                                                                    \
    UNLOCK();                                                                  \
    return v;                                                                  \
  }                                                                            \
  void atomic_store_##N(volatile T *p, T v, int order)                         \
      __asm__("__atomic_store_" #N);                                           \
  /* Sets *p to v. */                                                          \
  void atomic_store_##N(volatile T *p, T v, int order) {                       \
    (void)order;                                                               \
    LOCK();                                                                    \
    *p = v;                                                                    \
    UNLOCK();                                                                  \
  }                                                                            \
  T atomic_exchange_##N(volatile T *p, T v, int order)                         \
      __asm__("__atomic_exchange_" #N);                                        \
  /* Sets *p to v and gives the old value. */                                  \
  T atomic_exchange_##N(volatile T *p, T v, int order) {                       \
    T old;                                                                     \
    (void)order;                                                               \
    LOCK();                                                                    \
    old = *p;                                                                  \
    *p = v;                                                                    \
    UNLOCK();                                                                  \
    return old;                                                                \
  }                                                                            \
  _Bool atomic_cas_##N(volatile T *p, T *expected, T desired, int s, int f)    \
      __asm__("__atomic_compare_exchange_" #N);                                \
  /* Sets *p to desired if it holds *expected and tells if it did;        \
     otherwise puts the value of *p in *expected. */                           \
  _Bool atomic_cas_##N(volatile T *p, T *expected, T desired, int s, int f) {  \
    _Bool done = 0;                                                            \
    (void)s;                                                                   \
    (void)f;                                                                   \
    LOCK();                                                                    \
    if (*p == *expected) {                                                     \
      *p = desired;                                                            \
      done = 1;                                                                \
    } else {                                                                   \
      *expected = *p;                                                          \
    }                                                                          \
    UNLOCK();                                                                  \
    return done;                                                               \
  }

ATOMIC(1, u1)
ATOMIC(2, u2)
ATOMIC(4, u4)
ATOMIC(8, u8)

/* The generic __atomic_ functions, for an object of any size. */
void atomic_load(size_t size, const volatile void *src, void *dst, int order)
    __asm__("__atomic_load");
/* Copies the object at src to dst. */
void atomic_load(size_t size, const volatile void *src, void *dst, int order) {
  (void)order;
  LOCK();
  memcpy(dst, (const void *)src, size);
  UNLOCK();
}

void atomic_store(size_t size, volatile void *dst, void *src, int order)
    __asm__("__atomic_store");
/* Copies src to the object at dst. */
void atomic_store(size_t size, volatile void *dst, void *src, int order) {
  (void)order;
  LOCK();
  memcpy((void *)dst, src, size);
  UNLOCK();
}

void atomic_exchange(size_t size, volatile void *p, void *v, void *old, int order)
    __asm__("__atomic_exchange");
/* Copies the object at p to old, then v to the object at p. */
void atomic_exchange(size_t size, volatile void *p, void *v, void *old, int order) {
  (void)order;
  LOCK();
  memcpy(old, (const void *)p, size);
  memcpy((void *)p, v, size);
  UNLOCK();
}

_Bool atomic_compare_exchange(size_t size, volatile void *p, void *expected,
                              void *desired, int s, int f)
    __asm__("__atomic_compare_exchange");
/* Copies desired to the object at p if it equals *expected, and tells if
   it did; otherwise copies the object at p to expected. */
_Bool atomic_compare_exchange(size_t size, volatile void *p, void *expected,
                              void *desired, int s, int f) {
  _Bool done = 0;
  (void)s;
  (void)f;
  LOCK();
  if (memcmp((const void *)p, expected, size) == 0) {
    memcpy((void *)p, desired, size);
    done = 1;
  } else {
    memcpy(expected, (const void *)p, size);
  }
  UNLOCK();
  return done;
}

_Bool atomic_is_lock_free(size_t size, const volatile void *p)
    __asm__("__atomic_is_lock_free");
/* Tells if objects of this size are lock free: on 68k all are, since no
   operation here takes a lock; on PowerPC those of 1, 2 and 4 bytes, which
   clang makes itself. */
_Bool atomic_is_lock_free(size_t size, const volatile void *p) {
  (void)p;
#if defined(__powerpc__)
  return size == 1 || size == 2 || size == 4;
#else
  (void)size;
  return 1;
#endif
}
