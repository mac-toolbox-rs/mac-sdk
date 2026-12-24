/* The stack size of main's task (proc.c), 0: main runs on the main thread,
 * as in every program that uses the Toolbox. This definition is alone in
 * its archive member, so that a program's own takes its place. In Rust:
 *
 *     #[no_mangle]
 *     pub static __mac_main_task_stack: usize = 1024 * 1024;
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
extern const unsigned long __mac_main_task_stack;
const unsigned long __mac_main_task_stack = 0;
