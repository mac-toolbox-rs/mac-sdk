/* dlopen, dlsym and dlerror with the plug-in of plugin-lib.c, on the main
 * thread and on a task. For Mac OS 9: the plug-in is
 * "Macintosh HD:std-test:plug.pef", and plug.c is any text file beside it.
 * Link this program with --plugin-host tools/link/plugin-host.json, and the
 * plug-in with --shared, --imports tools/link/plugin-host.json and an
 * --export for each function that is looked up here.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
static int bad;
#define check(n, c) do { int ok_ = (c); if (!ok_) bad++; printf("%s %s\n", ok_ ? "ok " : "BAD", n); } while (0)
static void *all(void *w) {
  void *h = dlopen("Macintosh HD:std-test:plug.pef", RTLD_NOW);
  if (!h) h = dlopen("/Macintosh HD/std-test/plug.pef", RTLD_NOW);
  if (!h) { printf("BAD dlopen: %s\n", dlerror()); bad++; return 0; }
  const char *(*name)(void) = (const char *(*)(void))dlsym(h, "plug_name");
  int (*add)(int, int) = (int (*)(int, int))dlsym(h, "plug_add");
  int (*thr)(void) = (int (*)(void))dlsym(h, "plug_thread");
  long (*sys)(void) = (long (*)(void))dlsym(h, "plug_system");
  int *v = dlsym(h, "plug_value");
  check("symbols", name && add && thr && sys && v);
  if (bad) return 0;
  check("name", !strcmp(name(), "plug")); check("data", *v == 42);
  check("call", add(4, -3) == 11); check("thread", thr() == 7);
  if (w) check("system call", sys());
  check("missing symbol", !dlsym(h, "nothing") && strstr(dlerror(), "nothing"));
  check("missing file", !dlopen("nofile", RTLD_NOW) && dlerror());
  check("not a plug-in", !dlopen("/Macintosh HD/std-test/plug.c", RTLD_NOW) && dlerror() && !dlerror());
  return 0;
}
int main(void) { pthread_t t; all((void *)1); printf("on a task\n"); if (pthread_create(&t, 0, all, 0)) bad++; else pthread_join(t, 0); printf(bad ? "FAILED %d\n" : "PASS%d\n", bad); fflush(stdout); return bad; }
