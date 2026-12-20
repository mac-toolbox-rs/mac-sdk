#!/usr/bin/env python3
"""Show the memory settings a linked application carries, and check them.

    meminfo.py [--json] [--expect-size KB] [--expect-min KB] [--expect-linked] APP.bin ...

For each MacBinary file: the SIZE resource (preferred and minimum partition),
the cfrg's appStackSize (PowerPC), the C library's __mac_stack_config
(macstack.h) and __mac_memory_config (macmem.h: 'MEMC', the pool, the Toolbox
reserve, the threads and proxies, and the SIZE the linker computed), found by
their magic numbers in the data fork (PowerPC: the PEF data section is stored
unpacked; a read-only definition lies in the code section, also unpacked) or
in the CODE resources (68k). A structure counts only when its version is 1
(the magic number also occurs as a constant in the code). Exit status 1 when
an --expect-... check fails."""
import argparse
import json
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "link"))
import macres  # noqa: E402

FLAG_NAMES = dict((v, k) for k, v in macres.MEMC_FLAGS.items())
FLAG_NAMES[macres.MEMC_DECLARED] = "declared"
FLAG_NAMES[macres.MEMC_LINKED] = "linked"
FLAG_NAMES[macres.MEMC_THREADS_SET] = "threads-set"
FLAG_NAMES[macres.MEMC_PROXIES_SET] = "proxies-set"


def find_configs(blobs):
    hits = []
    for blob in blobs:
        at = blob.find(b"MEMC")
        while at >= 0:
            # version 1, only known flags, the reserved words zero: the
            # magic alone also occurs in code that compares it
            if at + macres.MEM_BYTES <= len(blob) and \
                    struct.unpack_from(">H", blob, at + 4)[0] == 1 and \
                    not struct.unpack_from(">H", blob, at + 6)[0] & 0x3FE0 and \
                    blob[at + 40:at + 48] == bytes(8):
                hits.append(macres.read_memory_config(blob, at))
            at = blob.find(b"MEMC", at + 1)
    return hits


def describe(path):
    _, _, _, data, rsrc = macres.read_macbinary(open(path, "rb").read())
    res = macres.read_resource_fork(rsrc)
    got = {"file": path}
    for t, i, b in res:
        if t == b"SIZE" and i == -1:
            fl, pref, least = struct.unpack(">HII", b[:10])
            got["size_flags"], got["size"], got["min"] = fl, pref // 1024, least // 1024
        elif t == b"cfrg":
            got["cfrg_stack"] = struct.unpack_from(">I", b, 48)[0]
    blobs = [data] + [b for t, i, b in res if t == b"CODE"]
    cfgs = find_configs(blobs)
    if len(cfgs) == 1:
        got["memory"] = cfgs[0]
    elif cfgs:
        got["memory_ambiguous"] = cfgs
    return got


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("apps", nargs="+")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--expect-size", type=int)
    ap.add_argument("--expect-min", type=int)
    ap.add_argument("--expect-linked", action="store_true",
                    help="the structure has MEMC_LINKED and the SIZE it records "
                    "is the SIZE resource's")
    a = ap.parse_args()
    bad = 0
    for path in a.apps:
        g = describe(path)
        if a.json:
            print(json.dumps(g))
        else:
            line = f"{path}: SIZE {g.get('size', '?')}/{g.get('min', '?')} KiB"
            if "size_flags" in g:
                line += f" flags {g['size_flags']:#06x}"
            m = g.get("memory")
            if m:
                names = [n for v, n in sorted(FLAG_NAMES.items()) if m["flags"] & v]
                line += (f"; pool {m['pool'] // 1024} K (min {m['pool_min'] // 1024} K),"
                         f" toolbox {m['toolbox'] // 1024} K, threads {m['threads']}"
                         f" x {m['thread_stack'] // 1024} K, proxies {m['proxies']},"
                         f" overflow max {m['overflow_max']}, recorded SIZE"
                         f" {m['size_kb']}/{m['min_kb']}, flags {','.join(names) or '0'}")
            else:
                line += "; no memory configuration" + (
                    " (ambiguous)" if "memory_ambiguous" in g else "")
            print(line)
        for key, want in (("size", a.expect_size), ("min", a.expect_min)):
            if want is not None and g.get(key) != want:
                print(f"  expected {key} {want}, found {g.get(key)}")
                bad += 1
        if a.expect_linked:
            m = g.get("memory")
            if not m or not m["flags"] & macres.MEMC_LINKED or \
                    (m["size_kb"], m["min_kb"]) != (g.get("size"), g.get("min")):
                print("  expected a linked memory configuration matching the SIZE resource")
                bad += 1
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
