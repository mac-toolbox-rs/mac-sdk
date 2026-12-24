/* libmactask.a: main in a preemptive MP task (proc.c), with a stack of
 * 1 MB. Link it before libmacos.a (macapp.py --main-task; in Rust,
 * "-C link-arg=-lmactask"): the program itself does not change. Not for a
 * program that calls the Toolbox from main.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
extern const unsigned long __mac_main_task_stack;
const unsigned long __mac_main_task_stack = 1024 * 1024;
