#!/bin/sh
# Build the C library for 68k and PowerPC: picolibc (stdio, stdlib,
# string, math, ...) and the Mac layer under it in runtime/libc/ (files
# over the File Manager, console output, malloc over the Memory Manager,
# time, startup and exit).
#
#   CLANG=... PICOLIBC_SRC=... runtime/build-libc.sh [OUT]
#
#   CLANG         clang-retro's clang (default: clang on the PATH); llvm-ar
#                 is taken from the same directory
#   PICOLIBC_SRC  a clang-retro/picolibc checkout
#   OUT           where to put include/ (picolibc's headers) and
#                 m68k/ and ppc/ (libc.a, libmacos.a) (default: lib/ in
#                 the SDK, where tools/macapp.py looks)
#
# Needs meson and ninja. Build the runtime library (runtime/build.sh) too:
# picolibc calls the compiler's helpers.
set -e
here=$(cd "$(dirname "$0")" && pwd)
sdk=$(dirname "$here")
: "${PICOLIBC_SRC:?set PICOLIBC_SRC to a clang-retro/picolibc checkout}"
CLANG=${CLANG:-clang}
clang=$(command -v "$CLANG")
bindir=$(dirname "$clang")
out=${1:-$sdk/lib}
mkdir -p "$out"
out=$(cd "$out" && pwd)
work=$(mktemp -d "${TMPDIR:-/tmp}/maclibc.XXXXXX")
trap 'rm -rf "$work"' EXIT

for cpu in m68k ppc; do
  case $cpu in
    # picolibc's exit is renamed __picolibc_exit on both CPUs: the Mac layer's
    # exit (exit.c) runs the exit hooks itself, on the main thread whichever
    # thread calls exit. picolibc's atexit is renamed __picolibc_atexit, which
    # exit.c has too: picolibc's only call of it registers the flush of the
    # open FILEs, and exit.c runs that after everything else.
    # 68k: frame pointers, by which segment68.c finds the code that is running.
    m68k) target=m68k-apple-macos; family=m68k; cpuname=68000; flags="'-mcpu=68000', '-mcmodel=large', '-fno-omit-frame-pointer', '-Dexit=__picolibc_exit', '-Datexit=__picolibc_atexit', "
      mflags="-mcmodel=large -fno-omit-frame-pointer -Wno-atomic-alignment"; errno="-Dnewlib-global-errno=true"; route=""; single=true ;;
    # PowerPC: errno is a function (mp.c), one errno per MP task, and the Mac
    # layer's POSIX entry points are routed to the main thread (route.h, route.c).
    # picolibc has its locks there (stdio FILEs, its global lock: libc/lock.c),
    # since the threads may be preemptive; on 68k it is single-threaded.
    ppc) target=powerpc-apple-macos9; family=powerpc; cpuname=ppc; flags="'-Dexit=__picolibc_exit', '-Datexit=__picolibc_atexit', "; mflags=""
      errno="-Dnewlib-global-errno=false -Derrno-function=__mac_errno_location"
      route="-include $here/libc/route.h"; single="false -Dstdio-locking=true" ;;
  esac
  cat > "$work/cross-$cpu.txt" <<EOF
[binaries]
c = ['$clang', '--target=$target', $flags'-nostdlib']
ar = '$bindir/llvm-ar'
nm = '$bindir/llvm-nm'
strip = '$bindir/llvm-strip'

[host_machine]
system = 'none'
cpu_family = '$family'
cpu = '$cpuname'
endian = 'big'

[properties]
skip_sanity_check = true
EOF
  # No debug information: clang cannot write it for XCOFF yet.
  meson setup "$work/build-$cpu" "$PICOLIBC_SRC" \
    --cross-file "$work/cross-$cpu.txt" --prefix="$work/install-$cpu" \
    -Ddebug=false -Doptimization=s -Dmultilib=false -Dpicocrt=false \
    -Dsemihost=false -Dtests=false -Dsingle-thread=$single \
    -Dthread-local-storage=false -Dspecsdir=none -Dposix-console=true \
    -Denable-malloc=false -Dstdio-exit-flush=true $errno \
    >"$work/setup-$cpu.log" 2>&1 || { tail -20 "$work/setup-$cpu.log"; exit 1; }
  ninja -C "$work/build-$cpu" install >"$work/build-$cpu.log" 2>&1 ||
    { grep -E '^FAILED|error' "$work/build-$cpu.log" | head -20; exit 1; }
  mkdir -p "$out/$cpu"
  cp "$work/install-$cpu/lib/libc.a" "$out/$cpu/libc.a"
  # The headers are the same for both CPUs.
  # Keep the C++ library's headers (include/c++) that
  # build-libstdcxx.sh installed before.
  if [ $cpu = m68k ]; then
    if [ -d "$out/include/c++" ]; then
      mv "$out/include/c++" "$work/c++.keep"
    fi
    rm -rf "$out/include"
    cp -R "$work/install-$cpu/include" "$out/include"
    if [ -d "$work/c++.keep" ]; then
      mv "$work/c++.keep" "$out/include/c++"
    fi
    # The Mac layer's own headers (pthread.h, dlfcn.h, sys/utsname.h).
    cp -R "$here"/libc/include/. "$out/include/"
    # The headers are the 68k build's, whose errno is a variable. On PowerPC
    # errno is the function of the PowerPC build (one errno per MP task).
    cat >>"$out/include/picolibc.h" <<'EOT'

