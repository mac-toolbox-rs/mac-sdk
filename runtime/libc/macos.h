/* The classic Mac OS layer under picolibc: what the C library's file,
 * console, memory and time functions call, written with this SDK's
 * Toolbox headers.
 *
 * Copyright (C) clang-retro contributors.
 * SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception */
#ifndef MACOS_LIBC_H
#define MACOS_LIBC_H

#include <stddef.h>
#include <dirent.h>
#include <Files.h>
#include <Gestalt.h>
#include <OSUtils.h>

/* Gestalt, which is safe on every System. On 68k the trap is new in System
   6.0.4; before it, calling it is an unimplemented trap, a system error
   (ID 12). Gives the Gestalt result, or gestaltUndefSelectorErr and a
   response of 0 on a Mac that has no Gestalt, so that callers treat it as
   "this feature is not there". On PowerPC every System has Gestalt. */
static __inline__ OSErr __mac_gestalt(OSType selector, long *response) {
#if TARGET_CPU_68K
  if (!TrapAvailable(_Gestalt)) {
    *response = 0;
    return gestaltUndefSelectorErr;
  }
#endif
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wuser-defined-warnings"
  return Gestalt(selector, response);
#pragma clang diagnostic pop
}

/* The result of a call that this System does not have (the Toolbox's
   unimpErr, which the headers do not declare). */
enum { __mac_unimpErr = -4 };

/* errFSNameTooLong: ENAMETOOLONG. */
enum { __mac_too_long_err = -1410 };
/* Not an error of the File Manager's: symbolic links go in a circle (link.c). */
enum { __mac_loop_err = -30999 };

/* Tells if the File Manager has the HFS calls (PBGetCatInfo, PBGetFCBInfo,
   PBDirCreate, ...), which come with the 128K ROM. The 64K ROM of the Mac
   128K and 512K has MFS only, with no folders, and a call to an HFS trap
   there is a system error (ID 12). PowerPC Macs all have them. */
static __inline__ int __mac_has_hfs(void) {
#if TARGET_CPU_68K
  return TrapAvailable(0xA260 /* _HFSDispatch */);
#else
  return 1;
#endif
}

/* errno for a File Manager or Memory Manager result. */
int __mac_errno(OSErr err);

/* File names are UTF-8 on the program's side (roman.c). The Unicode
 * characters of MacRoman's 0x80 to 0xFF: */
extern const unsigned short __mac_roman_hi[128];
/* The MacRoman character for a Unicode one, or -1. */
int __mac_roman_char(unsigned long c);
/* Makes *c, a character of MacRoman with an accent, the letter alone and
 * gives the accent (a combining character), or 0. */
unsigned __mac_split_mark(unsigned long *c);
/* The character at s, of n > 0 bytes, and its length in bytes. A byte that
 * is no part of a UTF-8 character is one of MacRoman. */
unsigned __mac_utf8_get(const char *s, size_t n, unsigned long *c);
/* Puts c in out as 1 to 4 bytes of UTF-8, and gives how many. */
unsigned __mac_utf8_put(unsigned long c, char *out);
/* A UTF-8 name in MacRoman: gives its length, of which at most size
 * characters are in out, or -1 when MacRoman lacks a character of it. */
int __mac_to_roman(const char *s, size_t len, unsigned char *out, unsigned size);
/* Whether a name needs the File Manager's calls for long names (longname.c):
 * MacRoman lacks a character of it, or it has more than 31. */
static __inline__ int __mac_is_long(const char *s, size_t len) {
  int n = __mac_to_roman(s, len, NULL, 0);
  return n < 0 || n > 31;
}
/* A name in UTF-8 that grows by one character at a time. {out, size, 0, 0x80}
 * is an empty one; n is its length, also when that is not below size, and out
 * is then not to be used. */
struct __mac_name {
  char *out;
  size_t size, n;
  unsigned long last;
};
void __mac_name_add(struct __mac_name *o, unsigned long c);
/* Ends the name with a 0 and gives n. */
size_t __mac_name_end(struct __mac_name *o);
/* A Mac name as a POSIX name, in UTF-8 and with ":" for "/". Gives its
 * length: below size, or out is not to be used. */
size_t __mac_posix_name(const unsigned char *name, char *out, size_t size);
/* The same of a name or path from the program, where some of it may be
 * MacRoman. */
size_t __mac_utf8_name(const char *s, size_t len, char *out, size_t size);

