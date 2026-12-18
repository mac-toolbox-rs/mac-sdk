/* The memory sizes a program declares (macmem.h). This definition is alone
 * in its archive member, so that a program's own definition of
 * __mac_memory_config takes its place (as threadcfg.c's does). The linker
 * finds the structure by its symbol, resolves every field and writes the
 * result back (MEMC_LINKED). In Rust, mac-toolbox-rs's mac_memory! writes
 * the definition; by hand:
 *
 *     #[no_mangle]
 *     pub static mut __mac_memory_config: [u32; 12] = [
 *         0x4D45_4D43, (1 << 16) | 0x4000,   // 'MEMC', version 1, MEMC_DECLARED
 *         2 << 20, 0, 0,                     // pool 2 MiB, pool_min and toolbox default
 *         (8 << 16) | 0xFFFF,                // 8 threads, proxies automatic
 *         0, 0, 0, 0, 0, 0];
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <macmem.h>

struct __mac_memory_config __mac_memory_config = {
    MAC_MEMORY_MAGIC, MAC_MEMORY_VERSION, 0, 0, 0, 0, MEMC_AUTO, MEMC_AUTO, 0, 0, 0, 0, {0, 0}};
