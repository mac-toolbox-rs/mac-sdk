/* The thread mode a program asks for (mp.h). This definition is alone in
 * its archive member, so that a program's own definition of
 * __mac_thread_config takes its place: the linker then never takes this
 * member. In Rust:
 *
 *     #[no_mangle]
 *     pub static __mac_thread_config: [u32; 2] = [0x5448_5244, 1];   // 'THRD', cooperative
 *
 * mode 0 (AUTO, this default): preemptive MP tasks where Multiprocessing
 * Services 2.0 or later is there (PowerPC, Mac OS 8.6 and later), the Thread
 * Manager's cooperative threads elsewhere. 1: the Thread Manager's
 * threads always. 2: no threads (pthread_create gives EAGAIN).
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include "mp.h"

const struct __mac_thread_config __mac_thread_config = {MAC_THREAD_CONFIG_MAGIC,
                                                        MAC_THREAD_CONFIG_AUTO};
