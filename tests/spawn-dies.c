/* A tool without the C library, so it ends without taking its arguments, as
 * one does that crashes in its first instructions. tests/spawn.c starts it
 * when it is next to it. Link it with --no-libc.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
int main(void) {
  return 0;
}
