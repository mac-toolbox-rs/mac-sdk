#!/bin/sh
# Compile every header for both targets, in C and C++, and check record
# sizes (tests/sizes.c, and every size given in defs/), and check the
# argument-block calls against the ROM, and link the examples into
# applications. CLANG defaults to clang on the PATH. With LLVM_SRC set to
# a clang-retro/llvm checkout, also build and check the runtime library,
# and with PICOLIBC_SRC set to a clang-retro/picolibc checkout too, the C
# library and libc++, and with GCC_SRC set to an unpacked GCC 15.2.0
# release too, libstdc++.
set -e
cd "$(dirname "$0")/.."
CLANG=${CLANG:-clang}
# route.h and route-gen.inc are generated from routes.txt, and kept in git.
ROUTES=$(mktemp -d "${TMPDIR:-/tmp}/routes.XXXXXX")
cp runtime/libc/gen-routes.py runtime/libc/routes.txt "$ROUTES" && python3 "$ROUTES/gen-routes.py"
for f in route.h route-gen.inc; do
  cmp "$ROUTES/$f" "runtime/libc/$f" || { echo "run runtime/libc/gen-routes.py"; exit 1; }
done
rm -r "$ROUTES"
SIZES=$(mktemp "${TMPDIR:-/tmp}/defsizes.XXXXXX")
python3 tests/defsizes.py > "$SIZES"
INLINES=$(mktemp "${TMPDIR:-/tmp}/inlines.XXXXXX")
BLOCKS=$(mktemp "${TMPDIR:-/tmp}/blocks.XXXXXX")
trap 'rm -f "$SIZES" "$INLINES" "$BLOCKS"' EXIT
python3 tests/inlines.py > "$INLINES"
$CLANG --target=m68k-apple-macos -O1 -Iinclude -x c -c "$INLINES" -o /dev/null
# The Carbon accessors also have 68k glue, for code that opts in to them.
$CLANG --target=m68k-apple-macos -O1 -Iinclude -DTARGET_API_MAC_CARBON=1 -x c -c "$INLINES" -o /dev/null
# Argument-block calls against the ROM's glue (data/blockinfo.json).
python3 tests/blocks.py > "$BLOCKS"
$CLANG --target=m68k-apple-macos -Wall -Werror -Wno-unused-function -Iinclude -x c -fsyntax-only "$BLOCKS"
for t in m68k-apple-macos powerpc-apple-macos9; do
  $CLANG --target=$t -fsyntax-only -Wall -Werror -Iinclude tests/all.c
  # The pre-1993 names (GetCtlValue, DisposPtr, ...) that old code uses.
  $CLANG --target=$t -fsyntax-only -Wall -Werror -DOLDROUTINENAMES=1 -Iinclude tests/all.c
  # The headers themselves must not trip the opt-in availability warnings,
  # and a call newer than MAC_MIN_SYSTEM must.
  $CLANG --target=$t -fsyntax-only -Wall -Werror -DMAC_MIN_SYSTEM=0x0010 -DMAC_NO_COLOR_QD -Iinclude tests/all.c
  $CLANG --target=$t -fsyntax-only -DMAC_MIN_SYSTEM=0x0603 -Iinclude examples/hello.c 2>&1 |
    grep -q "needs System 6.0.4 or later"
  $CLANG --target=$t -fsyntax-only -Iinclude tests/sizes.c
  $CLANG --target=$t -fsyntax-only -Iinclude -x c "$SIZES"
  $CLANG --target=$t -x c++ -std=c++17 -fsyntax-only -Werror -Iinclude tests/all.c
  # C++26 makes arithmetic between two enumeration types an error.
  $CLANG --target=$t -x c++ -std=c++26 -fsyntax-only -Werror -Iinclude tests/all.c
  for ex in examples/*.c; do
    $CLANG --target=$t -O2 -Wall -Werror -Iinclude -c "$ex" -o /dev/null
  done
  echo "$t: ok"
done
# The vecLib vector calls (vBasicOps.h, vBigNum.h, vectorOps.h, vfp.h)
# need AltiVec.
for lang in c c++; do
  $CLANG --target=powerpc-apple-macos9 -maltivec -x $lang -fsyntax-only -Wall -Werror -Iinclude tests/all.c
done
# Link every example into a fat application (68k CODE and PowerPC PEF).
APPS=$(mktemp -d "${TMPDIR:-/tmp}/apps.XXXXXX")
trap 'rm -rf "$SIZES" "$INLINES" "$BLOCKS" "$APPS"' EXIT
for ex in examples/*.c; do
  CLANG="$CLANG" python3 tools/macapp.py -o "$APPS/$(basename "$ex" .c).bin" \
    -- -Wall -Werror "$ex" >/dev/null
done
echo "examples: linked"
# Debug information: peflink.py discards the DWARF sections of the XCOFF
# objects, so a PowerPC build with -g gives the same PEF as one without.
# (-gdwarf-4 is explicit so that a clang older than DWARF v4 by default on
# XCOFF can also run this.)
mkdir "$APPS/nodebug" "$APPS/debug"
# The MacBinary dates come from the clock; fix them, so that the two
# builds can be compared.
export SOURCE_DATE_EPOCH=0
CLANG="$CLANG" python3 tools/macapp.py --cpu ppc -o "$APPS/nodebug/hello.bin" \
  -- -Wall -Werror examples/hello.c >/dev/null
CLANG="$CLANG" python3 tools/macapp.py --cpu ppc -o "$APPS/debug/hello.bin" \
  -- -Wall -Werror -gdwarf-4 examples/hello.c >/dev/null
cmp -s "$APPS/nodebug/hello.bin" "$APPS/debug/hello.bin" || {
  echo "debug: the application made with -g is not the same as without"; exit 1; }
echo "debug: ok"
unset SOURCE_DATE_EPOCH
# A 68k code resource and a faceless background application: the file
# types, the resource and the SIZE flags.
CLANG="$CLANG" python3 tools/macapp.py --cpu 68k --no-libc --no-runtime \
  --code-resource 'TEST,128' --type TeSt \
  -o "$APPS/coderes.bin" -- -Wall -Werror tests/coderes.c >/dev/null
CLANG="$CLANG" python3 tools/macapp.py --type appe --background-only \
  -o "$APPS/bg.bin" -- -Wall -Werror examples/hello.c >/dev/null
python3 - "$APPS/coderes.bin" "$APPS/bg.bin" <<'PY'
import sys
sys.path.insert(0, "tools/link")
from macres import read_macbinary, read_resource_fork
_, ftype, _, data, rsrc = read_macbinary(open(sys.argv[1], "rb").read())
res = read_resource_fork(rsrc)
assert ftype == b"TeSt" and not data, ftype
assert [(t, i) for t, i, _ in res] == [(b"TEST", 128)], res
# start-coderes.S comes first: movem.l d0-d3/a0-a2,-(sp)
assert res[0][2][:4] == bytes.fromhex("48e7f0e0"), res[0][2][:4].hex()
_, ftype, _, _, rsrc = read_macbinary(open(sys.argv[2], "rb").read())
size = [b for t, _, b in read_resource_fork(rsrc) if t == b"SIZE"][0]
assert ftype == b"appe" and size[0] & 0x04, (ftype, size.hex())
PY
echo "code resource, background application: linked"
# The runtime library, when LLVM_SRC names a clang-retro/llvm checkout (for
# compiler-rt): build it, link tests/runtime.c for both CPUs, and run the
# 68k build as a 68000 and a 68020 in tools/sim68k.py (with unicorn). Also
# build tests/runtime.c with -mcpu=68020 and run it on a 68020.
# tests/fixmath.c and tests/glue.c do the same for the 68k glue.
if [ -n "$LLVM_SRC" ]; then
  CLANG="$CLANG" LLVM_SRC="$LLVM_SRC" runtime/build.sh "$APPS/lib"
  for t in runtime fixmath glue; do
    for cpu in 68k ppc; do
      CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" \
        -o "$APPS/$t-$cpu.bin" -- -Wall -Werror tests/$t.c >/dev/null
    done
  done
  # A 68020 build of tests/runtime.c too, for the 68020's 32-bit divides.
  CLANG="$CLANG" python3 tools/macapp.py --cpu 68k --lib "$APPS/lib" \
    -o "$APPS/runtime-68020.bin" -- -Wall -Werror -mcpu=68020 -O2 \
    tests/runtime.c >/dev/null
  if python3 -c "import unicorn" 2>/dev/null; then
    for t in runtime fixmath glue; do
      for c in 68000 68020; do
        python3 tools/sim68k.py --cpu $c --os "$APPS/$t-68k.bin" >"$APPS/sim.txt" || {
          cat "$APPS/sim.txt"; exit 1; }
        grep -q "DrawString('all ok')" "$APPS/sim.txt" || {
          echo "$t on a $c:"; grep DrawString "$APPS/sim.txt" | grep -v "'ok'"; exit 1; }
      done
    done
    python3 tools/sim68k.py --cpu 68020 --os "$APPS/runtime-68020.bin" >"$APPS/sim.txt" || {
      cat "$APPS/sim.txt"; exit 1; }
    grep -q "DrawString('all ok')" "$APPS/sim.txt" || {
      echo "runtime -mcpu=68020 on a 68020:"; grep DrawString "$APPS/sim.txt" | grep -v "'ok'"; exit 1; }
    # The PowerPC builds in tools/simppc.py (not fixmath: InterfaceLib
    # has the FixMath calls there, and the simulator does not fake them).
    for t in runtime glue; do
      python3 tools/simppc.py "$APPS/$t-ppc.bin" >"$APPS/sim.txt" || {
        cat "$APPS/sim.txt"; exit 1; }
      grep -q "DrawString('all ok')" "$APPS/sim.txt" || {
        echo "$t on PowerPC:"; grep DrawString "$APPS/sim.txt" | grep -v "'ok'"; exit 1; }
    done
    echo "runtime: ok"
  else
    echo "runtime: linked (install unicorn to run it)"
  fi
fi
# The C library, when PICOLIBC_SRC names a clang-retro/picolibc checkout
# too: build it, link tests/libc.c for both CPUs, and run the 68k build in
# tools/sim68k.py with its Memory and File Managers, and the PowerPC one
# in tools/simppc.py, checking the console output file each leaves,
# tests/rename.c the same way, and tests/console.c
# with the console window, typing into it, tests/thread.c with the
# simulators' fake Thread Manager, tests/net.c with their fake MacTCP
# and PPC Toolbox, tests/ot.c (68k) with the fake MacTCP, and tests/gl.c with the PowerPC simulator's fake
# OpenGL.
if [ -n "$LLVM_SRC" ] && [ -n "$PICOLIBC_SRC" ]; then
  CLANG="$CLANG" PICOLIBC_SRC="$PICOLIBC_SRC" runtime/build-libc.sh "$APPS/lib"
  for cpu in 68k ppc; do
    CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" \
      --name "libc-$cpu™" -o "$APPS/libc-$cpu.bin" -- -Wall -Werror tests/libc.c >/dev/null
    CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" \
      -o "$APPS/rename-$cpu.bin" -- -Wall -Werror tests/rename.c >/dev/null
    CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" \
      -o "$APPS/longname-$cpu.bin" -- -Wall -Werror tests/longname.c >/dev/null
    if [ $cpu = 68k ]; then
      CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" \
        -o "$APPS/longname68.bin" -- -Wall -Werror tests/longname68.c >/dev/null
    fi
    CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" \
      -o "$APPS/exit-$cpu.bin" -- -Wall -Werror tests/exit.c >/dev/null
    # It needs Mac OS to run (tests/spawn.c says how).
    if [ $cpu = ppc ]; then
      for o in "" --main-task; do
        CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" --background-only $o \
          -o "$APPS/spawn$o.bin" -- -Wall -Werror tests/spawn.c >/dev/null
      done
      CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" --background-only --no-libc \
        -o "$APPS/spawn-dies.bin" -- -Wall -Werror tests/spawn-dies.c >/dev/null
      CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" --background-only \
        -o "$APPS/pty.bin" -- -Wall -Werror tests/pty.c >/dev/null
      CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" --background-only \
        -o "$APPS/sigchld.bin" -- -Wall -Werror tests/sigchld.c >/dev/null
      CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" --background-only \
        -o "$APPS/forkmac.bin" -- -Wall -Werror tests/fork.c >/dev/null
      CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" \
        -o "$APPS/fork.bin" -- -Wall -Werror -DSIMULATED tests/fork.c >/dev/null
      CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" \
        -o "$APPS/vectors.bin" -- -Wall -Werror tests/vectors.c >/dev/null
      for o in ROOT NO_ROOT USER; do
        CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" \
          -o "$APPS/root-$o.bin" -- -Wall -Werror -D$o tests/root.c >/dev/null
      done
    fi
    CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" \
      --console window -o "$APPS/console-$cpu.bin" -- -Wall -Werror \
      tests/console.c >/dev/null
    CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" \
      -o "$APPS/thread-$cpu.bin" -- -Wall -Werror tests/thread.c >/dev/null
    CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" \
      -o "$APPS/atthread-$cpu.bin" -- -Wall -Werror tests/atthread.c >/dev/null
    CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" \
      -o "$APPS/renamethread-$cpu.bin" -- -Wall -Werror tests/renamethread.c >/dev/null
    CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" \
      -o "$APPS/net-$cpu.bin" -- -Wall -Werror tests/net.c >/dev/null
    CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" \
      -o "$APPS/epoll-$cpu.bin" -- -Wall -Werror tests/epoll.c >/dev/null
    CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" --name "links-$cpu" \
      -o "$APPS/links-$cpu.bin" -- -Wall -Werror tests/links.c >/dev/null
    CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" \
      -o "$APPS/ot-$cpu.bin" -- -Wall -Werror tests/ot.c >/dev/null
    # The examples that need the C library.
    for ex in examples/net/*.c; do
      CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" \
        --console window -o "$APPS/$(basename "$ex" .c)-$cpu.bin" -- -Wall -Werror "$ex" >/dev/null
    done
  done
  # The C library on an old System is 68k only.
  CLANG="$CLANG" python3 tools/macapp.py --cpu 68k --lib "$APPS/lib" \
    -o "$APPS/oldsys-68k.bin" -- -Wall -Werror tests/oldsys.c >/dev/null
  # OpenGL and the weak libraries are PowerPC only.
  CLANG="$CLANG" python3 tools/macapp.py --cpu ppc --lib "$APPS/lib" \
    -o "$APPS/weak-ppc.bin" -- -Wall -Werror tests/weak.c >/dev/null
  CLANG="$CLANG" python3 tools/macapp.py --cpu ppc --lib "$APPS/lib" \
    -o "$APPS/gl-ppc.bin" -- -Wall -Werror tests/gl.c >/dev/null
  if python3 -c "import unicorn" 2>/dev/null; then
    for c in 68000 68020; do
      python3 tools/sim68k.py --cpu $c --os --files --exit-anywhere --steps 20000000 --input "typed\nline\n" \
        "$APPS/libc-68k.bin" >"$APPS/sim.txt" || { cat "$APPS/sim.txt"; exit 1; }
      if grep -q FAILED "$APPS/sim.txt" || ! grep -q "^all ok" "$APPS/sim.txt"; then
        echo "libc on a $c:"; cat "$APPS/sim.txt"; exit 1
      fi
    done
    python3 tools/simppc.py --files --input "typed\nline\n" \
      "$APPS/libc-ppc.bin" >"$APPS/sim.txt" || { cat "$APPS/sim.txt"; exit 1; }
    if grep -q FAILED "$APPS/sim.txt" || ! grep -q "^all ok" "$APPS/sim.txt"; then
      echo "libc on PowerPC:"; cat "$APPS/sim.txt"; exit 1
    fi
    # The part of it that starts no programs.
    python3 tools/simppc.py --files "$APPS/pty.bin" >"$APPS/sim.txt" || { cat "$APPS/sim.txt"; exit 1; }
    grep -q "^all ok" "$APPS/sim.txt" || { echo "pty on PowerPC:"; cat "$APPS/sim.txt"; exit 1; }
    # All of it but exec.
    python3 tools/simppc.py --files "$APPS/fork.bin" >"$APPS/sim.txt" || { cat "$APPS/sim.txt"; exit 1; }
    grep -q "^all ok" "$APPS/sim.txt" || { echo "fork on PowerPC:"; cat "$APPS/sim.txt"; exit 1; }
    for o in ROOT NO_ROOT USER; do
      python3 tools/simppc.py --files "$APPS/root-$o.bin" >"$APPS/sim.txt" || { cat "$APPS/sim.txt"; exit 1; }
      grep -q "^all ok" "$APPS/sim.txt" || { echo "the Unix root ($o):"; cat "$APPS/sim.txt"; exit 1; }
    done
    # A NuBus Power Mac before Mac OS 7.5.2: no DriverServicesLib, so the
    # fine clock is Microseconds, not UpTime.
    python3 tools/simppc.py --files --nubus --input "typed\nline\n" \
      "$APPS/libc-ppc.bin" >"$APPS/sim.txt" || { cat "$APPS/sim.txt"; exit 1; }
    if grep -q FAILED "$APPS/sim.txt" || ! grep -q "^all ok" "$APPS/sim.txt"; then
      echo "libc on a NuBus PowerPC:"; cat "$APPS/sim.txt"; exit 1
    fi
    # What exit runs, in order: tests/exit.c numbers its lines. They are in
    # the file that the program leaves open and in the console output.
    for sim in "sim68k.py --os --exit-anywhere" simppc.py; do
      case $sim in sim68k*) app=exit-68k ;; *) app=exit-ppc ;; esac
      code=0
      python3 tools/$sim --files --exit-status "$APPS/$app.bin" >"$APPS/sim.txt" || code=$?
      got=$(sed -n 's/^\([0-9]\) .*/\1/p' "$APPS/sim.txt" | tr -d '\n')
      [ "$got" = 012345678012345678 ] && [ $code = 3 ] || {
        echo "exit ($sim): status $code, order $got"; cat "$APPS/sim.txt"; exit 1; }
    done
    # rename: as on Mac OS 7.6.1 and later, and where Rename does not change
    # the letter case of a name (--rename-dup). Then once for each change of
    # a name that the test makes, with an I/O error in that one: no file may
    # be lost.
    for sim in "sim68k.py --os --exit-anywhere --steps 20000000" simppc.py; do
      case $sim in sim68k*) app=rename-68k ;; *) app=rename-ppc ;; esac
      for opt in "" --rename-dup; do
        python3 tools/$sim --files $opt "$APPS/$app.bin" >"$APPS/sim.txt" ||
          { cat "$APPS/sim.txt"; exit 1; }
        if grep -q FAILED "$APPS/sim.txt" || ! grep -q "^all ok" "$APPS/sim.txt" ||
          ! grep -q "^0 not renamed" "$APPS/sim.txt"; then
          echo "rename ($sim $opt):"; cat "$APPS/sim.txt"; exit 1
        fi
      done
    done
    # Names of more than 31 characters on PowerPC, on a System without the calls
    # for them. Those calls are weak imports: the program must start without
    # them. (That long names work is checked on Mac OS 9.)
    python3 tools/simppc.py --files "$APPS/longname-ppc.bin" >"$APPS/sim.txt" ||
      { cat "$APPS/sim.txt"; exit 1; }
    if grep -q FAILED "$APPS/sim.txt" || ! grep -q "^all ok" "$APPS/sim.txt"; then
      echo "longname on PowerPC:"; cat "$APPS/sim.txt"; exit 1
    fi
    # On 68k the library keeps the long names itself. (tests/longname.c, the
    # long test, is for a Mac: checked on Mac OS 7.6.1.)
    python3 tools/sim68k.py --os --exit-anywhere --steps 200000000 --files \
      "$APPS/longname68.bin" >"$APPS/sim.txt" || { cat "$APPS/sim.txt"; exit 1; }
    grep -q "^longname: ok" "$APPS/sim.txt" || { echo "longname on 68k:"; cat "$APPS/sim.txt"; exit 1; }
    n=0
    until [ $n -gt 0 ] && grep -q "none failed" "$APPS/sim.txt"; do
      n=$((n + 1))
      python3 tools/simppc.py --files --fail $n --input "fault\n" \
        "$APPS/rename-ppc.bin" >"$APPS/sim.txt" || { cat "$APPS/sim.txt"; exit 1; }
      if grep -q FAILED "$APPS/sim.txt" || ! grep -q "^all ok" "$APPS/sim.txt"; then
        echo "rename, error $n:"; cat "$APPS/sim.txt"; exit 1
      fi
    done
    # The threads, over the simulators' fake Thread Manager.
    for c in 68000 68020; do
      python3 tools/sim68k.py --cpu $c --os --files --exit-anywhere \
        "$APPS/thread-68k.bin" >"$APPS/sim.txt" || { cat "$APPS/sim.txt"; exit 1; }
      if grep -q FAILED "$APPS/sim.txt" || ! grep -q "^all ok" "$APPS/sim.txt"; then
        echo "threads on a $c:"; cat "$APPS/sim.txt"; exit 1
      fi
    done
    python3 tools/simppc.py --files "$APPS/thread-ppc.bin" >"$APPS/sim.txt" ||
      { cat "$APPS/sim.txt"; exit 1; }
    if grep -q FAILED "$APPS/sim.txt" || ! grep -q "^all ok" "$APPS/sim.txt"; then
      echo "threads on PowerPC:"; cat "$APPS/sim.txt"; exit 1
    fi
    # Folder descriptors and the calls on them, in four threads, and rename
    # onto a path that the other threads use.
    for t in atthread renamethread; do
      for sim in "sim68k.py --os --exit-anywhere --steps 20000000" simppc.py; do
        case $sim in sim68k*) app=$t-68k ;; *) app=$t-ppc ;; esac
        python3 tools/$sim --files "$APPS/$app.bin" >"$APPS/sim.txt" ||
          { cat "$APPS/sim.txt"; exit 1; }
        if grep -q FAILED "$APPS/sim.txt" || ! grep -q "^all ok" "$APPS/sim.txt"; then
          echo "$t ($sim):"; cat "$APPS/sim.txt"; exit 1
        fi
      done
    done
    # The C library on a System without Gestalt, on the 64K ROM, which
    # has no HFS calls either, and on a System that has them.
    for sys in "" --system6 --rom64k; do
      python3 tools/sim68k.py $sys --os --files --exit-anywhere \
        "$APPS/oldsys-68k.bin" >"$APPS/sim.txt" || { cat "$APPS/sim.txt"; exit 1; }
      if grep -q FAILED "$APPS/sim.txt" || ! grep -q "^all ok" "$APPS/sim.txt"; then
        echo "old System ($sys):"; cat "$APPS/sim.txt"; exit 1
      fi
    done
    # Pipes and sockets, over the simulators' fake MacTCP (the host's
    # loopback network) and fake PPC Toolbox.
    for c in 68000 68020; do
      python3 tools/sim68k.py --cpu $c --os --files --exit-anywhere \
        "$APPS/net-68k.bin" >"$APPS/sim.txt" || { cat "$APPS/sim.txt"; exit 1; }
      if grep -q FAILED "$APPS/sim.txt" || ! grep -q "^all ok" "$APPS/sim.txt"; then
        echo "sockets on a $c:"; cat "$APPS/sim.txt"; exit 1
      fi
    done
    python3 tools/simppc.py --files "$APPS/net-ppc.bin" >"$APPS/sim.txt" ||
      { cat "$APPS/sim.txt"; exit 1; }
    if grep -q FAILED "$APPS/sim.txt" || ! grep -q "^all ok" "$APPS/sim.txt"; then
      echo "sockets on PowerPC:"; cat "$APPS/sim.txt"; exit 1
    fi
    # The calls for event loops, over the same.
    python3 tools/sim68k.py --cpu 68020 --os --files --exit-anywhere --steps 40000000 \
      "$APPS/epoll-68k.bin" >"$APPS/sim.txt" || { cat "$APPS/sim.txt"; exit 1; }
    grep -q "^all ok" "$APPS/sim.txt" || { echo "epoll on 68k:"; cat "$APPS/sim.txt"; exit 1; }
    python3 tools/simppc.py --files "$APPS/epoll-ppc.bin" >"$APPS/sim.txt" || { cat "$APPS/sim.txt"; exit 1; }
    grep -q "^all ok" "$APPS/sim.txt" || { echo "epoll on PowerPC:"; cat "$APPS/sim.txt"; exit 1; }
    # Symbolic links.
    python3 tools/sim68k.py --cpu 68020 --os --files --exit-anywhere --steps 40000000 \
      "$APPS/links-68k.bin" >"$APPS/sim.txt" || { cat "$APPS/sim.txt"; exit 1; }
    grep -q "^all ok" "$APPS/sim.txt" || { echo "links on 68k:"; cat "$APPS/sim.txt"; exit 1; }
    python3 tools/simppc.py --files "$APPS/links-ppc.bin" >"$APPS/sim.txt" || { cat "$APPS/sim.txt"; exit 1; }
    grep -q "^all ok" "$APPS/sim.txt" || { echo "links on PowerPC:"; cat "$APPS/sim.txt"; exit 1; }
    # Open Transport on 68k (over MacTCP), over the fake MacTCP. On
    # PowerPC the calls go to Mac OS's Open Transport, which the
    # simulator does not have: tools/qemu/nettest.py runs that build.
    for c in 68000 68020; do
      python3 tools/sim68k.py --cpu $c --os --files --exit-anywhere \
        "$APPS/ot-68k.bin" >"$APPS/sim.txt" || { cat "$APPS/sim.txt"; exit 1; }
      if grep -q FAILED "$APPS/sim.txt" || ! grep -q "^all ok" "$APPS/sim.txt"; then
        echo "Open Transport on a $c:"; cat "$APPS/sim.txt"; exit 1
      fi
    done
    # The address of a function is 0 when its weak library is not there.
    for opt in "" --nubus; do
      python3 tools/simppc.py --files $opt "$APPS/weak-ppc.bin" >"$APPS/sim.txt" ||
        { cat "$APPS/sim.txt"; exit 1; }
      case $opt in --nubus) want=no ;; *) want=yes ;; esac
      grep -q "^UpTime $want, MPCreateTask no" "$APPS/sim.txt" ||
        { echo "weak imports $opt:"; cat "$APPS/sim.txt"; exit 1; }
    done
    # OpenGL and AGL, over the PowerPC simulator's fake OpenGL.
    python3 tools/simppc.py --files "$APPS/gl-ppc.bin" >"$APPS/sim.txt" ||
      { cat "$APPS/sim.txt"; exit 1; }
    if grep -q FAILED "$APPS/sim.txt" || ! grep -q "^all ok" "$APPS/sim.txt"; then
      echo "OpenGL on PowerPC:"; cat "$APPS/sim.txt"; exit 1
    fi
    # The console window: typed keys in, the text it draws out (UTF-8, a
    # MacRoman byte, and one at the end of a prompt).
    consoletext() {
      for text in "café " "€ é" "…" "console ok"; do
        grep -q "DrawText('$text')" "$APPS/sim.txt" || {
          echo "console window on $1: no \"$text\""; cat "$APPS/sim.txt"; exit 1; }
      done
    }
    for c in 68000 68020; do
      python3 tools/sim68k.py --cpu $c --os --exit-anywhere --keys "Ada\n" \
        "$APPS/console-68k.bin" >"$APPS/sim.txt" 2>&1 || { cat "$APPS/sim.txt"; exit 1; }
      consoletext "a $c"
    done
    python3 tools/simppc.py --keys "Ada\n" "$APPS/console-ppc.bin" \
      >"$APPS/sim.txt" 2>&1 || { cat "$APPS/sim.txt"; exit 1; }
    consoletext PowerPC
    echo "libc: ok"
  else
    echo "libc: linked (install unicorn to run it)"
  fi
