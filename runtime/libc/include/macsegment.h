/* Segments: the code of a PowerPC program that is in memory only when it is
 * used. `pef-ld --segment-size KB` makes them; docs/segments.md describes
 * them. A program without segments has no use for this header.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#ifndef _MACSEGMENT_H
#define _MACSEGMENT_H

#ifdef __cplusplus
extern "C" {
#endif

struct __mac_segments_info {
  unsigned long count, loaded;              /* segments: all, and in memory now */
  unsigned long bytes, loaded_bytes;        /* the same in bytes */
  unsigned long peak_bytes;                 /* the most in memory at a time */
  unsigned long loads, unloads;             /* how often */
  unsigned long microseconds;               /* spent loading */
};
void __mac_segments_get_info(struct __mac_segments_info *out);

/* Loads segment number n (from 0) now. Code that runs at interrupt level, or
   that must not wait, must be loaded before (or linked with --resident).
   Gives 0, or -1 when there is no such segment. */
int __mac_segment_preload(unsigned long n);

/* Gives back the memory of every segment that no function is running in, and
   gives how many bytes that were. The next call into one loads it again. It
   does nothing (0) while the program has other threads, whose stacks it does
   not look at, and when it is not called on the main thread. */
unsigned long __mac_segments_unload(void);

#ifdef __cplusplus
}
#endif

#endif
