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
    ap.add_argument("--size", type=whole_number, default=None,
                    help=f"memory partition in KiB, the SIZE resource's "
                    f"preferred size (default: what the C library's memory "
                    f"plan needs, at least {default_kb})")
    ap.set_defaults(size_default=default_kb)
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
    add_pool_arguments(ap)


def finish_memory_arguments(a):
    """After parsing: note whether --size was given, and give it its
    default when not."""
    a.size_given = a.size is not None
    if a.size is None:
        a.size = a.size_default


# The C library's memory configuration (runtime/libc/include/macmem.h):
# struct __mac_memory_config, 48 bytes, big-endian.
MEM_CONFIG = "__mac_memory_config"
MEM_MAGIC = 0x4D454D43
MEM_FORMAT = ">IHHIIIHHIIII8x"
MEM_BYTES = 48
MEMC_FLAGS = {"pool-fixed": 0x0001, "no-overflow": 0x0002,
              "strict-threads": 0x0004, "no-alert": 0x0008, "report": 0x0010}
# Written by the linker, not given: threads (proxies) was declared, so the
# C library makes them at start-up. Without it they are made when first
# needed, and the plan's count only reserves their room in the SIZE.
MEMC_THREADS_SET = 0x0020
MEMC_PROXIES_SET = 0x0040
MEMC_DECLARED = 0x4000
MEMC_LINKED = 0x8000
MEMC_AUTO = 0xFFFF
KIB = 1024

# The defaults (bytes) and the costs the partition must cover, per CPU: the
# reference for every linker (macres.py, mac_link.py and the toolchain's
# driver only pass options through; the lld flavours compute the same).
# sys: what the System takes of the partition before main; per_stack: a
# thread stack's overhead beyond its size (MPLibrary about 2.9 KB, the
# Thread Manager about 2 KB on PowerPC and 10 KB for 68k under Mac OS 9).
MEM_DEFAULTS = {
    "ppc": {"pool": 512 * KIB, "pool_min": 128 * KIB, "toolbox": 128 * KIB,
            "threads": 4, "proxies": 2, "per_stack": 4096, "sys": 96 * KIB,
            "size": 2048},
    "68k": {"pool": 192 * KIB, "pool_min": 64 * KIB, "toolbox": 64 * KIB,
            "threads": 2, "proxies": 0, "per_stack": 10240, "sys": 16 * KIB,
            "size": 1024},
}
THREAD_STACK = 64 * KIB
PROXY_COST = 51200
MARGIN = 32 * KIB
MAIN_STACK = 64 * KIB

# (field, option, environment variable, unit): KiB for sizes, plain counts.
MEM_OPTIONS = [
    ("pool", "--pool", "MAC_POOL", KIB),
    ("pool_min", "--pool-min", "MAC_POOL_MIN", KIB),
    ("toolbox", "--toolbox", "MAC_TOOLBOX", KIB),
    ("threads", "--threads", "MAC_THREADS", 1),
    ("thread_stack", "--thread-stack", "MAC_THREAD_STACK", KIB),
    ("proxies", "--proxies", "MAC_PROXIES", 1),
    ("overflow_max", "--overflow-max", "MAC_OVERFLOW_MAX", KIB),
]


def add_pool_arguments(ap):
    """Add the options of the C library's memory plan (macmem.h)."""
    for field, opt, env, unit in MEM_OPTIONS:
        what = "KiB" if unit == KIB else "count"
        ap.add_argument(opt, dest="mem_" + field, type=whole_number,
                        help=f"{field.replace('_', ' ')} ({what}; also "
                        f"{env})")
    ap.add_argument("--mem-flags", default=None,
                    help="comma-separated: " + ", ".join(MEMC_FLAGS) +
                    " (also MAC_MEM_FLAGS)")
    ap.add_argument("--program-size", default=None,
                    help=argparse_suppress())


def argparse_suppress():
    import argparse
    return argparse.SUPPRESS


def read_memory_config(image, at):
    """Give the fields of the structure at offset at of image as a dict."""
    (magic, version, flags, pool, pool_min, toolbox, threads, proxies,
     thread_stack, overflow_max, size_kb, min_kb) = struct.unpack_from(
         MEM_FORMAT, image, at)
    if magic != MEM_MAGIC:
        raise ValueError(f"{MEM_CONFIG} does not start with its magic number")
    return dict(version=version, flags=flags, pool=pool, pool_min=pool_min,
                toolbox=toolbox, threads=threads, proxies=proxies,
                thread_stack=thread_stack, overflow_max=overflow_max,
                size_kb=size_kb, min_kb=min_kb)


