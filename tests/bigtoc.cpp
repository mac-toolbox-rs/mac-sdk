/* Checks a program with a TOC that is larger than 32 KiB (tests/bigtoc.py
 * makes the C file with the globals). peflink.py then sets the TOC anchor
 * (r2) 32 KiB into the TOC. The test reads every global through the TOC,
 * and throws a C++ exception through the C function, which the unwinder
 * finds through the TOC. It also checks that no TOC entry has the offset
 * 0, in the middle of the TOC. tests/run.sh runs the PowerPC build in
 * tools/simppc.py and checks the console output: "all ok" at the end.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <cstdio>
#include <stdexcept>
#include <string>

extern "C" int bigtoc_sum(int (*check)(int));
extern "C" const int bigtoc_expect;

/* Gives the sum back as it is. */
static int keep(int s)
{
  return s;
}

/* Throws the sum as an exception. */
static int raise(int s)
{
  throw std::runtime_error("sum " + std::to_string(s));
}

/* Runs the checks and prints one line for each, then "all ok". */
int main()
{
  int bad = 0;
  int s = bigtoc_sum(keep);
  std::printf("%s sum %d\n", s == bigtoc_expect ? "ok" : "FAILED", s);
  bad += s != bigtoc_expect;
  std::string want = "sum " + std::to_string(bigtoc_expect);
  try {
    bigtoc_sum(raise);
    std::printf("FAILED no exception\n");
    bad++;
  } catch (const std::exception &e) {
    bool same = want == e.what();
    std::printf("%s exception %s\n", same ? "ok" : "FAILED", e.what());
    bad += !same;
  }
  // The word at r2 is no TOC entry (see tests/cxx.cpp).
  void *const *toc;
  __asm__("mr %0, 2" : "=r"(toc));
  std::printf("%s no TOC entry at r2\n", *toc ? "FAILED" : "ok");
  bad += *toc != nullptr;
  if (!bad)
    std::printf("all ok\n");
  return 0;
}
