# Tests

```sh
CLANG=path/to/clang tests/run.sh
```

It compiles every header for both targets in C and C++ (C++17 and
C++26), generates code for every 68k inline function, checks the size of
every record whose definition gives one, checks the argument-block calls
against the ROM, and links every example into a fat application. With
`LLVM_SRC` set it also builds the runtime library and runs its test, and
with `PICOLIBC_SRC` set as well it builds the C library and runs its
tests (`tests/libc.c`, `tests/rename.c`, `tests/exit.c`, `tests/oldsys.c`,
`tests/console.c`, `tests/thread.c`, `tests/atthread.c`,
`tests/renamethread.c`, `tests/longname.c`, `tests/weak.c`,
`tests/net.c`, `tests/epoll.c`, `tests/ot.c` and the soft float test,
`tests/softfloat68k.c`). It also builds libc++ and runs `tests/cxx.cpp`,
`tests/cxxthread.cpp` and `tests/cxx26.cpp` with it. With `GCC_SRC` set
too, it builds libstdc++ and runs `tests/cxx.cpp` and
`tests/cxxthread.cpp` with it.

`.github/workflows/check.yml` runs it for every pull request and push,
with the newest clang from clang-retro/llvm's `llvm-prebuilt` release,
and also fails when `include/` or `docs/coverage.md` differ from what
`tools/gen-headers.py` and `tools/coverage.py` write.