/* A POSIX or Mac path as a Pascal string: "a/b" is ":a:b", "/Disk/a" is
 * "Disk:a", and a name without "/" is used as it is (a Mac path). Returns
 * 0, or -1 with errno set when the path is too long. */
int __mac_path(const char *path, Str255 out);
/* Whether path is a folder that the File Manager does not have, and which
   __mac_path refuses (EBUSY): IS_ROOT for "/", with the volumes and the folders
   of the Unix root, IS_VOLUMES for "/Volumes", with the volumes alone (only
   with a Unix root), else 0; and the same of the current folder. */
enum { IS_ROOT = 1, IS_VOLUMES };
int __mac_is_root(const char *path);
extern volatile int __mac_at_root;
/* The directory IDs that stand for them. "/" has what the File Manager gives
   as the parent of a volume's root. */
#define ALL_VOLUMES 1
#define VOLUMES_FOLDER (-2)
#define ROOT_ID(is) ((is) == IS_VOLUMES ? VOLUMES_FOLDER : ALL_VOLUMES)
#define ID_ROOT(id) ((id) == ALL_VOLUMES ? IS_ROOT : (id) == VOLUMES_FOLDER ? IS_VOLUMES : 0)

/* The Unix root (root.c): the folder with "/usr", "/etc" and the others. */
struct __mac_root {
  short vref;
  long dir;
  Str255 path;                  /* its Mac path, with ":" at the end */
  char user[32];                /* the user of Multiple Users at the Mac ("boblee"), else "" */
  char owner[32];               /* the owner's name in /etc/passwd, else "" */
  Str255 tmp_path;              /* "/tmp" of a limited user, else "" */
};
/* NULL when there is none. The first call is on the main thread. */
const struct __mac_root *__mac_root(void);
/* Makes the next path look for it again: an installer has made one. */
void __mac_root_again(void);
/* Whether c is a folder of the root that is in "/"; *mac gets where it is in
   the root ("usr:bin:"). */
int __mac_root_name(const char *c, unsigned len, const char **mac);
/* The i-th of them, or NULL. */
const char *__mac_root_nth(unsigned i);
/* The Mac path of folder dir, with ":" at its end; -1 when there is none. */
int __mac_folder_name(short vref, long dir, Str255 out);
/* An account's name as "/home/NAME" has it; out has 32 bytes. */
void __mac_unix_name(const unsigned char *name, char *out);
int __mac_users_on(void);
/* The Mac path of "/tmp" when it is not the root's, or NULL. */
const unsigned char *__mac_root_tmp(void);
int __mac_user_limited(void);

#if defined(__powerpc__)
/* The users of Multiple Users (users.c). */
void __mac_users_begin(void);
/* The Mac path of "/home/NAME", with ":" at its end; 0: it is no user's. */
int __mac_home_path(const char *name, unsigned len, Str255 out);
/* The user whose "/home/USER" the folder name in folder parent is, or NULL. */
const char *__mac_home_name(short vref, long parent, const unsigned char *name);
int __mac_in_home(void);        /* is the current folder "/home", with homes that are not in it? */
const char *__mac_home_nth(int i);      /* 0 reads the accounts again */
const char *__mac_home_account(long dir); /* the user with that folder in "Users" */
/* The user that this program runs for when it is not who uses the Mac: a
   server's session (mac_spawn_user), else "". */
extern char __mac_session[32];
int __mac_user_give(int proc);
void __mac_user_take(int proc);
int __mac_user_may_signal(long pid);
/* What such a program may do: 0, or -1 with EACCES. The first is for an item, by
   its Mac path from the current folder; the second for what is in a folder. */
int __mac_user_item(const unsigned char *path, int write);
int __mac_user_folder(short vref, long dir);
int __mac_user_is_home(const unsigned char *path); /* is it a "/home/NAME" itself? 0 in other programs */
int __mac_user_runs(short vref, long dir);      /* 1: programs in this folder */
#else /* a 68k Mac has one user: Multiple Users needs Mac OS 9 */
#define __mac_users_begin() ((void)0)
#define __mac_home_account(dir) ((const char *)0)
#define __mac_user_give(proc) 0
#define __mac_user_take(proc) ((void)0)
#define __mac_user_may_signal(pid) 1
#define __mac_user_runs(vref, dir) 1
#define __mac_home_path(name, len, out) 0
#define __mac_home_name(vref, parent, name) ((const char *)0)
#define __mac_home_nth(i) ((const char *)0)
#define __mac_in_home() 0
#define __mac_session ""
#define __mac_user_item(path, write) 0
#define __mac_user_folder(vref, dir) 0
#define __mac_user_is_home(path) 0
#endif

