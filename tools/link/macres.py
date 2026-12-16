"""Mac resource forks and MacBinary files, shared by peflink and codelink."""
import os
import struct
import time


def align_up(x, a):
    return (x + a - 1) & ~(a - 1)


def pstr(s):
    b = s.encode("mac_roman")
    return bytes([len(b)]) + b


def cfrg(name, stack=0):
    """Make a 'cfrg' resource for an application in the data fork. stack is
    the member's appStackSize in bytes, 0 for the System's default (measured
    under Mac OS 9.2.1: the stack is appStackSize + 16 KiB, or 40 KiB with
    0)."""
    head = struct.pack(">IIHHIIIIHH", 0, 0, 0, 1, 0, 0, 0, 0, 0, 1)
    nm = pstr(name)
    size = align_up(42 + len(nm), 4)
    member = struct.pack(">4sHBBIIIHBBIIIHHH", b"pwpc", 0, 0, 0, 0, 0,
                         stack, 0, 1, 1, 0, 0, 0, 0, 0, size) + nm
    return head + member + bytes(size - len(member))


def size_res(kb, background_only=False, min_kb=None):
    """Make a 'SIZE' resource: the flags and a partition of kb KiB
    (preferred) and min_kb KiB (minimum; the same as kb when None).

    The flags are canBackground, doesActivateOnFGSwitch, is32BitCompatible
    and isHighLevelEventAware. With background_only, onlyBackground is
    set too: the application has no user interface (a faceless
    background application)."""
    flags = 0x1000 | 0x0800 | 0x0080 | 0x0040
    if background_only:
        flags |= 0x0400
    if min_kb is None:
        min_kb = kb
    return struct.pack(">HII", flags, kb * 1024, min_kb * 1024)


# The C library's stack configuration (runtime/libc/include/macstack.h):
# struct __mac_stack_config { magic 'STAK', size, flags }.
STACK_CONFIG = "__mac_stack_config"
STACK_MAGIC = 0x5354414B
STACK_PAINT = 1
STACK_MIN = 16 * 1024
# What the heap keeps at the least, as the C library's start-up does.
MIN_HEAP = 32 * 1024


def whole_number(text):
    """An argparse type: a whole number, 0 or more."""
    try:
        v = int(text)
    except ValueError:
        v = -1
    if v < 0:
        import argparse
        raise argparse.ArgumentTypeError(f"{text!r}: give a whole number, "
                                         "0 or more")
    return v


def add_memory_arguments(ap, default_kb):
    """Add the options for the partition and the stack to an argparse
    parser (codelink.py, peflink.py)."""
    ap.add_argument("--size", type=whole_number, default=default_kb,
                    help=f"memory partition in KiB, the SIZE resource's "
                    f"preferred size (default {default_kb})")
    ap.add_argument("--min-size", type=whole_number,
                    help="the SIZE resource's minimum partition in KiB "
                    "(default: --size)")
    ap.add_argument("--stack", type=whole_number, default=0,
                    help="the main thread's stack in bytes (default: the "
                    "C library's, 64 KiB); the C library's start-up sets "
                    "it")
    ap.add_argument("--stack-paint", action="store_true",
                    help="have the C library paint every stack at its "
                    "start, so that __mac_stack_peak can measure it")


def check_memory(a, image_bytes, tool, what_image="the program"):
    """Stop with a message when the partition and stack options cannot
    work: give the error text, or None.

    image_bytes is what the program itself takes of the partition: on 68k
    the whole image (the CODE resources are loaded into the application
    heap), on PowerPC only the data section (codelink and peflink say
    which). Measured under Mac OS 9.2.1: hello for PowerPC, 222 KB of code
    and 56 KB of data, runs in a 160 KiB partition, and a 1024 KiB
    partition gives a 1,148 KB heap: the Process Manager loads or maps the
    code outside the SIZE partition. Whether the data section is inside it
    was not measured; it is counted, to be safe. The default stack (no --stack) is not
    counted: the C library's start-up takes at most a quarter of the room
    for it, so it always fits."""
    if a.size <= 0:
        return f"--size {a.size}: the partition must be at least 1 KiB"
    if a.min_size is not None and not 0 < a.min_size <= a.size:
        return (f"--min-size {a.min_size}: the minimum partition must be "
                f"from 1 to --size ({a.size}) KiB")
    if a.stack < 0 or (a.stack and a.stack < STACK_MIN):
        return (f"--stack {a.stack}: the stack must be at least "
                f"{STACK_MIN} bytes")
    least = a.min_size or a.size
    need = image_bytes + a.stack + MIN_HEAP
    if need > least * 1024:
        what = f"the stack ({a.stack} bytes) and " if a.stack else ""
        return (f"a partition of {least} KiB cannot hold {what_image} "
                f"({image_bytes} bytes), {what}{MIN_HEAP // 1024} KiB of "
                f"heap: give --size (and --min-size) of at least "
                f"{-(-need // 1024)} KiB" + (", or a smaller --stack"
                                            if a.stack else ""))
    return None


