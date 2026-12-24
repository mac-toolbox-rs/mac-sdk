#!/usr/bin/env python3
"""Compile C sources and link them into a classic Mac OS application.

    python3 tools/macapp.py -o Hello.bin [--cpu fat|68k|ppc] [--name Hello]
        [--creator ????] [--type APPL] [--size KB] [--min-size KB]
        [--stack BYTES] [--stack-paint] [--background-only]
        [--code-resource TYPE,ID] [--carbon] [--no-runtime] [--no-libc]
        [--lib DIR] [--large] [--console file|window]
        [--stdlib libc++|libstdc++]
        [-- clang flags] hello.c ...

C++ sources (.cpp, .cc, .cxx) compile against LLVM's C++ library, libc++,
when runtime/build-libcxx.sh has made it (lib/include/c++/v1 and
lib/*/libc++.a), as C++26 (-std=gnu++26) unless a -std flag is given.
Without libc++, or with --stdlib libstdc++, they compile against GCC's
C++ library that runtime/build-libstdcxx.sh makes (lib/include/c++/VERSION
and lib/*/libstdc++.a). The program links with the library and with
libunwind.a, which throws exceptions. Every source is compiled with
-ffunction-sections and -fdata-sections, so that the linkers leave out
what is not used.

It compiles each source with clang (the CLANG environment variable, or
clang on the PATH) for m68k-apple-macos and powerpc-apple-macos9 with
this SDK's headers, links the 68k objects with tools/link/start.S by
codelink.py and the PowerPC ones by peflink.py, and with --cpu fat (the
default) merges the two with fatlink.py. Objects (.o) are linked as
they are, for the CPU named by --cpu (not fat), and so are archives (.a),
from which only the members needed are linked. The runtime library that
runtime/build.sh makes (lib/m68k/libmacrt.a and lib/ppc/libmacrt.a) is
linked last when it is there. When runtime/build-libc.sh has made the C
library (lib/include, lib/*/libc.a and libmacos.a), sources compile
against its headers and link with it, and the program starts at its
__crt_main, which calls exit(main(argc, argv)). The console (stdin,
stdout and stderr) is a pair of files next to the program, or with
--console window a window (libmacconsole.a). The output is MacBinary
II, for hfsutils' "hcopy -m".

--size and --min-size are the partition (preferred and minimum, in KiB)
of the SIZE resource; --stack is the main thread's stack in bytes, which
the C library's start-up sets (64 KiB without it); --stack-paint fills
the stacks with a pattern for measuring them (see tools/link/codelink.py
and runtime/libc/include/macstack.h). The C library's memory plan
(runtime/libc/include/macmem.h) is set with MAC_POOL, MAC_POOL_MIN,
MAC_TOOLBOX, MAC_THREADS, MAC_THREAD_STACK, MAC_PROXIES, MAC_OVERFLOW_MAX
and MAC_MEM_FLAGS in the environment, which the linkers read.
--type sets the file type, and --background-only makes a faceless
background application. With --code-resource TYPE,ID (68k only), the
output is a file with one code resource in place of an application:
tools/link/start-coderes.S comes first, relocates the image where it is
loaded, and jumps to main with the caller's stack. Use --no-libc for a
code resource: it has no A5 world and no C library start-up.

68k code reaches its data PC-relative, within 32 KB, unless compiled
with -mcmodel=large, which uses 32-bit addresses (start.S relocates
them at launch). When the 68k link fails because a reference is out of
that reach, macapp.py compiles the sources again with -mcmodel=large;
--large does so from the start. The libraries are built that way.
"""
import argparse
import os
import shlex
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SDK = os.path.dirname(HERE)
LINK = os.path.join(HERE, "link")
TARGETS = {"68k": "m68k-apple-macos", "ppc": "powerpc-apple-macos9"}
CXX_SUFFIXES = (".cpp", ".cc", ".cxx", ".c++", ".C")


def is_cxx(src):
    """Tell if a source file is C++ (by its suffix)."""
    return src.endswith(CXX_SUFFIXES)


class CxxLibrary:
    """A C++ library in lib/: its headers, its archives and its defaults.

    A subclass gives the headers of the library for a target (include),
    the archives to link before the C library (LIBS) and the language
    standard that C++ sources get when no -std flag is given (STD).
    """
    NAME = ""
    LIBS = ()
    STD = None

    def __init__(self, lib):
        """Keep the directory where the libraries are."""
        self.lib = lib
        self.base = os.path.join(lib, "include", "c++")

    def include(self, target):
        """Return the include flags for a target, or None if not built."""
        raise NotImplementedError

    def flags(self, target, cflags):
        """Return the compile flags of a C++ source for a target."""
        std = [] if self.STD is None or any(
            f.startswith(("-std=", "--std")) for f in cflags) else \
            ["-std=" + self.STD]
        return std + self.include(target)


