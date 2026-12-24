#!/usr/bin/env python3
"""Make a file for pef-ld's --segment-order from the traces of a program.

    python3 tools/link/segment-order.py MAP TRACE... > order.txt

MAP is what --map wrote when the program was linked with --segment-trace, and
each TRACE a file that the program wrote (MAC_SEGMENT_TRACE=FILE, with
MAC_MEMORY_REPORT=1 in its environment), of a different use of the program. The
functions that every trace has come first, in the order of their first call.
Then come those of all traces but one, and so on: functions that the same
traces have are together, so that a use of the program loads little that only
another one needs.

Copyright (C) clang-retro contributors.
SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
"""
import bisect
import sys


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    segments = {}
    with open(sys.argv[1], encoding="utf-8", errors="replace") as f:
        for line in f:
            if line.startswith("seg"):
                segment, address, size, name = line.split(" ")[:4]
                segments.setdefault(int(segment[3:]), []).append((int(address, 16), int(size, 16), name))
    for csects in segments.values():
        csects.sort()
    sizes, users, first = {}, {}, {}
    for number, path in enumerate(sys.argv[2:]):
        with open(path, "rb") as f:
            for line in f.read().replace(b"\r", b"\n").split(b"\n"):
                if not line:
                    continue
                segment, offset = line.split()
                csects, offset = segments[int(segment)], int(offset, 16)
                address, size, name = csects[bisect.bisect_right(csects, (offset, 1 << 32, "")) - 1]
                if not address <= offset < address + size:
                    sys.exit(f"{path}: segment {int(segment)} has no function at {offset:x}: another program's map?")
                sizes[name] = size
                users[name] = users.get(name, 0) | 1 << number
                first.setdefault(name, len(first))
    for name in sorted(sizes, key=lambda n: (-users[n].bit_count(), users[n], first[n])):
        print(name)
    print(f"{len(sizes)} functions, {sum(sizes.values())} bytes", file=sys.stderr)

if __name__ == "__main__":
    main()
