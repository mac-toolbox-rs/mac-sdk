/* Starting programs, beside what <spawn.h> has (PowerPC; System 7.5 or
 * later). See docs/posix.md, "Starting programs".
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#ifndef MACSPAWN_H
#define MACSPAWN_H
#include <sys/types.h>
#ifdef __cplusplus
extern "C" {
#endif

/* A program with its main in an MP task of the given stack size: define
 *     const unsigned long __mac_main_task_stack = 1024 * 1024;
 * in the program (proc.c). */
extern const unsigned long __mac_main_task_stack;

enum {
  MAC_SPAWN_STARTING = 0, /* it has not had the processor yet, or loads still */
  MAC_SPAWN_TOOL = 1,     /* it has this C library: arguments, descriptors, a status */
  MAC_SPAWN_APP = 2,      /* a program without this library: it has none of them */
  MAC_SPAWN_ENDED = 3
};

/* What the child pid (from posix_spawn) turned out to be. Waits until that
   is known, at most ms milliseconds. -1 with ECHILD when it is no child. */
int mac_spawn_kind(pid_t pid, int ms);

/* 1 when the program at path is a command-line tool (it runs in the
   background only: --background-only), 0 when it may have windows, -1 with
   errno when it is no program. */
int mac_is_tool(const char *path);

/* Forgets the child pid: it runs on, and waitpid does not see it. Brings it
   to the front when front is not 0. */
int mac_spawn_forget(pid_t pid, int front);

/* Opens documents as a double click does. app is a program's path, or NULL
   for the program that each document belongs to; docs ends with NULL and may
   be empty or NULL. A program that runs already gets the documents and comes
   to the front. Gives 0, or an errno. Does not wait for the program. */
int mac_open(const char *app, char *const docs[]);

/* Tells that what this program starts are tools (on is 1), also when they
   have a window of their own if they are opened in the Finder. So one that
   runs already is started from a copy, where posix_spawn gives EBUSY. */
void mac_spawn_copies(int on);

/* While on is 1, each read, write and nanosleep of this program fails with
   ECANCELED, also one that waits now. A program that runs a tool as a call
   (a shell with tools in it) sets it in its SIGINT handler to end the tool,
   and clears it when the tool has returned. */
void mac_cancel_io(int on);

/* For a program with an event loop of its own that shows what other programs
   write (a terminal): the sleep, in ticks, for its next WaitNextEvent. It is
   0 when something has moved in a pipe or a terminal since the last call,
   then 1, and more and more (at most 12) while nothing does; the call after
   next is awake as soon as something moves (PowerPC). */
long mac_idle_ticks(void);

/* The path of the folder that "/" is (docs/posix.md, "The Unix root"), or
   NULL when there is none. Its files, unlike its folders, are not in "/". */
const char *mac_unix_root(void);

/* What this program starts from now on runs for a user of Multiple Users, by
   the name in "/home/NAME", and not for who uses the Mac: a server's session.
   Its getpwuid gives that user, and the library keeps it out of the files and
   the programs of others (docs/posix.md, "Users"). NULL or the owner's name
   ends that. -1 with ENOENT when there is no such user, and with EPERM in a
   program that runs for one itself. */
int mac_spawn_user(const char *name);

/* The user that program pid was started for in that way, or "". */
const char *mac_process_user(pid_t pid);

/* The account of the user with the home "/home/NAME" ("Bob Lee" for boblee, in
   the Mac's letters), or NULL when no user of Multiple Users has that name. */
const char *mac_user_account(const char *name);

/* 1 when Multiple Users is on: this Mac asks who logs in. */
int mac_multiple_users(void);

/* Looks for that folder again: an installer has made one, or the program has
   set UNIX_ROOT itself. */
void mac_unix_root_again(void);

#ifdef __cplusplus
}
#endif
#endif
