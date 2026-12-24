/* The plug-in that plugin.c loads (pef-ld --shared).
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <OSUtils.h>
#include <Memory.h>
static int counter = 5;
static int *where = &counter;
static char zeros[5000];
static int twice(int x) { return 2 * x; }
int (*const table[])(int) = {twice, abs};
static void *run(void *a) { return (char *)a + 1; }
int plug_value = 42;
const char *plug_name(void) { return "plug"; }
int plug_add(int a, int b) { ++*where; char *s = malloc(100); strcpy(s, "in the plug-in"); printf("%s: %d, zero %d\n", s, counter, zeros[4999]); free(s); return table[0](a) + table[1](b); }
int plug_thread(void) { pthread_t t; void *r = 0; if (pthread_create(&t, 0, run, (void *)6)) return -1; pthread_join(t, &r); return (int)r; }
long plug_system(void) { return FreeMem() > 0 && TickCount() != 0; }
