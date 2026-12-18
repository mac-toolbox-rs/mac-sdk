# C++

The SDK compiles and links C++ programs for 68k and PowerPC Macs. The
programs can use all of the language: exceptions, run-time type
information (RTTI), and static constructors and destructors. They can
also use a C++ standard library. The SDK has two libraries:

| Library | Standard | Default | Build script |
| --- | --- | --- | --- |
| LLVM's libc++ and libc++abi | C++26 (`-std=gnu++26`) | Yes | `runtime/build-libcxx.sh` |
| GCC's libstdc++ 15.2 | the clang default (`-std=gnu++17`) | No | `runtime/build-libstdcxx.sh` |

Both libraries use LLVM's unwinder (`libunwind.a`) for exceptions, and
the C library's POSIX threads for `std::thread`.

The details are in these files:

- [The C++ libraries](cxx-libraries.md): how the scripts build each
  library, what each library has, and the licences.
- [The C++ run-time](cxx-runtime.md): how exceptions work on each CPU,
  what the linkers do for C++, and the static constructors.

## Build the libraries

Build the runtime library and the C library first (see
[Building applications](building.md)). Then build libc++:

```sh
CLANG=path/to/clang LLVM_SRC=path/to/clang-retro/llvm \
  runtime/build-libcxx.sh
```

- `LLVM_SRC` is a checkout of clang-retro/llvm. The script reads
  `runtimes`, `libcxx`, `libcxxabi`, `libunwind`, `libc`, `cmake`,
  `llvm/cmake` and `third-party`.
- `CPUS` selects the CPUs. The default is `m68k ppc`.

The script needs CMake 3.31 or later and Ninja. It takes a few minutes
for each CPU.

libstdc++ is optional. To build it too, refer to
[The C++ libraries](cxx-libraries.md#libstdc).

## Build a program

Give the C++ sources (`.cpp`, `.cc` or `.cxx`) to `tools/macapp.py`:

```sh
python3 tools/macapp.py -o Hello.bin --console window hello.cpp
```

`macapp.py` does these steps:

1. It selects the C++ library: libc++ when `runtime/build-libcxx.sh`
   has built it, else libstdc++. `--stdlib libc++` or
   `--stdlib libstdc++` selects one.
2. With libc++, it compiles the C++ sources as C++26
   (`-std=gnu++26`). A `-std=` flag after `--` replaces this.
3. It compiles the C++ sources with the headers of the C++ library
   before the headers of the C library.
4. It compiles all sources with `-ffunction-sections` and
   `-fdata-sections`.
5. It links the C++ library and `libunwind.a` before the C library.

C and C++ sources can be in the same program. All the C++ code of a
program must use the same library: the two libraries are not
compatible.

## C++26

With libc++, these parts of C++26 work on 68k and PowerPC.
`tests/cxx26.cpp` checks each of them:

- The ranges and views of C++20 and C++23 (`views::zip`,
  `views::enumerate`, `views::chunk_by`, `views::chunk`,
  `views::slide`, `views::join_with`, `ranges::to`,
  `ranges::fold_left`), and of C++26 (`views::concat`,
  `views::indices`).
- `std::format`, `std::format_to` and `std::print`, also for ranges
  and tuples.
- Coroutines (`<coroutine>`), also when an exception goes out of the
  coroutine body, and `std::generator`, also with
  `ranges::elements_of`.
- `std::expected`, `std::flat_map`, `std::mdspan` and `std::span::at`.
- The saturation arithmetic (`std::saturating_add` and the other
  functions) and `std::text_encoding`.
- `std::filesystem`. See [The C++ libraries](cxx-libraries.md#filesystem).
- The language: pack indexing, `= delete("reason")`, the placeholder
  variable `_`, a structured binding as a condition, and
  `static_assert` with a computed message.

Upstream libc++ does not have `std::generator`, `views::chunk` and
`views::slide`. The clang-retro/llvm libc++ adds them. With an older
`LLVM_SRC`, `tests/cxx26.cpp` does not do these checks.

C++26 makes arithmetic between two different enumeration types, and
between an enumeration and a floating-point value, an error. Old Mac
code does this frequently, for example `kAlignTop | kAlignLeft` when the
two constants are in different `enum`s. The Toolbox headers of the SDK
do not do it. For old code, do one of these steps:

- Compile it with an older standard: `-- -std=gnu++17`.
- Change the code: cast one operand to `int` or `float`.
- For two enumeration types (not for floating point), give
  `-Wno-enum-enum-conversion`.

## Size

A C++ library is large next to the memory of a classic Mac. These are
the code sizes of small programs:

| Program | libc++ 68k | libc++ PowerPC | libstdc++ 68k | libstdc++ PowerPC |
| --- | --- | --- | --- | --- |
| `throw` and `catch` of `std::runtime_error`, `printf` | 60 KB | 58 KB | 61 KB | 61 KB |
| `std::cout << "Hello" << std::endl` | 279 KB | 320 KB | 399 KB | 426 KB |
| `std::format` of an integer and a `double`, `puts` | 490 KB | 518 KB | - | - |

Of the 60 KB of `throw` and `catch`, the unwinder (`libunwind.a`) is
about 27 KB. The C library and the Mac layer put each function in its
own section, so the linkers keep only the functions that a program
uses. libc++abi writes its abort message without `vfprintf`, so a
program that does not use floating-point `printf` does not get it.

iostreams and `std::format` bring in the locale support of the library.
If the program must be small, use `<cstdio>` instead. Give a program
that uses iostreams or `std::format` a partition of at least 4 MB
(`macapp.py --size 4096`).

On 68k, programs with more than 32 KB of code use 32-bit addresses
(`-mcmodel=large`). `macapp.py` selects this automatically.

## Limits

- `std::thread`, `std::mutex`, `std::condition_variable`,
  `std::call_once`, `std::async` and `std::this_thread::sleep_for` work.
  They use the C library's threads (see [Threads](threads.md)). On a
  PowerPC Mac with Mac OS 8.6 or later the threads are preemptive:
  protect the data that threads share, and call the Toolbox on the main
  thread only. On 68k and on older Systems they are cooperative: a
  thread runs until it waits, locks a locked mutex, sleeps or calls
  `std::this_thread::yield`. `thread_local` variables use emulated TLS.
- `std::random_device` uses `arc4random`, which gets its key from
  `getentropy` (see [Random bytes](posix.md#random-bytes)).
  `std::chrono::steady_clock` is `CLOCK_MONOTONIC`.
- On 68k, the unwinder does not restore the floating-point registers.
  Thus do not compile C++ code that uses exceptions with `-m68881` or
  for the 68040's FPU. The SDK uses software floating point by default.
- The libraries are static. There is no shared library for C++.
- The libraries do not print the type of an exception that nobody
  catches with its demangled name. This keeps the demangler out of the
  programs.

## Tests

`tests/cxx.cpp` tests the C++ run-time and library, and
`tests/cxxthread.cpp` tests its threads. `tests/cxx26.cpp` tests C++26
and `std::filesystem` with libc++. `tests/run.sh` builds libc++ (and
libstdc++ when `GCC_SRC` is set) and runs the tests with each library in
`tools/sim68k.py` (as a 68000 and a 68020) and in `tools/simppc.py`.
