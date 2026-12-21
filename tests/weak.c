/* Checks that a PowerPC program can find out if a function of a library that
 * not every Mac has is there: the headers declare the functions of
 * MPLibrary and DriverServicesLib weak, so clang keeps the test of their
 * address. tools/simppc.py has no MPLibrary, and with --nubus no
 * DriverServicesLib. tests/run.sh compares the line that this prints.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <stdio.h>
#include <DriverServices.h>
#include <Multiprocessing.h>

int main(void) {
  unsigned long at = 0;
  if (UpTime != NULL)
    at = UpTime().lo;
  printf("UpTime %s, MPCreateTask %s\n", UpTime != NULL && at ? "yes" : "no",
         MPCreateTask != NULL ? "yes" : "no");
  return 0;
}
