#!/usr/bin/env python3
"""shared-segments.py PROGRAM.bin

Marks a PowerPC program (MacBinary) that `pef-ld --segment-size` linked with this
library, so that posix_spawn need not copy its segments. Mac OS runs a program
file only once, and starts it a second time from a copy in the Temporary Items
folder. The copy of a marked program has only the part in front of the segments,
and loads those from the original (runtime/libc/spawn.c and segment.c): a program
of 150 MB starts itself several times faster. The original must stay where it is
while a copy runs.

The mark is a trailer of the data fork (struct __mac_shared_segments): 'SEGP', the
length of the first part, and room for the copy's note.

Copyright (C) clang-retro contributors.
SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception"""
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import macres

TRAILER = 4 + 4 + 72  # an FSSpec and 2 bytes


def container_end(data):
    """The length of the PEF container at the start of data."""
    if data[:12] != b"Joy!peffpwpc":
        sys.exit("not a PowerPC program")
    sections = struct.unpack_from(">H", data, 32)[0]
    end = 40 + 28 * sections
    for i in range(sections):
        size, offset = struct.unpack_from(">II", data, 40 + 28 * i + 16)
        end = max(end, offset + size)
    return end


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    with open(sys.argv[1], "rb") as f:
        name, kind, creator, data, fork = macres.read_macbinary(f.read())
    if data[-TRAILER:-TRAILER + 4] == b"SEGP":
        return
    end = container_end(data)
    after = data.find(b"Joy!peffpwpc", end)
    if after < 0:
        sys.exit("the program has no segments")
    data += bytes(-len(data) % 4) + b"SEGP" + struct.pack(">I", after) + bytes(TRAILER - 8)
    with open(sys.argv[1], "wb") as f:
        f.write(macres.macbinary(name, kind, creator, data, fork))


main()