def memory_config_bytes(m):
    """The 48 bytes of a resolved plan (memory_plan's result)."""
    return struct.pack(MEM_FORMAT, MEM_MAGIC, 1, m["flags"], m["pool"],
                       m["pool_min"], m["toolbox"], m["threads"],
                       m["proxies"], m["thread_stack"], m["overflow_max"],
                       m["size_kb"], m["min_kb"])


def _round16(n):
    return align_up(n, 16 * KIB) // KIB


def memory_plan(cpu, config, options, env, image_bytes, stack, has_threads,
                size=None, min_size=None, program_size=None):
    """Resolve the memory plan and the SIZE resource.

    cpu: "ppc" or "68k". config: the program's structure (read_memory_config)
    or None. options: {field: value in its unit} given on the command line;
    env: the environment (a dict). image_bytes: what check_memory counts.
    stack: --stack (0: the default). has_threads: pthread_create is in the
    image. size, min_size: --size and --min-size in KiB, or None.
    program_size: (preferred, minimum) KiB of a SIZE -1 resource that the
    program defines itself, or None.

    Gives a dict: the resolved fields, flags, size_kb and min_kb, need_kb and
    need_min_kb, "notes" (a list of text) and "error" (text or None).
    Precedence: option, then environment, then the program's structure,
    then the defaults."""
    d = MEM_DEFAULTS[cpu]
    cfg = config or {}
    flags = cfg.get("flags", 0) & ~(MEMC_LINKED | MEMC_THREADS_SET |
                                    MEMC_PROXIES_SET)
    declared = bool(flags & MEMC_DECLARED)
    got = {}
    for field, _opt, var, unit in MEM_OPTIONS:
        v = options.get(field)
        if v is None and env.get(var, "") != "":
            try:
                v = int(env[var])
            except ValueError:
                return {"error": f"{var}={env[var]!r}: give a whole number"}
            if v < 0:
                return {"error": f"{var}={env[var]!r}: give a whole number"}
        if v is not None:
            got[field] = v * unit
            declared = True
    for name in filter(None, (env.get("MAC_MEM_FLAGS", "") if
                              options.get("mem_flags") is None else
                              options.get("mem_flags")).split(",")):
        name = name.strip()
        if name not in MEMC_FLAGS:
            return {"error": f"memory flag {name!r}: give "
                    + ", ".join(MEMC_FLAGS)}
        flags |= MEMC_FLAGS[name]

    # An option, a variable or the structure that gives a field its "the
    # default" value (0 for the sizes, 0xFFFF for the counts) gets the
    # default: the C library reads a size of 0 as the default too (pool.c,
    # __mac_mem_plan), so the partition must be computed with it, not with
    # 0. A count given as 0 stays 0.
    def pick(field, default, auto=0):
        v = got[field] if field in got else cfg.get(field, auto)
        if v == auto and (field not in got or auto == 0):
            return default
        return v

    pool = pick("pool", d["pool"]) & ~7
    toolbox = pick("toolbox", d["toolbox"])
    thread_stack = pick("thread_stack", THREAD_STACK)
    threads = pick("threads", d["threads"] if has_threads else 0, MEMC_AUTO)
    if "threads" in got or cfg.get("threads", MEMC_AUTO) != MEMC_AUTO:
        flags |= MEMC_THREADS_SET
    if threads > 0xFFFE:
        return {"error": f"--threads {threads}: at most 65534"}
    proxies = pick("proxies", d["proxies"] if threads else 0, MEMC_AUTO)
    if "proxies" in got or cfg.get("proxies", MEMC_AUTO) != MEMC_AUTO:
        flags |= MEMC_PROXIES_SET
    if cpu == "68k":
        proxies = 0
        flags &= ~MEMC_PROXIES_SET
    if proxies > 0xFFFE:
        return {"error": f"--proxies {proxies}: at most 65534"}
    pool_min = pick("pool_min", 0)
    if not pool_min:
        pool_min = max(pool // 4, 64 * KIB)
    pool_min = min(pool_min, pool) & ~7
    overflow_max = pick("overflow_max", 0)
    if overflow_max >= 0xFFFFFC00:
        overflow_max = 0xFFFFFFFF
    if thread_stack and thread_stack < 16 * KIB:
        return {"error": f"--thread-stack {thread_stack // KIB}: at least 16 KiB"}
    main_stack = stack or MAIN_STACK

    def need(p):
        return (d["sys"] + image_bytes + main_stack + p + toolbox +
                threads * (thread_stack + d["per_stack"]) +
                proxies * PROXY_COST + MARGIN)
    need_kb, need_min_kb = _round16(need(pool)), _round16(need(pool_min))
    notes, error = [], None
    if declared:
        flags |= MEMC_DECLARED
        pref = size if size is not None else need_kb
        least = min_size if min_size is not None else (
            need_min_kb if size is None else min(need_min_kb, pref))
        if size is not None and size < need_min_kb:
            error = (f"--size {size}: the declared memory needs a partition "
                     f"of at least {need_min_kb} KiB (pool "
                     f"{pool_min // KIB} KiB at the least)")
        elif min_size is not None and min_size < need_min_kb:
            error = (f"--min-size {min_size}: the declared memory needs a "
                     f"partition of at least {need_min_kb} KiB")
    else:
        pref = size if size is not None else max(need_kb, d["size"])
        least = min_size if min_size is not None else pref
        if least < need_min_kb:
            notes.append(f"a partition of {least} KiB is below the "
                         f"{need_min_kb} KiB the C library's pool of "
                         f"{pool_min // KIB} KiB needs; the pool shrinks "
                         "to fit")
    if program_size is not None:
        pref, least = program_size
        if least < need_min_kb:
            notes.append(f"the program's own SIZE resource asks for "
                         f"{least} KiB, below the {need_min_kb} KiB its "
                         "memory plan needs")
        error = None
    return dict(flags=flags | MEMC_LINKED, pool=pool, pool_min=pool_min,
                toolbox=toolbox, threads=threads, proxies=proxies,
                thread_stack=thread_stack, overflow_max=overflow_max,
                size_kb=pref, min_kb=least, need_kb=need_kb,
                need_min_kb=need_min_kb, notes=notes, error=error)


def memory_options_of(a):
    """The memory-plan options given on a linker's command line, as
    memory_plan takes them."""
    out = {}
    for field, _opt, _env, _unit in MEM_OPTIONS:
        v = getattr(a, "mem_" + field, None)
        if v is not None:
            out[field] = v
    out["mem_flags"] = getattr(a, "mem_flags", None)
    return out


def parse_program_size(text):
    """--program-size PREF,MIN (KiB) as a tuple, or None."""
    if not text:
        return None
    p, _, m = text.partition(",")
    return int(p), int(m or p)


def apply_memory_plan(a, cpu, image, at, image_bytes, has_threads, tool,
                      object_size=None):
    """Resolve the plan for linker arguments a, write it into image (a
    bytearray) at offset at (None: the program has no C library), and set
    a.size and a.min_size to the SIZE resource's. object_size: the bytes
    the program's structure takes (its symbol's size), when known. Gives
    the plan, or raises ValueError. Notes go to stderr."""
    import sys
    if at is None:
        return None             # no C library: the SIZE stays as given
    have = max(len(image) - at, 0)
    if object_size is not None:
        have = min(have, object_size)
    if have < 4 or struct.unpack_from(">I", image, at)[0] != MEM_MAGIC:
        raise ValueError(f"{MEM_CONFIG} does not start with its magic number")
    # The linker writes all of it back: a smaller object (an older or
    # hand-written definition) would have the bytes after it overwritten.
    if have < MEM_BYTES:
        raise ValueError(f"{MEM_CONFIG} is {have} bytes; the C library's "
                         f"structure (macmem.h) is {MEM_BYTES}")
    config = read_memory_config(image, at)
    explicit_size = a.size if getattr(a, "size_given", True) else None
    m = memory_plan(cpu, config, memory_options_of(a), dict(os.environ),
                    image_bytes, a.stack, has_threads,
                    size=explicit_size, min_size=a.min_size,
                    program_size=parse_program_size(
                        getattr(a, "program_size", None)))
    if m.get("error"):
        raise ValueError(m["error"])
    for n in m["notes"]:
        print(f"{tool}: note: {n}", file=sys.stderr)
    image[at:at + MEM_BYTES] = memory_config_bytes(m)
    a.size, a.min_size = m["size_kb"], m["min_kb"]
    return m


def check_memory(a, image_bytes, tool, what_image="the program"):
    """Stop with a message when the partition and stack options cannot
    work: give the error text, or None.

    image_bytes is what the program itself takes of the partition: on 68k
    the whole image (the CODE resources are loaded into the application
    heap), on PowerPC only the data section (codelink and peflink say
    which). Measured under Mac OS 9.2.1 (QEMU): a PowerPC program's code
    and data lie inside the application heap zone, and the Process Manager
    enlarges the zone by about the container's size, so that the free
    memory at entry is about the SIZE whatever the program's size (a 2048
    KiB partition gave 2.0 to 2.05 MB free for containers of 82 to 569 KB;
    hello, 222 KB of code and 56 KB of data, runs in 160 KiB). The data
    section is still counted, to be safe on Systems not measured. The
    default stack (no --stack) is not counted: the C library's start-up
    takes at most a quarter of the room for it, so it always fits. The
    memory plan (memory_plan) adds the pool and the rest and may make the
    SIZE bigger; this check stays the hard limit."""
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
