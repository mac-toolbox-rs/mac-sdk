# POSIX functions

The C library has POSIX functions for programs that come from Unix,
such as the portable layer of MFC. Some functions work as on Unix. The
others fail with the usual error, because the classic Mac OS does not
have the function. A program can find the failure and continue.

## The Unix root

A Mac can have one folder with `usr`, `etc`, `home`, `tmp` and `var` in it, for the programs that expect those paths. The
library then puts these folders into `/`, beside the volumes:

| Path | Item |
|---|---|
| `/usr`, `/etc`, `/home`, `/tmp`, `/var` | the folder of that name in the Unix root |
| `/bin` | `usr:bin` in the Unix root |
| `/Volumes` | the volumes alone; a volume called `usr` is only there |
| `/Disk/...` | a volume, as without a Unix root |
| `/home/NAME` | for each user of Multiple Users who has logged in at the Mac before: the folder `Unix` in the user's Documents folder (`Users:NAME:Documents`), since a limited user may write nowhere else that lasts. The home of the owner of the Mac is a plain folder `home:NAME` |
| `/tmp` | while a limited user of Multiple Users is logged in: the system's folder `Temporary Items` |

- **Where it is:** the alias `Unix Root` in the system's Preferences folder leads to it, so that it can be moved or renamed; a program
  that runs then still has the old place. The environment variable `UNIX_ROOT` (the folder's path) goes before the alias, and an
  empty one means no root. A program looks once, at its first path, or before its first thread; `__mac_root_again()` makes it
  look again.
- **Without one** nothing changes: `/` has the volumes.
- `getcwd` and `realpath` give an item one path: `/usr/bin`, also for `/bin` and for `/Disk/Unix/usr/bin`.
- `getpwuid` gives who uses the Mac now, with the home and `/usr/bin/bash` as the shell. Without a root the home is `/`. The owner's
  name is the first one in `/etc/passwd` (up to 31 characters before a `:`), and `mac` without that file. Another user has the name of
  their account in small letters without spaces and accents (`boblee` for "Bob Lee"), with a 2 behind it if that is the owner's name or
  another user's. In a program with the owner's name in `LOGNAME` it gives the owner, whoever is logged in: a server that started with
  the Mac sets it, for its sessions. `getpwnam` knows them all, and `mac_user_account` (`macspawn.h`) the account's own name. Everybody is user 0.
- **Text files** that programs make belong to SimpleText (`ttxt`), or to the application whose creator (four letters) is in the
  environment variable `MAC_CREATOR`. A program can also set `_fcreator` itself.

### Users

A server that runs for the owner can start programs for another user of Multiple Users, while the owner or nobody is logged in:
`mac_spawn_user("ann")` (`macspawn.h`), then `posix_spawn`. Such a program, and all that it starts, has that user's name and home, and
the library keeps it apart:

| | |
|---|---|
| Reads | everything except the homes and the `Users` folders of others, and the system's Preferences folder |
| Writes | the user's own folder, `/tmp` and Shared Documents |
| Runs | programs from these places and from the Unix root |
| Signals | only programs of the same user |

What is refused fails with `EACCES`, and signals, `mac_open` and `mac_spawn_user` with `EPERM`. Who a program runs for is in the system
heap, not in its environment. This is a rule of the library and not of the Mac, whose memory and File Manager are open to every program:
it stops mistakes, but not a program that calls the Toolbox itself to get around it. Paths outside the user's
own folder, `/tmp`, `/usr` and `/etc` cost one or two calls more in such a program, and nothing in others.

While a **limited** user is logged in, Mac OS itself lets no program write outside that user's folders, whoever it runs for.

While Multiple Users is on, the main thread makes the file calls of a preemptive `main` and of threads (`mp.c`). Mac OS 9 patches the
File Manager then, and a call that the system makes for a task can hang the whole Mac.

That patch also makes each call of the File Manager slow, for every program on the Mac: `PBGetCatInfoSync` took 0.1 ms without Multiple Users,
0.5 to 0.9 ms with the owner at the Mac and 1.5 to 2.3 ms with a normal user there (QEMU, Mac OS 9.2.1). So `users.c` decides about most paths of a
session without a call.

The same is done while **virtual memory** is on. A call that the system makes for a task of a big program can hang the
whole Mac then as well: `cargo` did it at its first `open` after the Mac started (Mac OS 9.2.1 in QEMU). `mp.c` has the details.

`tests/root.c` tests this. The code is `runtime/libc/root.c` and `users.c`, and `convert` in `path.c`.

## File names

File names and paths are UTF-8 for the program: in every call that takes
a path, and from `readdir`, `getcwd`, `realpath` and `argv[0]`.
`posix_spawn` finds a program by such a path and gives the arguments on
unchanged. The File Manager's names are MacRoman, and those of an HFS
Plus volume Unicode; the library converts at its calls
(`runtime/libc/roman.c`).

- **MacRoman still works.** A byte that is no part of a UTF-8 character
  counts as MacRoman, so `"QuickDraw\xAA 3D"` and `"QuickDraw™ 3D"` are
  the same file. Two or more MacRoman characters that happen to be one
  of UTF-8 (`√©` is the bytes of `é`) are read as UTF-8.
- **Accents.** `é` is taken as one character or as `e` and an accent (as
  an HFS Plus volume keeps it). It is given as one character when
  MacRoman has it, else as it is on the disk.
- **Length.** A name has at most 31 characters, not bytes, or 255 with
  long names (below). A name that is more than 255 bytes in UTF-8 is
  listed under the File Manager's alias for it, such as `name#1A2B`,
  which also opens it.
- **A character that MacRoman lacks** (`日本`, `ż`): with the long-name
  calls of Mac OS 9 (PowerPC), and on a volume that keeps Unicode names
  (HFS Plus), such a name works like any other. Programs that use only
  the older calls see its alias. On an older System, on 68k and on other
  volumes no item can have the name: finding one fails with `ENOENT`,
  and making one, also with `rename`, with `EILSEQ`.
- **Long names with such a character** are refused with `ENAMETOOLONG`
  when Mac OS 9 has no alias for them that works. The alias has 31
  characters with the item's number in hexadecimal, and what MacRoman
  lacks may not be in a part that has to be cut. So a name of `日本` has
  room for 22 to 27 characters, the less the more items were ever made
  on the disk, 25 or 26 on most; Hangul, voiced kana and letters with
  marks count for two or three. With an extension of one to five ASCII
  characters (`.txt`) there is no such limit. An item with a refused
  name from another system, such as Mac OS X, is listed, but opening,
  removing or renaming it fails.
- **Toolbox calls** take MacRoman. `mac_pascal_path` (`<macfile.h>`)
  makes a Pascal string of a path for `FSMakeFSSpec(0, 0, ...)`.
- A name in another script of the Mac, such as MacJapanese, is read as
  if it were MacRoman. It is not shown well, but it opens.

`tests/libc.c` and `tests/longname.c` check this.

## Functions that work

| Functions | Behavior |
| --- | --- |
| `dup`, `dup2`, `fcntl` | Two descriptors share one open file and its mark. The file closes when its last descriptor closes. `dup2` also changes descriptors 0, 1 and 2: see [Standard input and output](#standard-input-and-output). `fcntl` does `F_DUPFD`, `F_GETFD`, `F_SETFD`, `F_GETFL` and `F_SETFL` (`O_APPEND`, `O_NONBLOCK`). With `<macfile.h>`, `F_GETPATH` gives the full path of an open file or folder, as in Mac OS X. |
| `open` | A file can be open for writing more than once, as on Unix (`fsRdWrShPerm`). The file of an application that runs now cannot be opened for writing (`ETXTBSY`, PowerPC): rename it first, which works. A path that ends in `/..namedfork/rsrc` opens the resource fork of the file, as on Mac OS X. `/..namedfork/data` opens the data fork. A folder gives a folder descriptor (`O_RDONLY` only, else `EISDIR`). `O_DIRECTORY` opens only a folder (`ENOTDIR` for a file). |
| `mac_pascal_path` | In `macfile.h`: the path for a Toolbox call. See [File names](#file-names). |
| `mac_get_finder_info`, `mac_set_finder_info` | In `macfile.h`: the 16 bytes that the Finder keeps for a file (`FInfo`: the type, the creator, the flags). A copy of an application needs them and the resource fork. |
| `openat`, `unlinkat`, `fstatat`, `fchmodat`, `mkdirat`, `renameat`, `readlinkat`, `fchdir` | See [Folder descriptors](#folder-descriptors). |
| `opendir` | The items of `/` are the volumes. |
| `fdopendir` | It lists the folder of a folder descriptor. `closedir` closes the descriptor. Each listing starts at the first item, and `lseek(fd, 0, SEEK_SET)` succeeds, as programs do it before a second listing. |
| `truncate` | It sets the length of a file (`open`, then `ftruncate`). A named pipe gives `EINVAL`. |
| `utimes` | It sets the modification date, in seconds. The Mac keeps no access date. |
| `statvfs`, `fstatvfs` | They give the size and the free space of the volume (`PBHGetVInfo`). The block size is the allocation block size of the volume. `fstatvfs` of a pipe, a socket or the console fails with `EINVAL`. |
| `pread`, `pwrite` | They read and write at an offset. The mark does not change. |
| `fsync` | It writes the buffers of the file to the disk (`PBFlushFile`). |
| `access` | It tells if the item exists. `W_OK` fails with `EACCES` for a locked file. |
| `chmod` | It locks a file when the mode has no write permission, and unlocks it otherwise. With an execute permission it marks a file that is no program as one to run (a Finder flag), and `stat` shows it. So does `open` for a new file. |
| `futimens` | It sets the modification date of an open file. `UTIME_NOW` and `UTIME_OMIT` work. |
| `chdir` | It sets the current folder (`PBHSetVol`). `/`, the list of the volumes, can be the current folder too: relative paths then start with the name of a volume. The File Manager has no such folder, so its default folder stays. `..` of a volume is `/`. |
| `realpath` | It gives the absolute POSIX path, without `.`, `..` and symbolic links. The item must exist. |
| `symlink`, `symlinkat`, `readlink`, `readlinkat` | See [Symbolic links](#symbolic-links). |
| `link` | There are no hard links: it fails with `ENOTSUP`. |
| `mmap`, `munmap`, `msync`, `mprotect` | See [Memory mappings](#memory-mappings). |
| `shm_open`, `shm_unlink` | A shared memory object is a file in the Temporary Items folder (in the current folder before System 7). |
| `poll`, `select` | Files and the console are always ready. Pipes and sockets are ready when they have data or space. When no descriptor is ready, it waits for the time-out. Other threads and other programs run while it waits. |
| `pipe`, `pipe2` | A pipe, also between programs (see [Starting programs](#starting-programs)), with a buffer of 64 KB on PowerPC and of 4096 bytes on 68k. See [Networking and pipes](network.md). |
| `posix_spawn`, `posix_spawnp`, `waitpid`, `kill`, `execve` | See [Starting programs](#starting-programs). On 68k from System 7. |
| `fork`, `vfork` | Limited. See [fork](#fork). |
| `getpagesize`, `getrlimit`, `setrlimit` | 4096; the number of descriptors (256 on PowerPC, 64 on 68k), and no other limit. No limit can be changed (`EPERM`). |
| `readv`, `writev`, `preadv`, `pwritev` | They read and write each buffer in sequence. |
| `epoll_create1`, `epoll_ctl`, `epoll_wait`, `epoll_pwait`, `eventfd` | See [Event loops](#event-loops). |
| `getifaddrs`, `if_nametoindex`, `if_indextoname` | `lo0`, and `en0` when TCP/IP is on and has an address. |
| `sem_init`, `sem_wait`, `sem_post`, ... | Semaphores for the threads of one program (`semaphore.h`). `sem_open` is not available. |
| `pthread_sigmask` | The same as `sigprocmask`: the program has one mask for all its threads. |
| `ioctl` | `FIONREAD` gives the number of bytes after the mark of a file, or the bytes that a pipe or socket can read now. `FIONBIO` sets `O_NONBLOCK`. `SIOCATMARK` gives 0. Other requests fail with `ENOTTY`. |
| `uname`, `gethostname` | `MacOS`, `Macintosh`, the System version from Gestalt (`0.0.0` where there is no Gestalt, see [Old Systems](#old-systems)), and `m68k` or `powerpc`. |
| `getuid`, `geteuid`, `getgid`, `getegid` | 0. |
| `setuid`, `seteuid`, `setgid`, `setegid`, `setgroups`, `initgroups` | Succeed for 0, and fail with `EPERM` for another user or group. |
| `getpriority`, `setpriority` | The number that the program gives itself is kept, but changes nothing. |
| `getdtablesize` | The number of descriptors that a program can have open, as `sysconf(_SC_OPEN_MAX)`. |
| `faccessat`, `linkat`, `utimensat` | As `access`, `link` and `futimens`, relative to a folder descriptor. |
| `fdatasync` | As `fsync`. |
| `getppid` | The program that started this one with `posix_spawn`, or else 1. |
| `getpgrp`, `getpgid` | The program itself: each is the only one of its process group. |
| `chown`, `fchown`, `lchown` | They succeed when the item exists: there is one user. |
| `fchmod` | The same as `chmod`, for an open file. |
| `getgroups` | No other groups (0). |
| `umask` | It keeps the mask and gives the last one (`022` at the start). A file on the Mac has no permission bits, so the mask changes nothing. |
| `getsid` | The program is the only process of its session. |
| `getrusage` | The user time is the time of `CLOCK_MONOTONIC`, because Mac OS does not count the processor time of a program. All other values are 0. |
| `alarm` | It sends no signal and gives 0. |
| `pause` | It ends with `EINTR` when a handler has run for a signal from another program or for the end of a child (`SIGCHLD`). Other threads continue to run. |
| `sysconf` | The processors: the number Multiprocessing Services schedules with preemptive threads (PowerPC MP mode), else one (`_SC_NPROCESSORS_ONLN` is 84, as on Linux). `_SC_OPEN_MAX`: 256 descriptors (PowerPC) or 64 (68k). |
| `flock`, `fcntl` with `F_SETLK`, `F_SETLKW`, `F_GETLK` | Locks between programs, and with `flock` also in one program. See [File locks](#file-locks). |
| `unlink` | `EISDIR` for a folder, also an empty one, as on Linux. A file that this program alone has open goes to the Temporary Items folder, and is deleted when it is closed (PowerPC). `EBUSY` when another program has it open, and on 68k when any has. |
| `pthread_kill` | See [Threads](threads.md#functions). |
| `socketpair` | Only `AF_UNIX` with `SOCK_STREAM`. A program that `posix_spawn` starts can have either end: as its descriptor 0, 1 or 2 it is a pipe (0 to read, 1 and 2 to write), as a higher one it is a socket in both directions. After that, `shutdown` is for this program's copy of the end only. |
| `sigaction` | It uses `signal`. Only `sa_handler` is used. |
| `malloc_usable_size` | The size of the block. |
| `mkdtemp` | It makes a new folder with a name from the template. The last six characters of the template must be `XXXXXX`. |
| `dlopen`, `dlsym`, `dlclose`, `dlerror`, `dladdr` | `dlopen(NULL)` gives a handle for the program, in which `dlsym` finds only what a program linked with `--plugin-host` exports. A name without a slash that is no file, such as `InterfaceLib`, opens that shared library of the system (PowerPC). A plug-in that is open already is not loaded again, and the last `dlclose` removes it. `dlopen` calls the plug-in's function `__mac_plugin_start`, if it exports one, before all others: it can run the constructors of C++ objects. On PowerPC, `dlopen` prepares a plug-in that `pef-ld --shared` linked, with the Code Fragment Manager. To share its C library with the plug-in, link the program with `pef-ld --plugin-host tools/link/plugin-host.json`, and the plug-in with `--imports tools/link/plugin-host.json`. On 68k, all other `dlopen` calls fail. |
| `clock_gettime`, `clock_getres` | `CLOCK_MONOTONIC` and `CLOCK_REALTIME`. See [Clocks](#clocks). |
| `getentropy` | It gives up to 256 random bytes. See [Random bytes](#random-bytes). |

## Functions that fail

| Functions | Error |
| --- | --- |
| `tcgetattr`, `tcsetattr`, `tcgetwinsize`, `tcsetwinsize`, `tcdrain`, `tcflush` | `ENOTTY`, but for a terminal of `openpty` (see [Terminals](#terminals)) |
| `tcflow`, `tcsendbreak`, `tcgetpgrp`, `tcsetpgrp`, `tcgetsid` | `ENOTTY` |
| `ttyname`, `ttyname_r` | `ENODEV` for the console, which has no path, and `ENOTTY` for the other descriptors |
| `chroot` | `ENOSYS` |
| `sigaltstack` | `ENOSYS` |
| `setsid` | `EPERM` (the program is the leader of its session) |

`cfmakeraw` and the `cfget*speed` and `cfset*speed` functions change
only the `struct termios`.

## rename

Mac OS has no call that puts a file in the place of another one in one
step. `rename` onto an existing file (or of a folder onto an empty
folder) thus:

1. gives the old item at the new path a free name in its folder
   (`~rename0`, `~rename1`, ...);
2. renames the item, and moves it if the folders are not the same;
3. deletes the old item.

When a step fails, `rename` undoes the steps before it. Then it gives
the error, and both items are where they were. If the program or the Mac
stops between two steps, both items are still on the disk, and one of
them can have the free name. The same occurs if a Toolbox call (such as
`FSpCreate`) of another thread makes an item at the new path between two
steps; the calls of the C library wait for the `rename`.

- `rename` of a missing file fails with `ENOENT` and changes nothing.
- `rename` of an item to its own path changes nothing. If only the letter
  case of the name is not the same, the name gets the new letter case.
- An open file cannot be replaced (`EBUSY`), nor a locked one (`EACCES`).
- `rename` to another volume fails with `EXDEV`.
- A file onto a folder gives `EISDIR`, a folder onto a file `ENOTDIR`, a
  folder onto a folder with items `ENOTEMPTY`, and a folder into itself
  `EINVAL`.

`tests/rename.c` checks this, also with an error at each step.

## Standard input and output

Descriptors 0, 1 and 2 are the console when the program starts. `dup2`
puts a file, a pipe or a socket in the place of one of them, and `read`,
`write`, `printf` and the others then use that. `dup` of 0, 1 or 2 gives a
copy of the console descriptor, and `dup2` of the copy puts the console
back:

```c
int saved = dup(1);
int fd = open("out.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
fflush(stdout);
dup2(fd, 1);
close(fd);
run();                  /* its printf goes to out.txt */
fflush(stdout);
dup2(saved, 1);
close(saved);
```

A shell does this for a command that runs in its own process. A program
that it starts gets its descriptors from `posix_spawn` (below).

- `isatty` is 1 for the console and its copies, and 0 for a descriptor
  that `dup2` changed.
- `close` of 0, 1 or 2 does not leave it without a use, as on Unix: the
  descriptor is the console again. `open` never gives 0, 1 or 2.
- The change is for the full program. All threads use the same
  descriptors.

## File locks

Mac OS has no locks that programs ask each other about. The library keeps
them in a table in the system heap (`filelock.c`, PowerPC), so programs that
use this library see each other's locks. They are advisory, as on Unix: a
`read` or a `write` does not look at them.

- A `flock` belongs to the open file. `dup` and `posix_spawn` share it. It
  goes when the last descriptor is closed.
- An `fcntl` lock belongs to the program, and goes when the program closes
  any descriptor of the file. The two kinds do not see each other.
- The locks of a program that ended without the library's exit (a crash) are
  taken away when they stop another program.
- `ENOLCK`: the table is full (256 locks).
- On 68k they need System 7, as starting programs does. A 68k program and a
  PowerPC program on one Mac do not see each other's locks.

## Starting programs

`posix_spawn` starts an application, and `waitpid` waits for its end (PowerPC
with System 7.5 or later, 68k with System 7 or later):

```c
char *argv[] = {"sort", "-r", NULL};
posix_spawn_file_actions_t acts;
posix_spawn_file_actions_init(&acts);
posix_spawn_file_actions_addopen(&acts, 0, "words.txt", O_RDONLY, 0);
pid_t pid;
int status, error = posix_spawn(&pid, "/Work/bin/sort", &acts, NULL, argv, environ);
if (!error)
  waitpid(pid, &status, 0);
```

A program with this C library (also a Rust program with `std`) needs no
change to be started so. Its parent gives it:

- the arguments and the environment;
- the current folder (`posix_spawn_file_actions_addchdir`);
- the descriptors below 32 that are not `O_CLOEXEC`, after the file
  actions. A file has one position for all the programs that share it.
  A pipe is in memory that the programs share. The console is the
  parent's: what the child writes shows there, and it reads the lines
  typed there. Sockets, folders and memory files are not given;
- a request to quit (the Finder sends it to each program when the Mac
  shuts down) ends a tool, and a program in the console window, as
  `SIGTERM` does, at its next wait in the library.
- signals: `kill` of a child, and Command-period in the parent's console
  window (`SIGINT`), which the programs that the child started get too.
  A program acts on one when it calls the library.

The parent gets `SIGCHLD` when a child has ended and `waitpid` gives it, also
after `fork`. It runs a handler only, at the next wait in the library (while
`main` runs in an MP task: soon). The wait itself goes on and does not fail with
`EINTR`; only `pause` ends. A handler that writes to a pipe wakes `poll` and
`select`. With `SIG_IGN` a child still has to be waited for.

Its exit status is `waitpid`'s. A program without this library runs as if
the Finder had started it, and its status is 0. A tool (background only) that
ends before it has taken its arguments could not start, or died at its start:
its status is that of `SIGKILL`, as for one that dies later. A program with no
memory for its arguments ends with 127.

Each program is an application with memory of its own, which Mac OS takes
back in one piece when the program ends: the free memory after many
programs is as it was before the first one. `ENOMEM` means that there is
not enough of it for the program's partition (`--size`).

- **Tools.** Link a command-line program with
  `macapp.py --background-only`: it has no menu bar and does not come to
  the front. `mac_is_tool` tells such a program from others.
- **Multitasking.** Mac OS gives the processor from one application to
  another only when that one asks for events, and the library does that
  in its waits and in `read` and `write`. A program that computes for long
  keeps the others waiting, unless its `main` runs in a preemptive task of
  Multiprocessing Services: the other programs then go on beside it, and a
  signal ends it at once. The source does not change, but `main` may not
  call the Toolbox.
  - `pef-ld` asks for this when the program's own code calls no Toolbox
    function (the C and C++ libraries' calls do not count: the main thread
    makes them, and neither do MathLib's and MPLibrary's). A program that
    uses `dlopen` counts as one that calls the Toolbox: the linker cannot
    see what a library calls. `--main-task` is for a program that has the
    main thread make its Toolbox calls (`__mac_blue_call`), or whose
    libraries make none.
    So does a program that uses both `longjmp` and `signal` or
    `sigaction`: the main thread runs the signal handlers, and a handler
    that jumps back into `main` can do so only if `main` runs there too.
    `--verbose` names the calls that keep `main` on the main thread.
  - The task's stack is as big as the main thread's (`--stack`), so the
    program needs that much memory more. Without it `main` runs on the
    main thread, as it does before Mac OS 8.6.
  - `macapp.py --main-task` (`libmactask.a`) is the same for one program,
    with a stack of 1 MB. `macapp.py`'s own linker does not decide by
    itself.
- **Scripts.** A text file that begins with `#!PROGRAM WORDS` starts that
  program, as on Unix: with the words as one argument, the script's path
  and its arguments. The line may end with CR. `#!/usr/bin/env NAME` starts
  `NAME` from `PATH`. A script runs also without `chmod +x`, which many
  ways to copy a file lose. Other text files give `ENOEXEC`.
- **The same program twice.** Mac OS runs an application file only once.
  A tool that runs already is started from a copy of its file, in the
  Temporary Items folder. Other programs run while it is copied. An
  application with windows gives `EBUSY`,
  unless this program said with `mac_spawn_copies` that what it starts
  are tools.
- **A large program that starts itself** (PowerPC, linked with
  `--segment-size`): `tools/link/shared-segments.py PROGRAM.bin` marks the
  program so that its copy leaves out the code segments and loads them from
  the original, which must stay where it is meanwhile. Of a program of 157 MB
  the copy has 19 MB.
- **`<macspawn.h>`** has what a shell needs beside this: `mac_spawn_kind`
  (does this child have the library?), `mac_spawn_forget` (let it run on),
  `mac_open` (open documents, or bring a program to the front),
  `mac_spawn_copies` (above) and `mac_cancel_io` (end a tool that runs as
  a call, in a `SIGINT` handler).
- Mac OS closes the files that a program opened when it ends. So a child
  that runs on after its parent (`mac_spawn_forget`) must open its own.
- `execve` starts the program, waits for it and exits with its status.
- **On 68k** there are no preemptive tasks: a program that computes holds the
  Mac until it calls the library. The programs share their pipes and tables
  through the same block of system memory as on PowerPC, but a 68k program and
  a PowerPC program on one Mac do not share pipes.
- **On 68k a program that waits gives memory back.** While it waits for a
  child, its code segments that are not in use are freed (see
  [Segments](segments.md)), and a second copy of a program that runs already
  uses the segments of the first.
- `fork` is limited: see below.

`tests/spawn.c` checks this. The simulators do not start programs: run it
in Mac OS.


### fork

A child cannot have a copy of the memory at the same addresses, because all
programs share one address space. `fork` (and `vfork`, the same) covers the
usual use: `fork`, then `dup2`, `close`, `chdir`, `signal` or `setenv`, then an
`exec` function or `_exit`.

- The child is the calling thread itself, and the parent waits until the
  child calls `exec`, `_exit` or `exit`. Then `fork` returns in the parent.
- The parent gets back its registers and its whole stack, its descriptors,
  its current folder, its signal handlers and its environment.
- What the child changes in other variables and in the heap stays changed.
- A child that does not call `exec` cannot run beside its parent. A write to a
  pipe that only the parent reads fails with `EDEADLK` when the pipe is full
  (64 KB).
- In a program with other threads it fails with `EAGAIN`.
- `exit` in a child flushes the files and runs no `atexit` function.

New code should call `posix_spawn`, which has none of these limits.
## Terminals

On PowerPC (System 7.5 or later) `openpty` (`<pty.h>`) makes a terminal
for the programs that a program starts, as an SSH server or a terminal
window needs:

```c
int master, slave;
openpty(&master, &slave, NULL, NULL, &(struct winsize){24, 80});
posix_spawn_file_actions_adddup2(&acts, slave, 0);      /* and 1 and 2 */
posix_spawn_file_actions_addclose(&acts, master);
posix_spawn(&pid, "/Work/brush", &acts, NULL, argv, environ);
close(slave);
```

What the program writes to `master` is typed on the terminal, and what
the programs on it write is read there. `poll` and `O_NONBLOCK` work on
it. At the end of the last program on the terminal `poll` gives
`POLLHUP`, and a read gives 0. When `master` closes, they get `SIGHUP`.

- For the programs on it `isatty` is 1, `tcgetattr` and `tcsetattr` work,
  and `TIOCGWINSZ` gives the size. It starts in line mode with echo:
  Delete, Control-U and Control-W edit the line, Control-D ends the
  input, and Control-C and Control-\ give `SIGINT` and `SIGQUIT` to all
  the programs on it. `cfmakeraw` gives each key at once. The flags
  `ICANON`, `ISIG`, `ECHO`, `ECHOE`, `ECHONL`, `IEXTEN`, `NOFLSH`,
  `ICRNL`, `INLCR`, `IGNCR`, `OPOST` and `ONLCR` have an effect, and
  `VMIN` when it is 0 (with `VTIME`).
- In line mode each read gets one line, when it asks for it. What was
  typed ahead stays for the program that reads next.
- The program with `master` does this work in its `read`, `write` and
  `poll` of it. So it must not stop making them while programs run there.
- A new size (`TIOCSWINSZ` on `master`) gives the programs on the terminal
  `SIGWINCH`. After its handler, a read of the terminal and `poll` end with
  `EINTR`, so that a full-screen program can draw anew at once.
- There is no job control (Control-Z does nothing), and no path for a
  terminal: `ttyname` gives `ENODEV`.
- The Mac can have 8 consoles and terminals at the same time.

`tests/pty.c` checks this.

## Folder descriptors

`open` of a folder gives a folder descriptor. The descriptor keeps the
full POSIX path of the folder (`/Volume/Folder`). Thus it stays correct
after `chdir`.

- `openat`, `unlinkat`, `fstatat`, `fchmodat`, `mkdirat`, `renameat` and
  `readlinkat` put the path of the folder before a relative name. Then
  they do the same as `open`, `unlink` (or `rmdir` with
  `AT_REMOVEDIR`), `stat`, `chmod`, `mkdir`, `rename` and `readlink`.
- `fchdir` makes the folder the current folder.
- `AT_FDCWD` is the current folder. A name that starts with `/` is a full
  path, and the descriptor is not used.
- A descriptor of a file, a pipe or a socket gives `ENOTDIR`.
- `read` and `write` of a folder descriptor fail with `EISDIR`.

The File Manager lists a folder by index. When a program removes or
renames an item, the next item gets its index. Thus the first `readdir`
of a listing reads the names of all the items into memory, and the later
ones give them from there. A program can remove each item while it lists
the folder, as `std::filesystem::remove_all` does. `rewinddir` reads the
folder again.

## Symbolic links

The File Manager has no symbolic links. The library (`runtime/libc/link.c`)
keeps one as Mac OS X does on HFS and HFS Plus disks: a file of type `slnk` and
creator `rhap`, with the path that it names in the data fork. All functions
with a path follow it, in each part of the path. `lstat`, `readlink`, `unlink`,
`rename`, `rmdir`, and the functions with `AT_SYMLINK_NOFOLLOW` or `O_NOFOLLOW`,
work on the link itself. `readdir` gives `DT_LNK`.

- What a link names need not exist, and is found from the link's folder.
- An alias of the Finder is not a symbolic link: it is a file, as before.
- The Finder, and programs without this library, see a small file. A program
  that was built with an older version of the library does too.
- A path without a link needs one more call of the File Manager in some functions,
  and a path where nothing is needs two more.
- The File Manager itself goes up from a name before `..`, but a link before
  `..` is followed first, as POSIX says.

`tests/links.c` checks this.

## Long file names

A name in a path can have up to 255 characters on Mac OS 9 and on other
Systems with the HFS Plus calls of the File Manager, on an HFS Plus
volume (PowerPC programs). The older calls stop at 31 characters. For a
longer name, the library (`runtime/libc/longname.c`) finds the item with
the Unicode calls and gives the older calls the short name that the
System makes for it (such as `librustc_std_workspace#C0C.rlib`). The
program sees the full name, also from `readdir`, `getcwd` and
`realpath`.

- The program does not need these calls to start. They are weak imports,
  and the library asks Gestalt for them. Without them, a name of more
  than 31 characters fails as before.
- A name with a character that MacRoman lacks goes the same way, also a
  short one. See [File names](#file-names).
- A 68k program has long names on every HFS volume. The library makes the
  short name itself (the first 22 characters, `#`, and 8 characters made
  from the whole name) and keeps the whole names in an invisible file in
  the same folder, `~Long File Names`. When another name has the same
  short name already, the item gets the next one. An item that the Finder
  moved to another folder is found by its long name there, and is in that
  folder's list from then on.
  A character of the short name that is not ASCII is an `_` there; the list
  has the name in UTF-8.
- The full Mac path, with the short names in it, can have 255 characters.
- `rename` with a long name takes the steps above, but the item can have
  a free short name (`~rename00`, ...) between two steps.

`tests/longname.c` checks this.

## Calls from preemptive threads

With preemptive threads (PowerPC MP mode, see [Threads](threads.md)) a
thread is an MP task, which may not call the Toolbox or the Memory
Manager. The functions above work the same from any thread:

- A thread makes its own file calls (`open` of a file, `read`, `write`,
  `lseek`, `pread`, `pwrite`, `fsync`, `close`, `stat`, `fstat`,
  `unlink`, `rename`, `mkdir`, `rmdir`, the directory calls, `getcwd`,
  `realpath`, `access`, `chmod`, `fchmod`, `chown`, `fchown`, `flock`,
  `futimens`, `mkdtemp`, `openat`, `unlinkat`, `fchmodat`, `mkdirat`, `renameat`,
  `readlinkat`, `fdopendir`, `truncate`, `utimes`, `statvfs`, `fstatvfs`, `fcntl` on such a descriptor or on a
  folder descriptor, and the others on
  paths and file descriptors) where Gestalt says that the File Manager
  is MP-safe (Mac OS 9). The C library copies each call's parameter
  block and names into memory of the thread's own, because the system
  reads them again after the call has returned. The system runs these
  calls on the main thread's processor time, so the threads pace them
  to leave the main thread its share (see
  [Threads](threads.md#preemptive-threads-powerpc)).
- Between threads, a folder listing and a change of the folder tree do
  not mix: `readdir` reads its folder while no thread creates, deletes
  or renames anything (a create, `unlink`, `rename`, `mkdir` or `rmdir`
  waits for the listing, and a listing for the changes in progress;
  they take turns), so it gives each item once. `rename` onto an
  existing file takes more than one step (see [rename](#rename)). In
  MP mode renames are made one at a time. A call that makes an item
  (`open` with `O_CREAT`, `mkdir`, `mkfifo`) waits until no rename is in
  progress. An `open`, `stat`, `access`, `unlink`, `rmdir`, `chmod` or
  `utime` that finds no item while a rename was in progress looks again
  after it. So other threads never find the path missing.
  `tests/renamethread.c` checks this.
- A thread makes its own `AF_INET` socket calls where the Device
  Manager and deferred tasks are MP-safe (Mac OS 9), and its own `poll`
  and `select` when every descriptor is a file or such a socket.
- The main thread makes the other calls for the thread, at its next wait
  in the library or in `WaitNextEvent` or `GetNextEvent`: `posix_spawn`,
  `waitpid`, `kill`, `chdir` and
  `fchdir` (they set the program's current folder), `fcntl` on a descriptor the
  thread may not use itself, `dup2`, `ioctl`, pipes,
  FIFOs and `AF_UNIX` sockets (not those of `socketpair`), `mmap` and the other mapping calls,
  `shm_open`, `uname`, `gethostname`, the console, the resolver
  (`getaddrinfo`, `gethostbyname`), `exit`, and every file call where
  the File Manager is not MP-safe. A call that may wait (a pipe, a socket, the console)
  is made by a Thread Manager thread of the main thread, so the main
  thread goes on.
- Standard File, the Resource Manager, the Alias Manager and the other
  Toolbox calls are not MP-safe: call them on the main thread.

## Old Systems

The library is meant to start on every System that a program can start
on. It has been run on System 2.0 with the 64K ROM (a Mac 512K), on
System 3.0 and System 6.0.8 with the 128K ROM (a Mac Plus), on Mac OS
7.6.1 (a Quadra 800) and on Mac OS 9.2.1. The other Systems are not
tested.

- Gestalt is a trap from System 6.0.4. Before it, a call to Gestalt is
  a system error (ID 12). The Mac layer calls it through
  `__mac_gestalt` (`runtime/libc/macos.h`), which checks the trap with
  `TrapAvailable` first and gives `gestaltUndefSelectorErr` when it is
  not there. So the threads (`sched_yield`, `nanosleep`, `usleep` and
  the functions that wait), the temporary memory of `malloc`,
  `shm_open`, `socket(AF_UNIX, ...)` and Open Transport find that
  their feature is missing and fail or fall back, and `uname` gives
  the release `0.0.0`.
- An MFS volume (a 400K disk) has no folders. `mkdir` there fails with
  `ENOTSUP`. `fstat` finds the open file by its number, because MFS
  does not give the name of an open file.
- The 64K ROM of the Mac 128K and 512K has MFS only, without the HFS
  calls (`PBGetCatInfo`, `PBGetFCBInfo`, `PBDirCreate`, ...). On it,
  `open`, `read`, `write`, `lseek`, `unlink`, `rename` in the same
  folder and `stat` of a file work (`stat` uses `GetFileInfo`). The
  functions that need a folder or an HFS call fail with `ENOSYS` or,
  for `mkdir`, `ENOTSUP`: `stat` of `.`, `fstat`, `futimens`,
  `fchmod`, `getcwd`, `opendir` and `rename` into another folder. The
  time zone is UTC there, because `ReadLocation` is not in that ROM.
- `malloc` gives blocks aligned to 8 bytes on every System (they come
  from the C library's pool, not from `NewPtr`). Every type of the 68k
  ABI has the alignment 2. `aligned_alloc`, `posix_memalign` and
  `memalign` give more.

## Clocks

The C library has a fine clock. It uses the first of these that the
Mac has:

| Clock | Step | Macs |
| --- | --- | --- |
| `UpTime` (DriverServicesLib) | 1 microsecond | PowerPC, Mac OS 7.5.2 and later (PCI Power Macs). |
| `Microseconds` | 1 microsecond | 68k with System 7 and later, all PowerPC Macs. |
| `TickCount` | 1/60 second | 68k with System 6. |

The C library looks for DriverServicesLib with `GetSharedLibrary`. It
does not import the library. Thus the program also starts on a Mac
without the library.

- `CLOCK_MONOTONIC` is the fine clock: the time since the Mac started.
  It never goes back. `std::chrono::steady_clock` uses it.
- `CLOCK_REALTIME`, `gettimeofday` and `time` are the Mac's clock
  (`GetDateTime`) in UTC. The fine clock gives the fractions of a
  second.
- `clock_getres` gives 1 microsecond, or 1/60 second on System 6.
- `nanosleep`, `usleep` and `sleep` wait on the fine clock. While they
  wait, the other threads run. A wait that is shorter than the time
  that another thread runs takes longer than its time.
- `time.h` defines `CLOCK_MONOTONIC` only with `_GNU_SOURCE`. Without
  it, define `CLOCK_MONOTONIC` as 4.

## Random bytes

`getentropy` fills a buffer with random bytes. picolibc's `arc4random`
and libstdc++'s `std::random_device` use it. libc++'s
`std::random_device` uses `arc4random`.

The classic Mac OS has no random device. Thus `getentropy` collects
samples and mixes them into a pool of 32 bytes with SHA-256:

- the jitter of the fine clock against a counted loop. Interrupts (the
  vertical blanking task, sound, ADB, the disk and the network) change
  the count.
- the fine clock, the tick count and the date and time.
- the position of the mouse, the mouse button and the keyboard map.
- the addresses of the stack, the program and the heap.

Each call mixes new samples into the pool. Then it makes the output
from the pool with SHA-256, and replaces the pool. Thus the output does
not show the pool or the output of an earlier call.

- One call gives a maximum of 256 bytes. For more, `getentropy` fails
  with `EIO`.
- The first call takes more samples than the subsequent calls. On a
  68000 it takes approximately 140,000 instructions (approximately 0.2
  second on a Mac Plus). A subsequent call takes approximately 55,000.
  Use `arc4random` for many random numbers: it calls `getentropy` only
  to get a new key.
- On System 6, the fine clock is the tick count. Each jitter sample
  then waits for one tick, and the first call takes approximately 0.2
  second.
- The samples are weaker than the random device of a modern system. Do
  not use them for long-term keys. Mouse and keyboard activity before
  the call adds entropy.
- A program can define its own `getentropy`. Then the linker does not
  use the one in the C library.

## Event loops

`sys/epoll.h` and `sys/eventfd.h` have Linux's `epoll` and `eventfd`, for programs
whose event loop uses them.

- A preemptive thread that waits in `epoll_wait` sleeps. A socket or an `eventfd` that
  changes wakes it, also from another thread. Pipes and terminals wake nobody: when the
  set has one, the thread looks each 0.5 to 10 ms, as `poll` does.
- `EPOLLIN`, `EPOLLOUT`, `EPOLLERR`, `EPOLLHUP` and `EPOLLONESHOT` work as on Linux.
  `EPOLLET` works for an `eventfd`: each write gives one event. Other descriptors are
  level-triggered with it too.
- Files and folders cannot be in a set (`EPERM`), as on Linux.
- A descriptor leaves its sets when it is closed, also when a copy of it (`dup`) stays
  open. Linux keeps it until the last copy is closed.
- A set and an `eventfd` stay in the program: one that it starts cannot have them.

`tests/epoll.c` checks this.

## Memory mappings

The classic Mac OS has no memory mapping calls for a program. Thus a
mapping is a block in the heap of the application:

- An anonymous mapping (`MAP_ANONYMOUS`) is a block of zeros.
- A file mapping is a block with a copy of the bytes of the file.
  `msync` and `munmap` write the block of a `MAP_SHARED` mapping with
  `PROT_WRITE` back to the file. The file does not become longer.
- Two `MAP_SHARED` mappings of the same bytes of a file share one block.
- `MAP_FIXED` with `MAP_ANONYMOUS` in an existing mapping sets those
  bytes to zero. Other `MAP_FIXED` mappings fail with `ENOMEM`.
- `mprotect` changes nothing. The memory is always readable and
  writable.
- `munmap` of a part at the start or the end of a mapping is noted. The block is
  released when all of it was unmapped.
- `madvise` changes nothing. `MADV_DONTNEED` and `MADV_REMOVE` fail with `EINVAL`,
  because the bytes would not become zero.
- A mapping uses memory of the application partition. Give the
  application a sufficiently large partition for its mappings.

## Headers

The C library adds `dlfcn.h`, `pty.h`, `semaphore.h`, `sys/utsname.h`, `sys/uio.h`,
`sys/epoll.h`, `sys/eventfd.h`, `ifaddrs.h`, `net/if.h` and the
socket headers (`sys/socket.h`, `sys/un.h`, `netinet/in.h`,
`netinet/tcp.h`, `arpa/inet.h` and `netdb.h`). Its `sys/ioctl.h` has
`FIONREAD`, `FIONBIO`, `SIOCATMARK`, `TIOCGWINSZ` and `TIOCSWINSZ`.
picolibc does not declare
`shm_open`, `shm_unlink`, `cfmakeraw` or `_SC_NPROCESSORS_ONLN`. Declare
them in the program:

```c
int shm_open(const char *name, int flags, mode_t mode);
int shm_unlink(const char *name);
void cfmakeraw(struct termios *t);
#define _SC_NPROCESSORS_ONLN 84
```

## Tests

`tests/libc.c` checks these functions. `tests/run.sh` runs it in
`tools/sim68k.py` and `tools/simppc.py`.
