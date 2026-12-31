/* The network's interfaces for the classic Mac OS (runtime/libc/ifaddrs.c).
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#ifndef _IFADDRS_H
#define _IFADDRS_H
#include <sys/socket.h>
struct ifaddrs {
  struct ifaddrs *ifa_next;
  char *ifa_name;
  unsigned ifa_flags;
  struct sockaddr *ifa_addr, *ifa_netmask, *ifa_broadaddr;
  void *ifa_data;
};
#ifdef __cplusplus
extern "C" {
#endif
int getifaddrs(struct ifaddrs **list);
void freeifaddrs(struct ifaddrs *list);
#ifdef __cplusplus
}
#endif
#endif