/* The same. When the path's last part is a name of more than 31 characters
 * and there is no such item, MAC_PATH_FILE and MAC_PATH_FOLDER make an
 * empty one, and the result is 1. MAC_PATH_RENAME is for rename, which
 * holds the replace lock (mp.h): it does not wait for a rename. */
enum { MAC_PATH_FIND, MAC_PATH_FILE, MAC_PATH_FOLDER, MAC_PATH_RENAME };
int __mac_path_for(const char *path, Str255 out, int how);
/* With how: a symbolic link that path itself names is not followed (those in
 * its folders are). MAC_PATH_FOLDER and MAC_PATH_RENAME never follow it. */
#define MAC_PATH_LINK 0x100
/* None is followed: __mac_follow has done it. */
#define MAC_PATH_PLAIN 0x200
/* The end of the data fork of a PowerPC program with segments that a copy need
 * not have (spawn.c, segment.c). 'SEGP': the first size bytes are the program
 * without them; 'SEGF': this is such a copy, original has them, and size is 1
 * when the copy is in the same folder. */
struct __mac_shared_segments {
  unsigned long magic, size;
  FSSpec original;
};
#if defined(__powerpc__)
_Static_assert(sizeof(struct __mac_shared_segments) == 80, "tools/link/shared-segments.py writes 80 bytes");
#endif
/* Symbolic links (link.c): files of type 'slnk' and creator 'rhap' with the
 * target's path in the data fork, as Mac OS X keeps them on these disks. */
#define IS_LINK(info) ((info).fdType == 'slnk' && (info).fdCreator == 'rhap')
/* The path with its symbolic links replaced by what they name: path itself
 * when it has none, or one in buf, of PATH_MAX bytes, which path may be in
 * too. follow: 1, also when the last part is one; and LINK_MISSING when the
 * caller has found nothing at the path itself. Gives NULL with errno set when
 * they go in a circle or the path gets too long. */
#define LINK_MISSING 2
const char *__mac_follow(const char *path, char *buf, int follow);
/* The same for an item that is to be made, changed or deleted. */
int __mac_path_write(const char *path, Str255 out, int how);
/* The volume that a full Mac path begins with, or 0. */
short __mac_volume_of(const Str255 name);

/* Names of more than 31 characters, or with characters that MacRoman lacks
 * (longname.c; Mac OS 9, and HFS volumes on 68k). */
/* 1 when there can be such names. */
int __mac_long_names(void);
/* The alias of the item with the long name c (len bytes) in the folder
 * of a Mac path; how is as for __mac_path_for, and *made is 1 when it made
 * the item. */
OSErr __mac_long_alias(StringPtr folder, const char *c, unsigned len, int how, int *made,
                       Str255 alias);
/* When name is the alias of an item in folder dir of volume vref, puts the
 * item's long name, a POSIX name, in out and gives its length; else 0. */
unsigned __mac_long_name(short vref, long dir, Str255 name, char out[256]);
/* Gives the item of a Mac path the long name c. */
OSErr __mac_long_rename(StringPtr name, const char *c, unsigned len);
#if defined(__powerpc__)
#define __mac_long_list(name) 0
#define __mac_long_only(vref, dir, name, away) 0
#else
/* Whether this is the name of the file with a folder's long names. */
int __mac_long_list(const unsigned char *name);
/* Whether a folder has only that file in it; with away it is deleted. */
int __mac_long_only(short vref, long dir, StringPtr name, int away);
#endif

/* Sets the type and the creator of the file of a Mac path (fd.c). */
void __mac_set_type(StringPtr name, OSType type, OSType creator);
/* The Finder flag that says "a file to run" of a file that is no program, for
   chmod +x: the Finder uses this bit (kIsShared) only for programs. */
#define MAC_EXEC 0x0040
void __mac_set_exec(StringPtr name, int on);

/* The File Manager reference number of file descriptor fd, or 0 when fd
   is not an open file (the console, or a closed descriptor). */
short __mac_fd_ref(int fd);

/* The POSIX path of folder dir on volume vol (0 and 0: the current
   folder), in buf or in a new block when buf is NULL. Gives NULL with
   errno set on an error. */