/* clang-retro: on PowerPC errno is a function of the Mac layer (mp.c), one
   errno per Multiprocessing Services task; picolibc's PowerPC build is made
   with -Derrno-function=__mac_errno_location. */
#if defined(__powerpc__) && !defined(__PICOLIBC_ERRNO_FUNCTION)
#define __PICOLIBC_ERRNO_FUNCTION __mac_errno_location
#endif

/* clang-retro: picolibc's PowerPC build has its locks (preemptive MP tasks):
   -Dsingle-thread=false -Dstdio-locking=true; a FILE has a lock (libc/lock.c). */
#if defined(__powerpc__)
#undef __SINGLE_THREAD
#undef __STDIO_LOCKING
#define __STDIO_LOCKING 1
#endif
EOT
    # picolibc's stdio.h has no renameat, which the Mac layer has (at.c).
    cat >>"$out/include/stdio.h" <<'EOT'

/* clang-retro: from the Mac layer (at.c). */
#if __POSIX_VISIBLE >= 200809 && !defined(MAC_RENAMEAT_DECLARED)
#define MAC_RENAMEAT_DECLARED
#ifdef __cplusplus
extern "C" {
#endif
int renameat(int, const char *, int, const char *);
#ifdef __cplusplus
}
#endif
#endif
EOT
  else
    # The floating-point flags and rounding (fenv.h) differ: PowerPC has them
    # in hardware, where the 68k's header has none.
    m=$out/include/machine
    mv "$m/fenv.h" "$m/fenv-m68k.h"
    sed 's,<machine/fenv-fp.h>,<machine/fenv-ppc-fp.h>,' "$work/install-$cpu/include/machine/fenv.h" >"$m/fenv-ppc.h"
    cp "$work/install-$cpu/include/machine/fenv-fp.h" "$m/fenv-ppc-fp.h"
    cat >"$m/fenv.h" <<'EOT'
/* clang-retro: each CPU's own. */
#if defined(__powerpc__)
#include <machine/fenv-ppc.h>
#else
#include <machine/fenv-m68k.h>
#endif
EOT
  fi

  # The Mac layer, one archive member per file. Each function and each
  # variable has its own section, so the linkers keep only the ones that
  # a program uses.
  mkdir -p "$work/macos-$cpu"
  for f in "$here"/libc/*.c; do
    case $f in */route.c) r="" ;; *) r=$route ;; esac
    "$CLANG" --target=$target $mflags $r -O2 -ffreestanding -ffunction-sections -fdata-sections -Wall -Wextra -Werror \
      -isystem "$out/include" -isystem "$sdk/include" \
      -c "$f" -o "$work/macos-$cpu/$(basename "$f" .c).o"
  done
  rm -f "$out/$cpu/libmacos.a"
  "$bindir/llvm-ar" rcs "$out/$cpu/libmacos.a" "$work/macos-$cpu"/*.o

  # The console window, which tools/macapp.py --console window links
  # before libmacos.a in place of its console file.
  mkdir -p "$work/window-$cpu"
  for f in "$here"/libc/window/*.c; do
    "$CLANG" --target=$target $mflags -O2 -ffreestanding -ffunction-sections -fdata-sections -Wall -Wextra -Werror \
      -isystem "$out/include" -isystem "$sdk/include" \
      -c "$f" -o "$work/window-$cpu/$(basename "$f" .c).o"
  done
  rm -f "$out/$cpu/libmacconsole.a"
  "$bindir/llvm-ar" rcs "$out/$cpu/libmacconsole.a" "$work/window-$cpu"/*.o
  echo "$cpu: $out/$cpu/libc.a, libmacos.a and libmacconsole.a"

  # main in a preemptive task: linked before libmacos.a (PowerPC only).
  if [ "$cpu" = ppc ]; then
    "$CLANG" --target=$target $mflags -O2 -ffreestanding -Wall -Wextra -Werror \
      -c "$here/libc/task/task.c" -o "$work/task.o"
    rm -f "$out/$cpu/libmactask.a"
    "$bindir/llvm-ar" rcs "$out/$cpu/libmactask.a" "$work/task.o"
  fi
done
