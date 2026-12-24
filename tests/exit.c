/* Checks the order of what the C library does at exit (runtime/libc/exit.c):
 * the functions given to atexit, on_exit and __cxa_atexit (as clang
 * registers C++ static destructors), the last registered first; the
 * functions with __attribute__((destructor)), those without a priority
 * before the others and a high priority number before a low one (and all
 * of them when there are hundreds, as in a large C++ program); then the
 * flush of the files that are still open, also of one that fflush(NULL)
 * flushed before. tests/run.sh compares the lines
 * in "exit.out" with the order below, and those in the console output.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#define _DEFAULT_SOURCE
#include <stdio.h>
#include <stdlib.h>

int __cxa_atexit(void (*fn)(void *), void *arg, void *dso);
extern void *__dso_handle;

static FILE *out;

/* Writes a line to the open file, which nothing closes, and to stdout. */
static void line(const char *text) {
  fprintf(out, "%s\n", text);
  printf("%s\n", text);
}

static void plain(void) { line("2 atexit"); }
static void second(void) { line("1 atexit from an atexit function"); }
static void first(void) { atexit(second); }
/* 200 more, in between: each knows its number. */
static long next = 200;
static void one_of_many(void *n) {
  if ((long)n != next--)
    line("FAILED one of many");
}

static void with_status(int status, void *arg) {
  line(status == 3 && arg == &out && next == 0 ? "3 on_exit" : "FAILED on_exit");
}
static void object(void *arg) { line(arg); }

/* As a C++ static object: made by a constructor, before main. */
__attribute__((constructor(200))) static void make(void) {
  __cxa_atexit(object, (void *)"5 static destructor", &__dso_handle);
}

__attribute__((destructor(200))) static void low(void) { line("8 destructor(200)"); }
__attribute__((destructor(300))) static void high(void) { line("7 destructor(300)"); }
__attribute__((destructor)) static void none(void) { line("6 destructor"); }

int main(void) {
  out = fopen("exit.out", "w");
  if (!out)
    return 1;
  __cxa_atexit(object, (void *)"4 static destructor", &__dso_handle);
  on_exit(with_status, &out);
  for (long i = 1; i <= 200; i++)
    if (__cxa_atexit(one_of_many, (void *)i, &__dso_handle))
      line("FAILED __cxa_atexit");
  atexit(plain);
  atexit(first);
  /* After this the file must still be flushed at exit. */
  line("0 main");
  fflush(NULL);
  return 3;
}