char *__mac_folder_path(short vol, long dir, char *buf, size_t size);

/* Puts the POSIX path of the item name (as the File Manager gives it) of
   folder dir in buf, of PATH_MAX bytes. Gives 0, or -1 with errno set. */
int __mac_item_path(short vol, long dir, const unsigned char *name, char *buf);

/* Puts the path of the open folder fd in buf, of PATH_MAX bytes. Gives 0,
   or -1 with errno set: ENOTDIR when fd is not a folder. */
int __mac_folder_fd_path(int fd, char *buf);

/* The microseconds since the Mac started, from the finest clock that
   the Mac has (runtime/libc/time.c). The value never goes back. */
unsigned long long __mac_microseconds(void);

/* 1 when __mac_microseconds steps in microseconds, 0 when it steps in
   ticks (1/60 second). */
int __mac_microseconds_fine(void);

/* Seconds east of UTC of the Mac's clock. */
long __mac_gmt_delta(void);

/* The catalog information of path (a POSIX or Mac path; "" and "." are
   the current folder). The name buffer must stay valid while pb is used.
   Returns noErr or the File Manager's error. */
OSErr __mac_cat_info(const char *path, CInfoPBRec *pb, Str255 name);
/* The same of a symbolic link itself. */
OSErr __mac_cat_info_link(const char *path, CInfoPBRec *pb, Str255 name);

/* Deletes the file or the empty folder at a Mac path (files.c). */
OSErr __mac_delete(StringPtr name);

/* PBGetFCBInfo of the open file ref into fcb, with the file's name in
   name. An MFS volume (400K disks) does not return the name, so then the
   file is looked up by its number among the volume's files. Returns noErr
   or the File Manager's error. */
OSErr __mac_fcb_info(short ref, FCBPBRec *fcb, Str255 name);

/* The Mac's file date (local seconds since 1904) as a time_t, and back. */
long long __mac_date_to_time(unsigned long date);
unsigned long __mac_time_to_date(long long t);

/* Console output (stdout and stderr). */
void __mac_console_write(const void *buf, size_t n);
/* The host agent (hostcon.c): a computer on the serial port as the console. */
void __mac_host_attach(void);
int __mac_host_write(int fd, const void *buf, size_t n);
int __mac_host_read(void *buf, size_t n, long *count);
void __mac_host_exit(int status);
void __mac_console_close(void);

/* Console input (stdin): up to n bytes, 0 at end of file, or -1. */
long __mac_console_read(void *buf, size_t n);

/* A descriptor that is not a file: a pipe or a socket. The functions
   get the object that __mac_fd_new was given. read and write give the
   count, or -1 with errno set; with nonblock set they give -1 with
   EAGAIN instead of waiting. ready gives the poll events (POLLIN,
   POLLOUT, POLLHUP, POLLERR) that are true now. close is called when the
   last descriptor of the object closes. */
struct __mac_fd_ops {
  long (*read)(void *obj, void *buf, size_t n, int nonblock);
  long (*write)(void *obj, const void *buf, size_t n, int nonblock);
  short (*ready)(void *obj);
  int (*close)(void *obj);
  long (*nread)(void *obj);    /* the bytes a read gives now (FIONREAD) */
  unsigned mode;               /* S_IFIFO or S_IFSOCK, for fstat */
  /* PowerPC MP mode; NULL for the kinds only the main thread may touch
     (pipes, FIFOs, AF_UNIX sockets). */
  int (*direct)(void *obj);    /* 1 when an MP task may make obj's calls itself */
  /* The last descriptor of obj was closed while another thread is in one
     of its calls: make that call come back (with an error), soon. close
     comes later, when the last such call has ended. */
  void (*abort)(void *obj);
  /* Adds (on 1) or removes (on 0) a task's semaphore among those that obj
     signals when its state changes; gives 0 when there is no room (the
     waiter then polls). */
  int (*watch)(void *obj, unsigned long sem, int on);
  /* The time (__mac_microseconds) at which a task that waits for obj must
     look again although nothing signals its semaphore, or 0. May be NULL. */
  unsigned long long (*again)(void *obj);
};

/* Gives a new descriptor (3 or more) for obj, with the open() flags
   (O_RDONLY, O_WRONLY or O_RDWR, and O_NONBLOCK), or -1 with errno
   set. */
