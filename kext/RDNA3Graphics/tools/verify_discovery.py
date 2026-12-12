#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compare the IP Discovery table RDNA3Graphics.kext read on real hardware with the Linux golden dump.

  verify_discovery.py <kext log with "[RDNA3] IP ..." lines> [golden ip_discovery_summary.txt]

Kext line format (one per IP instance):
  [RDNA3] IP die=0 hw_id=1 inst=0 ver=13.0.0 harvest=0x0 nbase=5 base=0x00016000,0x00DC0000,...

Golden format (Linux amdgpu sysfs ip_discovery dump, one block per attribute):
  === die/<die>/<hw_id>/<instance>/<attr> ===
  <value lines>          (base_addr: one 0x%08X per line; may be empty)

Compared per (die, hw_id, instance): major, minor, revision, num_base_addresses, every base address,
harvest. Instances present on only one side are mismatches. Exit 0 only when MISMATCH == 0 and both sides
parsed at least one instance (an empty or swapped input is a FAIL, never a vacuous match).
Note on harvest: sysfs harvest is derived by amdgpu from driver masks (amdgpu_discovery_get_harvest_info),
the kext reports the blob's harvest nibble; both are compared and any difference is counted.
"""
import os
import re
import sys
from collections import defaultdict

HERE = os.path.dirname(os.path.abspath(__file__))
DEFAULT_GOLDEN = os.path.normpath(os.path.join(HERE, "../../../golden-dump/ip_discovery_summary.txt"))

KEXT_RE = re.compile(
    r"\[RDNA3\] IP die=(\d+) hw_id=(\d+) inst=(\d+) ver=(\d+)\.(\d+)\.(\d+) harvest=0x([0-9A-Fa-f]+) "
    r"nbase=(\d+) base=([0-9A-Fa-fx,]*)")
HDR_RE = re.compile(r"^=== die/(\d+)/(\d+)/(\d+)/(\w+) ===$")


def load_golden(path):
    inst = defaultdict(lambda: {"base_addr": []})
    cur = field = None
    with open(path) as f:
        for raw in f:
            line = raw.rstrip("\n")
            m = HDR_RE.match(line)
            if m:
                key = tuple(int(x) for x in m.groups()[:3])
                cur, field = inst[key], m.group(4)
                continue
            if line.startswith("==="):          # other headers, e.g. "=== die/0/num_ips ==="
                cur = None
                continue
            if cur is None or not line.strip():
                continue
            v = int(line.strip(), 0)
            if field == "base_addr":
                cur["base_addr"].append(v)
            else:
                cur[field] = v
    return {k: {"major": v.get("major"), "minor": v.get("minor"), "revision": v.get("revision"),
                "harvest": v.get("harvest"), "nbase": v.get("num_base_addresses"), "bases": v["base_addr"]}
            for k, v in inst.items()}


def load_kext(path):
    out, dups = {}, []
    with open(path, errors="replace") as f:
        for line in f:
            m = KEXT_RE.search(line)
            if not m:
                continue
            die, hw, ins, ma, mi, rv, hv, nb, bases = m.groups()
            key = (int(die), int(hw), int(ins))
            rec = {"major": int(ma), "minor": int(mi), "revision": int(rv), "harvest": int(hv, 16),
                   "nbase": int(nb), "bases": [int(x, 16) for x in bases.split(",") if x]}
            if key in out and out[key] != rec:
                dups.append(key)
            out[key] = rec
    return out, dups


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    golden = load_golden(sys.argv[2] if len(sys.argv) > 2 else DEFAULT_GOLDEN)
    kext, dups = load_kext(sys.argv[1])
    if not golden or not kext:
        # An empty side would compare nothing and "match" vacuously (Report 009 review): refuse.
        print(f"golden instances : {len(golden)}")
        print(f"kext instances   : {len(kext)}")
        print("FAIL: no IP instances parsed from the " + ("golden dump" if not golden else "kext log") +
              " (empty file or arguments swapped?)")
        print("RESULT: FAIL")
        return 1
    mismatches = []
    for key in sorted(set(golden) | set(kext)):
        g, k = golden.get(key), kext.get(key)
        tag = "die=%d hw_id=%d inst=%d" % key
        if g is None:
            mismatches.append(f"{tag}: only in kext {k}")
            continue
        if k is None:
            mismatches.append(f"{tag}: only in golden {g}")
            continue
        for f in ("major", "minor", "revision", "nbase", "harvest"):
            if g[f] != k[f]:
                mismatches.append(f"{tag}: {f} golden={g[f]} kext={k[f]}")
        if g["bases"] != k["bases"]:
            mismatches.append(f"{tag}: base_addr golden={[hex(x) for x in g['bases']]} kext={[hex(x) for x in k['bases']]}")
    for key in dups:
        mismatches.append("die=%d hw_id=%d inst=%d: conflicting duplicate lines in kext log" % key)

    fields = sum(5 + len(g["bases"]) for g in golden.values())
    print(f"golden instances : {len(golden)}")
    print(f"kext instances   : {len(kext)}")
    print(f"fields compared  : {fields} (major/minor/revision/num_base/harvest + each base address)")
    for m in mismatches:
        print("MISMATCH", m)
    print(f"MISMATCH = {len(mismatches)}")
    print("RESULT: 100% MATCH" if not mismatches else "RESULT: MISMATCH")
    return 0 if not mismatches else 1


if __name__ == "__main__":
    sys.exit(main())
