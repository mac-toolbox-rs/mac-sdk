#!/usr/bin/env python3
"""Build the import index that peflink.py uses to find shared libraries.

Each Mac OS shared library (InterfaceLib, MathLib, ...) exports a list of
names. Retro68's ImportLibraries/lib*.a archives hold just those names as
XCOFF symbols: ".Name" (text) for a function's code and "Name" (data) for
its descriptor or for exported data. We only read the names with llvm-nm,
so no code is used from them.

    python3 gen-imports.py LLVM_NM IMPORTLIB_DIR imports.json

The output maps each library to {"func": [...], "data": [...], "weak": bool}.
It also has the libraries of data/opengl-exports.json (OpenGLLibrary and
OpenGLUtility), which tools/gen-gl.py makes from the OpenGL headers:
Retro68 has no import libraries for them.
"""
import json
import os
import subprocess
import sys

# Libraries that not every System has, imported weakly although their
# import libraries do not say so. A program examines Gestalt before it
# calls them. ThreadsLib: the Thread Manager, built in from System 7.5.
# MPLibrary: Multiprocessing Services (version 2 is part of Mac OS 8.6
# and later). DriverServicesLib: from System 7.5.2, on PCI Power Macs
# only; it exports UpTime. The address of a weak function that the
# Code Fragment Manager did not find is 0: test it before the first call.
ALSO_WEAK = {"ThreadsLib", "MPLibrary", "DriverServicesLib"}

nm, src, out = sys.argv[1:4]
libs = {}
for fn in sorted(os.listdir(src)):
    if not (fn.startswith("lib") and fn.endswith(".a")):
        continue
    text = subprocess.run([nm, os.path.join(src, fn)], check=True,
                          capture_output=True, encoding="mac_roman").stdout
    member, funcs, data = None, set(), set()
    for line in text.splitlines():
        if line.endswith(".o:"):
            member = line[:-3]
            continue
        parts = line.split()
        if len(parts) != 3:
            continue
        kind, name = parts[1], parts[2]
        if kind == "T" and name.startswith("."):
            funcs.add(name[1:])
        elif kind == "D":
            data.add(name)
    # MakeImport marks a library to import weakly with a "__weak" suffix.
    name = member or fn[3:-2]
    weak = name.endswith("__weak")
    if weak:
        name = name[:-6]
    libs[name] = {"func": sorted(funcs), "data": sorted(data - funcs),
                  "weak": weak or name in ALSO_WEAK}

# The OpenGL libraries, from tools/gen-gl.py.
extra = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..",
                     "data", "opengl-exports.json")
if os.path.exists(extra):
    libs.update(json.load(open(extra, encoding="utf-8")))

with open(out, "w", encoding="utf-8") as f:
    json.dump(libs, f, separators=(",", ":"), sort_keys=True)
print(f"{len(libs)} libraries, "
      f"{sum(len(v['func']) + len(v['data']) for v in libs.values())} names")
