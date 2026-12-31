/* Linux's epoll for the classic Mac OS (runtime/libc/epoll.c).
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#ifndef _SYS_EPOLL_H
#define _SYS_EPOLL_H
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#define EPOLL_CLOEXEC O_CLOEXEC
#define EPOLLIN 0x1
#define EPOLLPRI 0x2
#define EPOLLOUT 0x4
#define EPOLLERR 0x8
#define EPOLLHUP 0x10
#define EPOLLRDHUP 0x2000
#define EPOLLEXCLUSIVE (1u << 28)
#define EPOLLONESHOT (1u << 30)
#define EPOLLET (1u << 31)
#define EPOLL_CTL_ADD 1
#define EPOLL_CTL_DEL 2
#define EPOLL_CTL_MOD 3
typedef union epoll_data { void *ptr; int fd; uint32_t u32; uint64_t u64; } epoll_data_t;
struct epoll_event { uint32_t events; epoll_data_t data; };
#ifdef __cplusplus
extern "C" {
#endif
int epoll_create(int size);
int epoll_create1(int flags);
int epoll_ctl(int ep, int op, int fd, struct epoll_event *event);
int epoll_wait(int ep, struct epoll_event *events, int max, int timeout);
int epoll_pwait(int ep, struct epoll_event *events, int max, int timeout, const sigset_t *mask);
#ifdef __cplusplus
}
#endif
#endif
