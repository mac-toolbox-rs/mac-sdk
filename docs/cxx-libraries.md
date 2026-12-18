# The C++ libraries

This file tells how the scripts build the two C++ libraries, and what
each library has. [C++](cxx.md) tells how to use them.

## libc++

### Files

`runtime/build-libcxx.sh` writes these files:

| File | Contents |
| --- | --- |
| `lib/include/c++/v1/` | the headers of libc++ |
| `lib/include/c++/v1/m68k-apple-macos/` | `__config_site` for 68k |
| `lib/include/c++/v1/powerpc-apple-macos9/` | `__config_site` for PowerPC |
| `lib/m68k/` and `lib/ppc/` | `libc++.a`, `libc++abi.a` and `libunwind.a` |

### How the library is built

`runtime/build-libcxx.sh` does these steps:

1. It runs `runtime/build-libunwind.sh`, which compiles libunwind from
   `LLVM_SRC` for each CPU.
2. For each CPU, it runs CMake on `LLVM_SRC/runtimes` with
   `LLVM_ENABLE_RUNTIMES="libcxx;libcxxabi"`, the system `Generic` and
   clang as the compiler. Ninja builds and installs the two libraries in
   its build directory.
3. It copies the headers and the libraries to `lib/`.

The library has these settings:

| Setting | Value | Why |
| --- | --- | --- |
| Exceptions, RTTI | on | All the language works. |
| Threads | on, POSIX threads | The C library has POSIX threads over the Thread Manager. |
| Monotonic clock | on | The C library has `clock_gettime(CLOCK_MONOTONIC)`. |
| Localization, wide characters, Unicode | on | `<iostream>`, `<locale>` and `std::format` work. |
| Filesystem | on | See [Filesystem](#filesystem). |
| Random device | on | `std::random_device` uses `arc4random`. |
| Time zone database | off | The classic Mac OS has no time zone database. |
| Experimental library | on | All of the C++26 library that libc++ has. |
| Demangler in `std::terminate` | off | Programs stay smaller. |
| Shared libraries | off | The SDK links only static libraries. |
| C library | picolibc | `RUNTIMES_USE_LIBC=picolibc`. |
| Unwinder | `libunwind.a` of `runtime/build-libunwind.sh` | libstdc++ uses the same unwinder. |

The C library and the compiler need these changes. The script does them,
and does not change `LLVM_SRC`:

- libc++ selects `clock_gettime` when `_POSIX_TIMERS` is defined. The C
  library has `clock_gettime`, but does not define `_POSIX_TIMERS`. The
  script compiles the sources of the library with `-D_POSIX_TIMERS=1`.
- libc++ reads `/dev/urandom` on an unknown system. The classic Mac OS
  has no `/dev/urandom`. The script compiles the sources with
  `-D_LIBCPP_USING_ARC4_RANDOM`: `std::random_device` uses `arc4random`.
- The compilers for the classic Mac OS define the macro `Macintosh`.
  `Macintosh` is also the name of an encoding in `<text_encoding>`. The
  script adds `#pragma push_macro("Macintosh")` and `#undef Macintosh`
  at the start of the installed `<text_encoding>`, and
  `#pragma pop_macro("Macintosh")` at its end. Thus a program has the
  macro also after it includes `<text_encoding>`. The program cannot
  use the name `std::text_encoding::id::Macintosh`. Use the number 2027
  (`std::text_encoding::id{2027}`).

### Filesystem

`std::filesystem` of libc++ works over the C library. It uses these
functions, which `runtime/libc/at.c` adds (see
[POSIX functions](posix.md#folder-descriptors)):

- `openat`, `unlinkat`, `fdopendir` and `fchmodat`, with folder
  descriptors.
- `truncate`, `utimes` and `statvfs`.
- `link` and `symlink`, which fail with `ENOTSUP`.

The classic Mac OS has no hard links and no symbolic links. Thus
`create_hard_link` and `create_symlink` fail with
`std::errc::not_supported`, and `is_symlink` is always false. The paths
are POSIX paths: `/Volume/Folder/File`, or a path relative to the
current folder.

## libstdc++

### Files

`runtime/build-libstdcxx.sh` writes these files:

| File | Contents |
| --- | --- |
| `lib/include/c++/15.2.0/` | the headers of libstdc++ |
| `lib/include/c++/15.2.0/m68k-apple-macos/` | the headers for 68k (`bits/c++config.h` and others) |
| `lib/include/c++/15.2.0/powerpc-apple-macos9/` | the headers for PowerPC |
| `lib/m68k/` and `lib/ppc/` | `libstdc++.a`, `libsupc++.a` and `libunwind.a` |
| `lib/share/licenses/libstdc++/` | `COPYING3` and `COPYING.RUNTIME` |

### Build the library

```sh
CLANG=path/to/clang LLVM_SRC=path/to/clang-retro/llvm \
  GCC_SRC=path/to/gcc-15.2.0 runtime/build-libstdcxx.sh
```

- `LLVM_SRC` is a checkout of clang-retro/llvm. The script reads only
  `libunwind`.
- `GCC_SRC` is an unpacked GCC 15.2.0 release. The script does not
  change it.
- `CPUS` selects the CPUs. The default is `m68k ppc`.

The script needs `make` and a POSIX shell for GCC's `configure`. It
takes about 15 minutes for each CPU on 4 processors.

To use libstdc++ when libc++ is also in `lib/`, give
`macapp.py --stdlib libstdc++`.

### How the library is built

`runtime/build-libstdcxx.sh` does these steps for each CPU:

1. It runs `runtime/build-libunwind.sh`, which compiles libunwind from
   `LLVM_SRC`.
2. It copies the parts of GCC that it uses to its build directory.
3. It applies `runtime/libstdcxx/gcc-15.2.0.patch` to the copy. The top
   of the patch file gives each change.
4. It runs the `configure` script of `libstdc++-v3` with clang as the
   compiler. GCC does not compile anything. Thus the library has the
   same ABI as the programs that clang compiles.
5. It installs the headers and the libraries in `lib/`.

GCC has no target for classic Mac OS. The script gives `configure` the
host `m68k-unknown-elf` or `powerpc-unknown-elf` with `--with-newlib`.
These are the settings for a C library without an operating system
layer. picolibc comes from newlib.

The compilers for the classic Mac OS define the macro `Macintosh`. The
patch removes this macro in `<text_encoding>`, where `Macintosh` is the
name of an encoding. The patch also removes the lock of the 68k atomic
operations (`config/cpu/m68k/atomicity.h`): on 68k the threads are
cooperative, so a plain read, change and write is atomic between them,
and clang's assembler does not accept GCC's `jbne`.

### Limits of libstdc++

- `std::filesystem` is not available. The library is built without it
  (`--disable-libstdcxx-filesystem-ts`). Use libc++, or the C library's
  directory functions (`opendir`, `readdir`, `stat`, `mkdir`).
- libstdc++ has only the new C++11 ABI of `std::string` and
  `std::list` (`--disable-libstdcxx-dual-abi`).
- The library does not print a message when it calls
  `std::terminate` (`--disable-libstdcxx-verbose`).

## Licences

libc++, libc++abi and libunwind are under the Apache License 2.0 with
LLVM Exceptions.

libstdc++ is under the GPL 3 with the GCC Runtime Library Exception
(`lib/share/licenses/libstdc++`). A program that clang compiles and
links with libstdc++ can have any licence: clang is not a work based on
GCC, so the compilation is an "Eligible Compilation Process". If you
distribute the library itself, also make available its source: the GCC
15.2.0 release and `runtime/libstdcxx/` of this repository.
