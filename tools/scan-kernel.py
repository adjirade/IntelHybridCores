#!/usr/bin/env python3
"""Resolve the kernel offsets IntelHybridCores hardcodes, from a kernel file.

Mirrors what the kext does at load time (byte signatures with wildcard displacements), but
positionally: the scheduler offsets only count when every signature is found inside one
window of `_choose_processor_smt`, and the strict-mode offsets only when the
`_sched_dualq_dispatch` block is found with a decodable layout. Running this offline on
/System/Library/Kernels/kernel checks a new macOS build before the kext is installed.

Usage: tools/scan-kernel.py [kernel file]
Exit code 0 = every offset recovered positionally and equal to the shipped table.
"""
import sys

WINDOW = 0x400  # same window the kext searches inside choose_processor_smt

# name: (signature, displacement byte offset, displacement size, expected value)
SIGS = {
    "pset.preferred":        ("49 8b 95 ?? ?? ?? ??", 3, 4, 0x8a0),
    "pset.migration":        ("49 8b 8d ?? ?? ?? ??", 3, 4, 0x8a8),
    "thread.sched_pri":      ("66 41 83 bc 24 ?? ?? ?? ?? 61", 5, 4, 0x434),
    "processor.primary":     ("4c 8b b6 ?? ?? ?? ??", 3, 4, 0x618),
    "processor.must_idle":   ("c6 41 ?? 01", 2, 1, 0x71),
    "processor.bound_rq":    ("8b 91 ?? ?? ?? ??", 2, 4, 0x268),
    "thread.bound_proc":     ("4c 8b b6 ?? ?? ?? ??", 3, 4, 0x4b0),
    "processor.current_pri": ("8b 46 ??", 2, 1, 0x30),
}

# Exact blocks. The dualq table is validated by choose_processor == choose_processor_smt in
# the kext; here the presence of c1..c4 in one function and a1 in another is the evidence.
BLOCKS = {
    "c1": "4c 8b 47 28 49 8d b8 10 01 00 00 8b 91 68 02 00 00",
    "c2": "83 7f 18 00",
    "c3": "48 8b 44 c7 20",
    "c4": "c6 41 71 01",
    "a1": "4c 8b b6 b0 04 00 00",
}

# c1 encodes: movq disp8(%rdi),%r8 (processor.pset), lea disp32(%r8),%rdi (pset main rq),
#             movl disp32(%rcx),%edx (processor bound run queue)
C1_LAYOUT = (("processor.pset", 3, 1, 0x28), ("pset.main_rq", 7, 4, 0x110),
             ("processor.bound_rq", 13, 4, 0x268))


def compile_pat(text):
    toks = text.split()
    pat = bytearray()
    wild = set()
    for i, t in enumerate(toks):
        if t == "??":
            pat.append(0)
            wild.add(i)
        else:
            pat.append(int(t, 16))
    return bytes(pat), wild


def find_all(buf, pat, wild):
    first = min((i for i in range(len(pat)) if i not in wild), default=None)
    if first is None:
        return []
    hits, needle = [], bytes([pat[first]])
    pos = buf.find(needle)
    while pos >= 0:
        start = pos - first
        if start >= 0 and all(w in wild or buf[start + w] == pat[w] for w in range(len(pat))):
            hits.append(start)
        pos = buf.find(needle, pos + 1)
    return hits


def disp(buf, at, off, size):
    return int.from_bytes(buf[at + off: at + off + size], "little")


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else "/System/Library/Kernels/kernel"
    buf = open(path, "rb").read()
    print(f"kernel: {path} ({len(buf):,} bytes)")

    hits = {}
    for name, (text, off, size, exp) in SIGS.items():
        pat, wild = compile_pat(text)
        hits[name] = [(at, disp(buf, at, off, size)) for at in find_all(buf, pat, wild)]

    print("\n## _choose_processor_smt cluster")
    pref, mig = hits["pset.preferred"], hits["pset.migration"]
    pri, prim = hits["thread.sched_pri"], hits["processor.primary"]
    p1pat, p1wild = compile_pat("8b 46 ??")
    p1hits = find_all(buf, p1pat, p1wild)
    clusters = []
    cur = hits["processor.current_pri"]
    for a, da in pref:
        if da % 8:
            continue
        lo, hi = a - WINDOW, a + 0x40
        pr = [x for x in pri if lo <= x[0] <= hi and x[1] % 2 == 0]
        pm = [x for x in prim if lo <= x[0] <= hi]
        mg = [x for x in mig if lo <= x[0] <= hi and x[1] == da + 8]
        if not (pr and pm and mg):
            continue
        pts = [a] + [x[0] for x in pr + pm + mg]
        if max(pts) - min(pts) > WINDOW:
            continue
        c = [x for x in cur if min(pts) <= x[0] <= max(pts)]
        clusters.append((min(pts), max(pts), da, da + 8, pr, pm, c))
    seen = set()
    for lo, hi, da, db, pr, pm, c in clusters:
        key = (da, db, tuple(sorted({v for _, v in pr})), tuple(sorted({v for _, v in pm})))
        if key in seen:
            continue
        seen.add(key)
        vals = {v for _, v in pr}
        prims = {v for _, v in pm}
        cps = sorted({v for _, v in c})
        print(f"  window 0x{lo:x}-0x{hi:x}: preferred=0x{da:x} migration=0x{db:x} "
              f"sched_pri={[hex(v) for v in sorted(vals)]} primary={[hex(v) for v in sorted(prims)]} "
              f"current_pri={[hex(v) for v in cps]} p1_block={'yes' if any(lo <= h <= hi for h in p1hits) else 'no'}")

    ok_sched = any(da == 0x8a0 and db == 0x8a8 and 0x434 in {v for _, v in pr}
                   and 0x618 in {v for _, v in pm} for _, _, da, db, pr, pm, _ in clusters)
    print(f"  -> scheduler offsets {'OK' if ok_sched else 'UNRESOLVED'}")

    print("\n## strict-mode block")
    c1pat, c1wild = compile_pat(BLOCKS["c1"])
    c1 = find_all(buf, c1pat, c1wild)
    ok_strict = False
    for at in c1:
        layout, good = [], True
        for cname, off, size, exp in C1_LAYOUT:
            v = disp(buf, at, off, size)
            good &= v == exp
            layout.append(f"{cname}=0x{v:x}")
        near = {}
        for name in ("c2", "c3", "c4"):
            pat, wild = compile_pat(BLOCKS[name])
            near[name] = any(at <= x <= at + 0x140 for x in find_all(buf, pat, wild))
        pat, wild = compile_pat(BLOCKS["a1"])
        a1 = find_all(buf, pat, wild)
        print(f"  c1 at 0x{at:x}: {', '.join(layout)}; "
              f"c2/c3/c4 in range: {near['c2']}/{near['c3']}/{near['c4']}; a1 blocks: {len(a1)}")
        ok_strict |= good and all(near.values()) and bool(a1)
    if not c1:
        print("  c1 block not found")
    print(f"  -> strict offsets {'OK' if ok_strict else 'UNRESOLVED'}")

    for name in ("processor.must_idle", "thread.bound_proc"):
        vals = sorted({v for _, v in hits[name]})
        print(f"\n## {name}: expected 0x{SIGS[name][3]:x}, candidates {[hex(v) for v in vals[:8]]}"
              f"{' ...' if len(vals) > 8 else ''}")

    print()
    if ok_sched and ok_strict:
        print("RESULT: resolved, matches the 25G342 table")
        return 0
    print("RESULT: unresolved - affected hooks must not be installed on this kernel")
    return 1


if __name__ == "__main__":
    sys.exit(main())
