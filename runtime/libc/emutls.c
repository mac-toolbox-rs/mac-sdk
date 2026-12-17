/* thread_local (and _Thread_local) variables for the classic Mac OS.
 *
 * The Thread Manager's threads have no thread pointer, so clang uses
 * emulated TLS for these targets: each access to a thread_local variable
 * calls __emutls_get_address with the variable's control record, which
 * gives the address of the current thread's copy. A copy is made at the
 * first access in each thread, from the variable's initial value. The
 * copies of a thread are released when it ends (thread.c runs the key
 * destructors). Other key destructors can use thread_local variables,
 * for example libc++abi's, which calls the destructors of the
 * thread_local objects. So the copies are released only in the last
 * round of key destructors.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* The control record that clang makes for each thread_local variable
   (__emutls_v.NAME). */
struct __emutls_control {
  size_t size;   /* bytes */
  size_t align;  /* bytes, a power of 2 */
  union {
    uintptr_t index; /* 0: no index yet; otherwise 1 + the variable's slot */
    void *address;
  } object;
  void *value;   /* the initial value (__emutls_t.NAME), or NULL for zero */
};

/* The copies of one thread: slots[i] is the copy of the variable with
   index i + 1. */
struct copies {
  uintptr_t count;
  unsigned rounds;  /* the rounds of key destructors that keep the copies */
  void *slots[];
};

static pthread_key_t key;
static pthread_once_t key_once = PTHREAD_ONCE_INIT;
static uintptr_t next_index;

/* Releases the copies of a thread that ends, in the last round of key
   destructors. In an earlier round, the copies stay for the next round. */
static void release_copies(void *p) {
  struct copies *c = p;
  uintptr_t i;
  if (c->rounds > 0) {
    c->rounds--;
    pthread_setspecific(key, c);
    return;
  }
  for (i = 0; i < c->count; i++)
    free(c->slots[i]);
  free(c);
}

/* Makes the key that holds each thread's copies. */
static void make_key(void) {
  pthread_key_create(&key, release_copies);
}

/* Gives the address of the current thread's copy of a thread_local
   variable, and makes the copy at the first access. Gives NULL when
   there is no memory. */
void *__emutls_get_address(struct __emutls_control *control) {
  struct copies *c;
  uintptr_t i;
  void *obj;
  pthread_once(&key_once, make_key);
#if defined(__powerpc__)
  /* Two MP tasks may meet a variable for the first time at once. */
  if (__atomic_load_n(&control->object.index, __ATOMIC_ACQUIRE) == 0) {
    uintptr_t mine = __atomic_add_fetch(&next_index, 1, __ATOMIC_ACQ_REL), none = 0;
    __atomic_compare_exchange_n(&control->object.index, &none, mine, 0, __ATOMIC_ACQ_REL,
                                __ATOMIC_ACQUIRE);
  }
#else
  if (control->object.index == 0)
    control->object.index = ++next_index;
#endif
  i = control->object.index - 1;
  c = pthread_getspecific(key);
  if (c == NULL || i >= c->count) {
    uintptr_t n = next_index + 8;
    struct copies *bigger = realloc(c, sizeof *c + n * sizeof c->slots[0]);
    if (bigger == NULL)
      return NULL;
    memset(bigger->slots + (c ? bigger->count : 0), 0,
           (n - (c ? bigger->count : 0)) * sizeof bigger->slots[0]);
    if (c == NULL)
      bigger->rounds = PTHREAD_DESTRUCTOR_ITERATIONS - 1;
    bigger->count = n;
    c = bigger;
    pthread_setspecific(key, c);
  }
  obj = c->slots[i];
  if (obj == NULL) {
    size_t align = control->align < sizeof(void *) ? sizeof(void *) : control->align;
    size_t size = (control->size + align - 1) & ~(align - 1);
    obj = aligned_alloc(align, size ? size : align);
    if (obj == NULL)
      return NULL;
    if (control->value)
      memcpy(obj, control->value, control->size);
    else
      memset(obj, 0, control->size);
    c->slots[i] = obj;
  }
  return obj;
}
