/* pty.h - openpty (PowerPC, pty.c): a terminal that a program makes.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#ifndef _PTY_H_
#define _PTY_H_

#include <sys/cdefs.h>
#include <termios.h>

_BEGIN_STD_C

/* Makes a terminal. What is written to *master is typed on it, and what
   programs write to it is read from *master. *slave is for them: give it to
   posix_spawn as descriptors 0, 1 and 2. name is not used (a terminal has no
   path here): give NULL. */
int openpty(int *master, int *slave, char *name, const struct termios *t, const struct winsize *size);

_END_STD_C

#endif
