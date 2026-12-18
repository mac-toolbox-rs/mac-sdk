#!/usr/bin/env python3
"""Check macres.memory_plan against memory-vectors.json (beside this script): for each vector,
the 48 bytes of __mac_memory_config the linker writes and the SIZE resource's sizes. The same
vectors serve the other implementations of the plan (the toolchain's linker driver passes the
options through; the lld flavours compute the plan themselves): each must give the same bytes.
Exit status 1 on a difference."""
import json
import os
import sys

here = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, here)
import macres  # noqa: E402

bad = 0
vectors = json.load(open(os.path.join(here, "memory-vectors.json")))
for v in vectors:
    r = macres.memory_plan(v["cpu"], v["config"], v["options"], v["env"], v["image_bytes"],
                           v["stack"], v["has_threads"], size=v["size"], min_size=v["min_size"],
                           program_size=tuple(v["program_size"]) if v["program_size"] else None)
    e = v["expect"]
    got = {"error": bool(r.get("error"))}
    if not r.get("error"):
        got.update(struct=macres.memory_config_bytes(r).hex(), size_kb=r["size_kb"],
                   min_kb=r["min_kb"], notes=len(r["notes"]))
    if got != e:
        bad += 1
        print(f"FAIL {v['name']}: expected {e}, got {got}")
print(f"{len(vectors) - bad} of {len(vectors)} memory vectors agree")
sys.exit(1 if bad else 0)
