/* The network's interfaces: the loopback, and the one that the TCP/IP (or
 * MacTCP) control panel sets up, when it is on.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include "socket.h"

struct entry {
  struct ifaddrs i;
  struct sockaddr_in addr, mask, broadcast;
};

static void describe(struct entry *e, const char *name, unsigned flags, in_addr_t addr, in_addr_t mask) {
  e->addr.sin_family = e->mask.sin_family = e->broadcast.sin_family = AF_INET;
  e->addr.sin_addr.s_addr = addr;
  e->mask.sin_addr.s_addr = mask;
  e->broadcast.sin_addr.s_addr = addr | ~mask;
  e->i.ifa_name = (char *)name;
  e->i.ifa_flags = flags;
  e->i.ifa_addr = (struct sockaddr *)&e->addr;
  e->i.ifa_netmask = (struct sockaddr *)&e->mask;
  if (flags & IFF_BROADCAST)
    e->i.ifa_broadaddr = (struct sockaddr *)&e->broadcast;
}

/* The entries are one block, which starts with the first. */
int getifaddrs(struct ifaddrs **list) {
  struct entry *e = calloc(2, sizeof *e);
  in_addr_t addr, mask = 0;
  if (!e) {
    errno = ENOMEM;
    return -1;
  }
  describe(&e[0], "lo0", IFF_UP | IFF_RUNNING | IFF_LOOPBACK, 0x7F000001, 0xFF000000);
  addr = __mac_ip_config(&mask);
  if (addr) {
    describe(&e[1], "en0", IFF_UP | IFF_RUNNING | IFF_BROADCAST, addr, mask);
    e[0].i.ifa_next = &e[1].i;
  }
  *list = &e[0].i;
  return 0;
}

void freeifaddrs(struct ifaddrs *list) {
  free(list);
}

unsigned if_nametoindex(const char *name) {
  if (!strcmp(name, "lo0"))
    return 1;
  if (!strcmp(name, "en0"))
    return 2;
  errno = ENODEV;
  return 0;
}

char *if_indextoname(unsigned index, char *name) {
  if (index == 1 || index == 2)
    return strcpy(name, index == 1 ? "lo0" : "en0");
  errno = ENXIO;
  return NULL;
}
