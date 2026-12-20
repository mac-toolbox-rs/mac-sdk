/* The host agent: when the system extension "Rust Host Agent" is installed
 * and a computer on the Mac's serial port answers, the program's standard
 * output, error and input go there, and so does its exit status. Without
 * either, nothing changes: the console is the file or the window.
 *
 * The agent's driver is ".RDbg" and takes Control calls (the toolchain's
 * agent/src/control.rs has the list). All that a program holds of it is this file.
 *
 * Threads. The calls are synchronous Control calls of a device driver, which
 * only the main task may make on Mac OS 9: an MP task's write, read or exit
 * comes here through the main thread. read and write on descriptors 0 to 2
 * are requests from a task already (route.c: the console's calls may wait,
 * so a proxy, a cooperative thread of the main task, makes them), and _exit
 * is one too (exit.c), so the status goes out once, from the main thread,
 * after exit's hooks. The functions below also route a task's call
 * themselves, for any other caller. Cooperative threads (68k, and PowerPC
 * without MP) are threads of the main task and call the driver directly;
 * the calls do not yield, so two never interleave. A read waits in the
 * driver until the host answers: until then the main task (the main thread,
 * the proxies, the cooperative threads) does not run; MP tasks do.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <string.h>
#include <Devices.h>
#include <LowMem.h>
#include "macos.h"
#include "mp.h"

enum { kAttach = 100, kWrite = 101, kRead = 102, kExit = 103 };

static short ref;
static int attached;

static OSErr call(short code, long a, long b, long c, long d, long *third) {
  CntrlParam pb;
  long *arg = (long *)pb.csParam;
  OSErr err;
  memset(&pb, 0, sizeof pb);
  pb.ioCRefNum = ref;
  pb.csCode = code;
  arg[0] = a; arg[1] = b; arg[2] = c; arg[3] = d;
  err = PBControlSync((ParmBlkPtr)&pb);
  if (third)
    *third = arg[2];
  return err;
}

/* Tells the agent that the program has started, and where it was loaded:
   that is what a debugger on the host needs to use the debug file. On 68k
   the address of the image; on PowerPC the code address and the TOC of
   __crt_main, from its descriptor. */
void __mac_host_attach(void) {
#if defined(__m68k__)
  extern char __start[];
  long cpu = 1, a = (long)__start, b = 0;
#else
  extern void __crt_main(void);
  const long *descriptor = (const long *)__crt_main;
  long cpu = 2, a = descriptor[0], b = descriptor[1];
#endif
  if (OpenDriver("\p.RDbg", &ref) != noErr)
    return;
  attached = call(kAttach, cpu, a, b, (long)LMGetCurApName(), NULL) == noErr;
}

#if defined(__powerpc__)
/* A task's call, made by the main thread (or a proxy) for it. */
struct host_x {
  int what, fd, r;
  void *buf;
  size_t n;
  long *count;
};
static void host_t(void *p);
#define ON_TASK(...)                                                       \
  if (__mac_mp_on_task()) {                                                \
    struct host_x x = {__VA_ARGS__};                                       \
    __mac_blue_call_wait(host_t, &x);                                      \
    return x.r;                                                            \
  }
#else
#define ON_TASK(...)
#endif

/* Each gives 0 when the host is not there. */
int __mac_host_write(int fd, const void *buf, size_t n) {
  ON_TASK(kWrite, fd, 0, (void *)buf, n, NULL)
  return attached && call(kWrite, fd, (long)buf, (long)n, 0, NULL) == noErr;
}

int __mac_host_read(void *buf, size_t n, long *count) {
  ON_TASK(kRead, 0, 0, buf, n, count)
  return attached && call(kRead, (long)buf, (long)n, 0, 0, count) == noErr;
}

static int host_exit(int status) {
  ON_TASK(kExit, status, 0, NULL, 0, NULL)
  if (attached)
    call(kExit, status, 0, 0, 0, NULL);
  attached = 0;                 /* once */
  return 0;
}

void __mac_host_exit(int status) {
  host_exit(status);
}

#if defined(__powerpc__)
static void host_t(void *p) {
  struct host_x *x = p;
  if (x->what == kWrite)
    x->r = __mac_host_write(x->fd, x->buf, x->n);
  else if (x->what == kRead)
    x->r = __mac_host_read(x->buf, x->n, x->count);
  else
    x->r = host_exit(x->fd);
}
#endif