class LibCxx(CxxLibrary):
    """LLVM's libc++ and libc++abi (runtime/build-libcxx.sh).

    The headers are in lib/include/c++/v1, and each target's
    __config_site in a directory named after the target.
    """
    NAME = "libc++"
    LIBS = ("libc++.a", "libc++abi.a", "libunwind.a")
    STD = "gnu++26"

    def include(self, target):
        """Return the include flags of libc++ for a target, or None."""
        top = os.path.join(self.base, "v1")
        if not os.path.isfile(os.path.join(top, target, "__config_site")):
            return None
        return ["-nostdinc++", "-isystem", os.path.join(top, target),
                "-isystem", top]


class LibStdCxx(CxxLibrary):
    """GCC's libstdc++ (runtime/build-libstdcxx.sh).

    The headers are in lib/include/c++/VERSION, with the target's own in
    a directory named after the target; the newest version is used.
    """
    NAME = "libstdc++"
    LIBS = ("libstdc++.a", "libunwind.a")

    def include(self, target):
        """Return the include flags of libstdc++ for a target, or None."""
        if not os.path.isdir(self.base):
            return None
        versions = sorted(
            (v for v in os.listdir(self.base)
             if os.path.isdir(os.path.join(self.base, v, target))),
            key=lambda v: [int(x) if x.isdigit() else 0
                           for x in v.split(".")])
        if not versions:
            return None
        top = os.path.join(self.base, versions[-1])
        return ["-nostdinc++", "-isystem", os.path.join(top, target),
                "-isystem", top]


# The C++ libraries, the default first.
CXX_LIBRARIES = {c.NAME: c for c in (LibCxx, LibStdCxx)}


def cxx_library(lib, target, name=None):
    """Return the C++ library to use for a target, or None if none is built.

    With a name, only that library; else the first one in CXX_LIBRARIES
    that is in lib.
    """
    for c in ([CXX_LIBRARIES[name]] if name else CXX_LIBRARIES.values()):
        library = c(lib)
        if library.include(target) is not None:
            return library
    return None


def run(cmd):
    """Run cmd and stop with its exit status if it fails."""
    r = subprocess.run(cmd)
    if r.returncode:
        sys.exit(r.returncode)


def link_68k(cmd):
    """Run codelink.py; False when a reference was out of 16-bit reach."""
    r = subprocess.run(cmd, stderr=subprocess.PIPE, text=True)
    if r.returncode and "16-bit PC-relative" in r.stderr:
        return False
    sys.stderr.write(r.stderr)
    if r.returncode:
        sys.exit(r.returncode)
    return True


def build(cpu, a, clang, tmp, large=False):
    """Compile the sources for one CPU and link them; give the linked file."""
    target = TARGETS[cpu]
    libdir = os.path.join(a.lib, {"68k": "m68k"}.get(cpu, cpu))
    # The C library, when runtime/build-libc.sh has made it.
    libc = a.libc and os.path.exists(os.path.join(libdir, "libc.a"))
    inc = ["-I", os.path.join(SDK, "include")]
    if libc:
        inc = ["-isystem", os.path.join(a.lib, "include")] + inc
    # C++: the C++ library's headers come before the C library's, since
    # they include them with #include_next.
    cxx = any(is_cxx(src) for src in a.sources)
    cxxlib = cxx_library(a.lib, target, a.stdlib) if cxx and libc else None
    if cxx and libc and cxxlib is None:
        sys.exit("macapp: no C++ library (" + (a.stdlib or "libc++ or "
                 "libstdc++") + ") in " + a.lib + "; run "
                 "runtime/build-libcxx.sh or runtime/build-libstdcxx.sh")
    cxxflags = cxxlib.flags(target, a.cflags) if cxxlib else []
    objs = []
    if cpu == "68k":
        start = os.path.join(tmp, "start.o")
        run(clang + [f"--target={target}", "-c"] +
            (["-DMAC_LIBC"] if libc else []) +
            [os.path.join(LINK, "start.S"), "-o", start])
        objs.append(start)
    for i, src in enumerate(a.sources):
        if src.endswith((".o", ".a")):
            objs.append(src)
            continue
        obj = os.path.join(tmp, f"{cpu}-{i}-{os.path.basename(src)}.o")
        model = ["-mcmodel=large"] if large else []
        lang = cxxflags if is_cxx(src) else []
        run(clang + [f"--target={target}", "-O2", "-ffunction-sections",
                     "-fdata-sections"] + model + lang + inc + a.cflags +
            ["-c", src, "-o", obj])
        objs.append(obj)
    libs = ["libmacos.a", "libc.a"] if libc else []
    if cxxlib:
        libs = list(cxxlib.LIBS) + libs
    if libc and a.console == "window":
        libs.insert(0, "libmacconsole.a")
    if libc and a.main_task and cpu == "ppc":
        libs.insert(0, "libmactask.a")
    if a.runtime:
        libs.append("libmacrt.a")
    objs += [os.path.join(libdir, n) for n in libs
             if os.path.exists(os.path.join(libdir, n))]
    out = os.path.join(tmp, f"{cpu}.bin") if a.cpu == "fat" else a.output
    args = ["-o", out, "--name", a.name, "--type", a.type] + \
        (["--size", str(a.size)] if a.size is not None else []) + \
        (["--background-only"] if a.background_only else []) + \
        (["--min-size", str(a.min_size)] if a.min_size is not None else []) + \
        (["--stack", str(a.stack)] if a.stack != 0 else []) + \
        (["--stack-paint"] if a.stack_paint else [])
    if cpu == "68k" and a.code_resource:
        # A code resource: start-coderes.S in place of start.S, and the
        # program gives main.
        objs[0] = os.path.join(tmp, "start-coderes.o")
        run(clang + [f"--target={target}", "-c",
                     os.path.join(LINK, "start-coderes.S"), "-o", objs[0]])
        args += ["--code-resource", a.code_resource]
    if cpu == "68k":
        if not link_68k([sys.executable, os.path.join(LINK, "codelink.py"),
                         "--creator", a.creator] + args + objs):
            if large:
                # Large already: what is out of reach is not ours to fix.
                run([sys.executable, os.path.join(LINK, "codelink.py"),
                     "--creator", a.creator] + args + objs)
            print("macapp: 68k code is out of 16-bit reach; compiling "
                  "again with -mcmodel=large", file=sys.stderr)
            return build(cpu, a, clang, tmp, large=True)
    else:
        run([sys.executable, os.path.join(LINK, "peflink.py"),
             "--creator", a.creator] + (["--carbon"] if a.carbon else []) +
            (["--entry", "__crt_main"] if libc else []) + args + objs)
    return out