int __mac_fd_new(const struct __mac_fd_ops *ops, void *obj, int flags);
/* The same for a program that starts: the descriptor is fd, which is free. */
int __mac_fd_new_at(const struct __mac_fd_ops *ops, void *obj, int flags, int fd);

/* The object of descriptor fd when its functions are ops (NULL for
   any), or NULL with errno set: EBADF when fd is not open, ENOTSOCK
   when it has other functions. *flags gets its open() flags when flags
   is not NULL. */
void *__mac_fd_obj(int fd, const struct __mac_fd_ops *ops, int *flags);

/* The functions of descriptor fd, or NULL when it is a file, the
   console or not open. */
const struct __mac_fd_ops *__mac_fd_ops(int fd);

/* As __mac_fd_obj, and keeps the object (its descriptor may be closed
   meanwhile: the object stays until __mac_fd_put). *h gets the handle to
   give back. */
void *__mac_fd_get(int fd, const struct __mac_fd_ops *ops, int *flags, void **h);
void __mac_fd_put(void *h);
/* Keeps descriptor fd's file or object (as __mac_fd_get): *ops gets its
   functions (NULL for a file) and *obj its object. Gives the handle, or
   NULL with errno set. */
void *__mac_fd_hold(int fd, const struct __mac_fd_ops **ops, void **obj);

/* When not NULL, close calls it for each descriptor before it closes it, and
   dup2 for the one that it replaces: what knows a descriptor by its number
   (epoll.c) forgets it then. */
extern void (*__mac_fd_closed)(int fd);

/* What an MP task may do with descriptor fd itself: 1 for a file when
   tasks make File Manager calls, or an object whose direct() says so; 0
   for the console, pipes, FIFOs, AF_UNIX sockets and bad descriptors
   (route.c then routes the call to the main thread). */
int __mac_fd_direct(int fd);

/* 1 when fd is the console: 0, 1 or 2 (unless dup2 put something else
   there), or a copy of one of them. */
int __mac_fd_console(int fd);

/* The offset of file descriptor fd (FIONREAD), or -1. */
long __mac_fd_tell(int fd);

/* Opens a named pipe (unix.c). */
int __mac_fifo_open(const char *path, int flags);

/* fstat for the descriptor of a folder (at.c). */
struct stat;
int __mac_folder_stat(int fd, struct stat *st);
/* Gives a descriptor for the folder at path (at.c), for openat and the
   other calls that take a folder descriptor. flags must be O_RDONLY
   (EISDIR otherwise). Gives -1 with errno set: ENOTDIR when path is not
   a folder. */
int __mac_dir_open(const char *path, int flags);

/* Makes closedir of d close the folder descriptor fd (dir.c), for
   fdopendir. */
void __mac_dir_set_fd(DIR *d, int fd);

/* Lets the other threads and the other programs run for a moment: the
   way to wait for a pipe, a socket or a driver. */
void __mac_wait(void);

/* The descriptors that a program can have open (fd.c). */
#if defined(__powerpc__)
#define MAC_NFD 256
#else
#define MAC_NFD 64
#endif

/* pthread_kill (threadsig.c). A wait asks __mac_thread_signal: it runs the
   handlers of the signals for this thread and gives 1, with EINTR. */
int __mac_thread_signal(void);
/* Counts the handlers that have run for signals from outside the program
   (posix.c), for pause. */
extern volatile unsigned long __mac_signals;
void __mac_thread_ended(void *thread);

/* Calls fn, a function of the MPW C calling convention (68k), with
   nargs 4-byte arguments, and keeps the registers that clang keeps.
   Gives D0. In aslm.c. */
long __mac_mpw_call(const void *fn, int nargs, const long *args);

/* A stack the C library knows (stack.c): its lowest and highest address
   (the guard words are at lo), and whether it was painted. */
struct __mac_stack {
  char *lo;
  char *hi;
  int painted;
  unsigned long thread; /* the Thread Manager's ID of the thread that runs on it; 0: none known */
};

/* The current thread's stack, or NULL when it is not known. thread.c keeps
   it across thread switches. */
extern struct __mac_stack *__mac_stack_current;

/* Sizes the main thread's stack, grows the heap, makes master pointers;
   the first thing __crt_main does. */
void __mac_stack_init(void);

/* Makes s the current stack: a new thread's (the Thread Manager's thread
   id), with free_bytes free below the stack pointer
   (ThreadCurrentStackSpace). */
void __mac_stack_thread_start(struct __mac_stack *s, unsigned long id, unsigned long free_bytes);

#endif