def patch_stack_config(image, at, a, tool):
    """Write --stack and --stack-paint into the C library's
    __mac_stack_config at offset at of image (a bytearray)."""
    if image[at:at + 4] != struct.pack(">I", STACK_MAGIC):
        raise ValueError(f"{STACK_CONFIG} does not start with its magic "
                         f"number")
    flags = STACK_PAINT if a.stack_paint else 0
    struct.pack_into(">II", image, at + 4, a.stack, flags)


def file_type(text):
    """Give a four-character code (a file type or a creator) as 4 bytes."""
    return text.encode("mac_roman")[:4].ljust(4)


def resource_fork(resources):
    """resources: list of (type, id, bytes)."""
    data = bytearray()
    refs = {}
    for rtype, rid, body in resources:
        refs.setdefault(rtype, []).append((rid, len(data)))
        data += struct.pack(">I", len(body)) + body
    types = list(refs)
    tlist = bytearray(struct.pack(">H", len(types) - 1))
    reflists = bytearray()
    ref_base = 2 + 8 * len(types)
    for t in types:
        tlist += struct.pack(">4sHH", t, len(refs[t]) - 1,
                             ref_base + len(reflists))
        for rid, off in refs[t]:
            reflists += struct.pack(">hhII", rid, -1, off & 0xFFFFFF, 0)
    rmap = bytearray(28) + tlist + reflists
    data_off, map_off = 256, 256 + len(data)
    struct.pack_into(">HH", rmap, 24, 28, len(rmap))
    header = struct.pack(">IIII", data_off, map_off, len(data), len(rmap))
    rmap[:16] = header
    return header + bytes(240) + bytes(data) + bytes(rmap)


def crc16_xmodem(b):
    crc = 0
    for x in b:
        crc ^= x << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) if crc & 0x8000 else crc << 1
            crc &= 0xFFFF
    return crc


def macbinary(name, ftype, creator, dfork, rfork):
    """Return a MacBinary II file. The creation and modification dates
    are the time now, or SOURCE_DATE_EPOCH (seconds since 1970) when it
    is set, so that two builds of the same input can be the same."""
    h = bytearray(128)
    nm = name.encode("mac_roman")[:63]
    h[1] = len(nm)
    h[2:2 + len(nm)] = nm
    h[65:69], h[69:73] = ftype, creator
    now = int(os.environ.get("SOURCE_DATE_EPOCH") or time.time()) + 2082844800  # since 1904
    struct.pack_into(">II", h, 83, len(dfork), len(rfork))
    struct.pack_into(">II", h, 91, now & 0xFFFFFFFF, now & 0xFFFFFFFF)
    h[122] = h[123] = 129
    struct.pack_into(">H", h, 124, crc16_xmodem(h[:124]))

    def pad(b):
        return b + bytes(align_up(len(b), 128) - len(b))
    return bytes(h) + pad(dfork) + pad(rfork)


def read_macbinary(blob):
    """Return (name, type, creator, data fork, resource fork)."""
    n = blob[1]
    name = blob[2:2 + n].decode("mac_roman")
    dl, rl = struct.unpack_from(">II", blob, 83)
    roff = 128 + align_up(dl, 128)
    return name, blob[65:69], blob[69:73], blob[128:128 + dl], \
        blob[roff:roff + rl]


def read_resource_fork(rsrc):
    """Return [(type, id, bytes)] for every resource in a resource fork."""
    if len(rsrc) < 16:
        return []
    data_off, map_off = struct.unpack_from(">II", rsrc, 0)
    tlist = map_off + struct.unpack_from(">H", rsrc, map_off + 24)[0]
    out = []
    for i in range(struct.unpack_from(">H", rsrc, tlist)[0] + 1):
        rtype, count, refoff = struct.unpack_from(">4sHH", rsrc,
                                                  tlist + 2 + 8 * i)
        for j in range(count + 1):
            rid, _, ao = struct.unpack_from(">hhI", rsrc,
                                            tlist + refoff + 12 * j)
            off = data_off + (ao & 0xFFFFFF)
            n = struct.unpack_from(">I", rsrc, off)[0]
            out.append((rtype, rid, rsrc[off + 4:off + 4 + n]))
    return out