fi
# The soft float of the 68k runtime: test the reference, runtime/softfloat.c,
# against the host's IEEE 754 arithmetic, write vectors from it, and check
# runtime/softfloat-m68k.S (in libmacrt.a) against them as a 68000 and a
# 68020.
if [ -n "$LLVM_SRC" ] && [ -n "$PICOLIBC_SRC" ]; then
  ${HOSTCC:-cc} -O2 -ffp-contract=off -o "$APPS/softfloat" tests/softfloat.c
  "$APPS/softfloat" 2000000
  "$APPS/softfloat" --vectors 3000 >"$APPS/softfloat-vectors.h"
  CLANG="$CLANG" python3 tools/macapp.py --cpu 68k --lib "$APPS/lib" \
    -o "$APPS/softfloat-68k.bin" -- -Wall -Werror -I"$APPS" \
    tests/softfloat68k.c >/dev/null
  if python3 -c "import unicorn" 2>/dev/null; then
    for c in 68000 68020; do
      python3 tools/sim68k.py --cpu $c --os --files --exit-anywhere \
        --mem 8 --steps 2000000000 "$APPS/softfloat-68k.bin" >"$APPS/sim.txt" ||
        { cat "$APPS/sim.txt"; exit 1; }
      grep -q "^all ok" "$APPS/sim.txt" ||
        { echo "softfloat on a $c:"; cat "$APPS/sim.txt"; exit 1; }
    done
    echo "softfloat: ok"
  else
    echo "softfloat: linked (install unicorn to run it)"
  fi
