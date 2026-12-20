/* The host agent: when the system extension "Rust Host Agent" is installed
 * and a computer on the Mac's serial port answers, the program's standard
 * output, error and input go there, and so does its exit status. Without
 * either, nothing changes: the console is the file or the window.
 *
 * The agent's driver is ".RDbg" and takes Control calls (its agent.c has
 * the list). All that a program holds of it is this file.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <string.h>
#include <Devices.h>
#include <LowMem.h>
#include "macos.h"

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

/* Each gives 0 when the host is not there. */
int __mac_host_write(int fd, const void *buf, size_t n) {
  return attached && call(kWrite, fd, (long)buf, (long)n, 0, NULL) == noErr;
}

int __mac_host_read(void *buf, size_t n, long *count) {
  return attached && call(kRead, (long)buf, (long)n, 0, 0, count) == noErr;
}

void __mac_host_exit(int status) {
  if (attached)
    call(kExit, status, 0, 0, 0, NULL);
  attached = 0;
}