def main():
    """Read the command line and build the application."""
    argv = sys.argv[1:]
    cflags = []
    if "--" in argv:
        i = argv.index("--")
        argv, rest = argv[:i], argv[i + 1:]
        # Flags start with "-"; the rest are sources.
        cflags = [x for x in rest if x.startswith("-")]
        argv += [x for x in rest if not x.startswith("-")]
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("sources", nargs="+")
    ap.add_argument("-o", dest="output", required=True)
    ap.add_argument("--cpu", choices=["fat", "68k", "ppc"], default="fat")
    ap.add_argument("--name")
    ap.add_argument("--creator", default="????")
    ap.add_argument("--size", type=int, default=None,
                    help="memory partition in KiB (default: the linker's, "
                    "from the C library's memory plan: at least 1024 for "
                    "68k and 2048 for PowerPC)")
    ap.add_argument("--min-size", type=int,
                    help="minimum memory partition in KiB (default --size)")
    ap.add_argument("--stack", type=int, default=0,
                    help="the main thread's stack in bytes (C library)")
    ap.add_argument("--stack-paint", action="store_true",
                    help="fill the stacks with a pattern at their start, "
                    "for __mac_stack_peak (C library)")
    ap.add_argument("--lib", default=os.path.join(SDK, "lib"),
                    help="where runtime/build.sh put the runtime library")
    ap.add_argument("--no-runtime", dest="runtime", action="store_false",
                    help="do not link the runtime library")
    ap.add_argument("--no-libc", dest="libc", action="store_false",
                    help="do not use the C library")
    ap.add_argument("--console", choices=["file", "window"], default="file",
                    help="the C library's console: files next to the "
                    "program, or a window")
    ap.add_argument("--main-task", action="store_true",
                    help="run main in a preemptive Multiprocessing "
                    "Services task (PowerPC, for command-line tools: main "
                    "must not call the Toolbox)")
    ap.add_argument("--type", default="APPL",
                    help="file type (default APPL)")
    ap.add_argument("--background-only", action="store_true",
                    help="a faceless background application "
                    "(onlyBackground in the SIZE resource)")
    ap.add_argument("--code-resource", metavar="TYPE,ID",
                    help="68k: make one code resource of this type and ID "
                    "instead of an application (see start-coderes.S)")
    ap.add_argument("--stdlib", choices=sorted(CXX_LIBRARIES),
                    help="the C++ library (default: libc++ when "
                    "runtime/build-libcxx.sh has made it, else libstdc++)")
    ap.add_argument("--large", action="store_true",
                    help="68k: compile with -mcmodel=large from the start")
    ap.add_argument("--carbon", action="store_true",
                    help="PowerPC: import from CarbonLib first")
    a = ap.parse_args(argv)
    a.cflags = cflags
    a.name = a.name or os.path.splitext(os.path.basename(a.output))[0]
    if a.code_resource and a.cpu != "68k":
        sys.exit("macapp: --code-resource needs --cpu 68k")
    if a.cpu == "fat" and any(s.endswith((".o", ".a")) for s in a.sources):
        sys.exit("macapp: objects are for one CPU; use --cpu 68k or ppc")
    clang = shlex.split(os.environ.get("CLANG", "clang"))
    with tempfile.TemporaryDirectory() as tmp:
        if a.cpu != "fat":
            build(a.cpu, a, clang, tmp, a.large)
            return
        m68k = build("68k", a, clang, tmp, a.large)
        ppc = build("ppc", a, clang, tmp)
        run([sys.executable, os.path.join(LINK, "fatlink.py"), "-o",
             a.output, "--name", a.name, m68k, ppc])


if __name__ == "__main__":
    main()