fi
# The C++ libraries: libc++ (runtime/build-libcxx.sh, which needs cmake and
# ninja), and libstdc++ too when GCC_SRC names an unpacked GCC 15.2.0
# release. Link tests/cxx.cpp and tests/cxxthread.cpp with each library,
# and tests/cxx26.cpp with libc++, for both CPUs, and run the 68k builds as
# a 68000 and a 68020 and the PowerPC builds in the simulators, checking
# the console output that each leaves. The other C++ tests use the
# default library, libc++.
if [ -n "$LLVM_SRC" ] && [ -n "$PICOLIBC_SRC" ]; then
  CLANG="$CLANG" LLVM_SRC="$LLVM_SRC" \
    runtime/build-libcxx.sh "$APPS/lib" >"$APPS/cxxbuild.txt" 2>&1 || {
    tail -50 "$APPS/cxxbuild.txt"; exit 1; }
  stdlibs=libc++
  if [ -n "$GCC_SRC" ]; then
    CLANG="$CLANG" LLVM_SRC="$LLVM_SRC" GCC_SRC="$GCC_SRC" \
      runtime/build-libstdcxx.sh "$APPS/lib" >"$APPS/cxxbuild.txt" 2>&1 || {
      tail -50 "$APPS/cxxbuild.txt"; exit 1; }
    stdlibs="libc++ libstdc++"
  fi
  # cxxtests STDLIB: the tests for one C++ library.
  cxxtests() {
    case $1 in
    libc++) echo cxx cxxthread cxx26 ;;
    *) echo cxx cxxthread ;;
    esac
  }
  for stdlib in $stdlibs; do
    for t in $(cxxtests $stdlib); do
      for cpu in 68k ppc; do
        CLANG="$CLANG" python3 tools/macapp.py --cpu $cpu --lib "$APPS/lib" \
          --stdlib $stdlib -o "$APPS/$t-$stdlib-$cpu.bin" -- -Wall -Werror \
          tests/$t.cpp >/dev/null
      done
    done
  done
  if python3 -c "import unicorn" 2>/dev/null; then
    for stdlib in $stdlibs; do
      for t in $(cxxtests $stdlib); do
        for c in 68000 68020; do
          # More than the default 2 million steps: the C++ tests are long.
          python3 tools/sim68k.py --cpu $c --os --files --exit-anywhere --steps 10000000 \
            "$APPS/$t-$stdlib-68k.bin" >"$APPS/sim.txt" || { cat "$APPS/sim.txt"; exit 1; }
          if grep -q FAILED "$APPS/sim.txt" || ! grep -q "^all ok" "$APPS/sim.txt"; then
            echo "$t ($stdlib) on a $c:"; cat "$APPS/sim.txt"; exit 1
          fi
        done
        python3 tools/simppc.py --files "$APPS/$t-$stdlib-ppc.bin" >"$APPS/sim.txt" || {
          cat "$APPS/sim.txt"; exit 1; }
        if grep -q FAILED "$APPS/sim.txt" || ! grep -q "^all ok" "$APPS/sim.txt"; then
          echo "$t ($stdlib) on PowerPC:"; cat "$APPS/sim.txt"; exit 1
        fi
      done
      echo "c++ ($stdlib): ok"
    done
    # A TOC larger than 32 KiB (tests/bigtoc.py): peflink.py moves the
    # TOC anchor into the TOC, and the exception still finds its handler.
    python3 tests/bigtoc.py >"$APPS/bigtoc.c"
    CLANG="$CLANG" python3 tools/macapp.py --cpu ppc --lib "$APPS/lib" \
      -o "$APPS/bigtoc-ppc.bin" -- -Wall -Werror -O1 "$APPS/bigtoc.c" \
      tests/bigtoc.cpp >/dev/null
    python3 tools/simppc.py --files "$APPS/bigtoc-ppc.bin" >"$APPS/sim.txt" || {
      cat "$APPS/sim.txt"; exit 1; }
    if grep -q FAILED "$APPS/sim.txt" || ! grep -q "^all ok" "$APPS/sim.txt"; then
      echo "bigtoc on PowerPC:"; cat "$APPS/sim.txt"; exit 1
    fi
    echo "big TOC: ok"
  else
    echo "c++: linked (install unicorn to run it)"
  fi
