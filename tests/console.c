/* Checks the console window (tools/macapp.py --console window): output
 * with wrapping, tabs and scrolling, and lines typed for stdin.
 * tests/run.sh runs it in tools/sim68k.py --keys and tools/simppc.py
 * --keys, typing "Ada\n" and then Command-period (end of input), and
 * looks for the text it draws.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <stdio.h>
#include <string.h>

int main(void) {
  char buf[64];
  int i, ok;
  printf("Name? ");
  ok = fgets(buf, sizeof buf, stdin) && strcmp(buf, "Ada\n") == 0;
  printf("Hello, %s", buf);
  for (i = 0; i < 30; i++)          /* more than the window's rows */
    printf("line %d\tend\n", i);
  printf("caf\xC3\xA9 \xE2\x82");         /* UTF-8, with a character in two writes */
  fflush(stdout);
  printf("\xAC \x8E\n");              /* a byte that is not UTF-8 is drawn as it is */
  printf("prompt\xC9");               /* MacRoman: drawn before the wait for input */
  ok = ok && !fgets(buf, sizeof buf, stdin) && feof(stdin);
  printf(ok ? "console ok\n" : "console FAILED\n");
  return 0;
}
