/* malloc and friends, over the pool (pool.c, macmem.h): every block of every
 * thread, in every thread mode and on both CPUs, comes from the pool that
 * start-up takes, or from overflow memory that the main thread adds. None of
 * them aborts: a request that cannot be met gives NULL with ENOMEM, and a
 * failed realloc leaves the old block as it was.
 *
 * Alignment: every block is 8-byte aligned (the pool's blocks have an 8-byte
 * header and 8-byte sizes) on both CPUs; that covers double, long long and
 * max_align_t, and what Rust's std relies on. aligned_alloc, posix_memalign
 * and memalign give more, up to 64 KiB.
 *
 * Before the pool, each block was a NewPtr of its own (and memory blocks of
 * the Memory Manager cost 8 to 31 bytes each, and NewPtr on a Plus walks the
 * heap: 72 ms a call with 2000 blocks alive). Freeing alternate blocks of
 * 1000 bytes then left 101 to 210 KB of the heap unusable as one block; the
 * pool keeps all of that inside one block.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <malloc.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <macstack.h>
#include "macos.h"
#include "mp.h"

void *__mac_pool_alloc(size_t n, size_t align, int clear);
void __mac_pool_free(void *p);
void *__mac_pool_realloc(void *old, size_t n);
size_t __mac_pool_usable(void *p);

/* Gives a block of n bytes, or NULL with ENOMEM. */
void *malloc(size_t n) {
  __mac_stack_check();
  return __mac_pool_alloc(n, 8, 0);
}

/* Releases a block from malloc and friends. */
void free(void *p) {
  __mac_pool_free(p);
}

/* Gives a zeroed block for count objects of size bytes. */
void *calloc(size_t count, size_t size) {
  __mac_stack_check();
  if (size && count > (size_t)0x7FFFFFFF / size) {
    errno = ENOMEM;
    return NULL;
  }
  return __mac_pool_alloc(count * size, 8, 1);
}

/* Changes the size of a block; it can move. On failure the old block stays. */
void *realloc(void *old, size_t n) {
  __mac_stack_check();
  return __mac_pool_realloc(old, n);
}

/* Gives a block of n bytes at a multiple of align (a power of 2). */
void *aligned_alloc(size_t align, size_t n) {
  if (!align || (align & (align - 1))) {
    errno = EINVAL;
    return NULL;
  }
  __mac_stack_check();
  return __mac_pool_alloc(n, align, 0);
}

/* The same as aligned_alloc. */
void *memalign(size_t align, size_t n) {
  return aligned_alloc(align, n);
}

/* Puts an aligned block in *out; gives 0 or an error number. */
int posix_memalign(void **out, size_t align, size_t n) {
  void *p;
  int saved = errno;
  if (align % sizeof(void *) || (align & (align - 1)))
    return EINVAL;
  p = aligned_alloc(align, n);
  if (!p) {
    errno = saved;
    return ENOMEM;
  }
  *out = p;
  return 0;
}

/* Gives the number of bytes that the block p can hold. */
size_t malloc_usable_size(void *p) {
  return __mac_pool_usable(p);
}