fi
# Quesa (QuickDraw 3D over OpenGL), when QUESA_SRC names a checkout of
# jwwalker/Quesa at the commit that extras/quesa/build.sh names, too:
# build it for PowerPC, link tests/quesa.cpp, and run it in the PowerPC
# simulator over the fake OpenGL.
if [ -n "$LLVM_SRC" ] && [ -n "$PICOLIBC_SRC" ] && [ -n "$QUESA_SRC" ]; then
  CLANG="$CLANG" extras/quesa/build.sh "$QUESA_SRC" "$APPS/lib" >/dev/null
  CLANG="$CLANG" python3 tools/macapp.py --cpu ppc --lib "$APPS/lib" \
    -o "$APPS/quesa-ppc.bin" -- -Wall -Werror -Wno-pragma-pack \
    -I"$APPS/lib/include/Quesa" tests/quesa.cpp "$APPS/lib/ppc/libquesa.a" \
    >/dev/null
  if python3 -c "import unicorn" 2>/dev/null; then
    python3 tools/simppc.py --files "$APPS/quesa-ppc.bin" >"$APPS/sim.txt" || {
      cat "$APPS/sim.txt"; exit 1; }
    if grep -q FAILED "$APPS/sim.txt" || ! grep -q "^all ok" "$APPS/sim.txt"; then
      echo "quesa on PowerPC:"; cat "$APPS/sim.txt"; exit 1
    fi
    echo "quesa: ok"
  else
    echo "quesa: linked (install unicorn to run it)"
  fi
fi
