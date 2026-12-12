#!/usr/bin/env python3
"""Count NV2A push-buffer writers in the MOH XBE (ADR-0001 method).

Usage:
    python3 count_pushbuffer_writers.py <extracted-recompilation-dir>

The <extracted-recompilation-dir> is the private recompilation package
(recompilation.zip from the private generated-code repo), extracted locally.
It is NEVER committed to this repository: it contains generated game code
derived from the Xbox DEFAULT.XBE.

What it counts (Playbook cap. 1, ADR 0007 method):
  * distinct .text functions calling ANY function inside the D3D section
    (0x002D8280-0x002DBD48) -- API callers;
  * distinct .text functions calling D3D_MakeRequestedSpace (sub_002D9DC0,
    confirmed by its body: pb_put in MEM32(0x2E9550), pb_limit in
    MEM32(0x2E9554), writes the 2-dword method header) -- inline writers;
  * distinct .text functions reading the global D3D device pointer
    (0x002E9548) directly.

Inputs: disasm/functions.json, disasm/xrefs.json from the package.
Results recorded in ADR-0001 (2026-12-06): 117 API callers, 17
MakeRequestedSpace callers (71 call sites), 0 direct device-pointer
readers. Re-run to verify, or after any re-lift.
"""
import json
import sys
import bisect
import collections

D3D_LO, D3D_HI = 0x002D8280, 0x002D8280 + 80568
TEXT_LO, TEXT_HI = 0x00011000, 0x002D8280
DEV_PTR = 0x002E9548
MAKE_REQUESTED_SPACE = 0x002D9DC0


def va(s):
    return int(s, 16)


def main(root):
    funcs = json.load(open(f"{root}/disasm/functions.json"))
    xrefs = json.load(open(f"{root}/disasm/xrefs.json"))
    ranges = sorted(
        (va(f["start"]), va(f["end"]) if "end" in f else va(f["start"]) + f.get("size", 0), f["start"])
        for f in funcs
        if "start" in f
    )
    starts = [r[0] for r in ranges]

    def containing(addr):
        i = bisect.bisect_right(starts, addr) - 1
        if i < 0:
            return None
        lo, hi, name = ranges[i]
        return name if lo <= addr < hi else None

    api_callers = set()
    mrs_callers = set()
    mrs_sites = 0
    dev_readers = set()
    for x in xrefs:
        f, t = va(x["from"]), va(x["to"])
        if not (TEXT_LO <= f < TEXT_HI):
            continue
        cf = containing(f)
        if cf is None:
            continue
        if x["type"] == "call" and D3D_LO <= t < D3D_HI:
            api_callers.add(cf)
            if t == MAKE_REQUESTED_SPACE:
                mrs_callers.add(cf)
                mrs_sites += 1
        if t == DEV_PTR:
            dev_readers.add(cf)

    print(f"API callers (.text -> D3D section): {len(api_callers)}")
    print(f"MakeRequestedSpace callers: {len(mrs_callers)} ({mrs_sites} call sites)")
    print(f"Direct device-pointer readers: {len(dev_readers)}")
    print("MakeRequestedSpace callers:", sorted(mrs_callers))


if __name__ == "__main__":
    if len(sys.argv) != 2:
        print(__doc__)
        sys.exit(2)
    main(sys.argv[1])
