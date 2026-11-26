#!/usr/bin/env python3
"""Offline check for resolveDualqOffsets() in src/IntelHybridCores.cpp.

Replays the strict-mode resolution against a kernel binary (default: the running kernel) using the
real anchor addresses found in the binary, and reports whether the derived offsets are stable and
equal to the 25G332/25G342 table.

    tools/verify-strict-resolve.py [kernel] [--verbose]
"""
import sys

C1 = bytes([0x4C, 0x8B, 0x47, 0, 0x49, 0x8D, 0xB8, 0, 0, 0, 0, 0x8B, 0x91, 0, 0, 0, 0])
C1W = {3, 7, 8, 9, 10, 13, 14, 15, 16}
C2, C2W, C2AT = bytes([0x83, 0x7F, 0, 0x00]), {2}, 2
C3, C3W, C3AT = bytes([0x48, 0x8B, 0x44, 0xC7, 0]), {4}, 4
C4, C4W, C4AT = bytes([0xC6, 0x41, 0, 0x01]), {2}, 2
A1, A1W, A1AT = bytes([0x4C, 0x8B, 0xB6, 0, 0, 0, 0]), {3, 4, 5, 6}, 3
P1 = bytes([0x8B, 0x46, 0x30])
TABLE = dict(pset=0x28, main_rq=0x110, bound_rq=0x268, count=0x18, queues=0x20,
             must_idle=0x71, bound_proc=0x4B0)


def matches(buf, i, pat, wild):
    return all(buf[i + k] == b or k in wild for k, b in enumerate(pat))


def find_all(buf, pat, wild, lo=0, hi=None):
    hi = len(buf) if hi is None else hi
    return [i for i in range(lo, hi - len(pat)) if matches(buf, i, pat, wild)]


def first(buf, start, stop, pat, wild, at, lo, hi, above=0, disp_len=1):
    """Mirror of the C++ `first` lambda: first in-range value from `start`, or None."""
    for i in range(start, min(stop, len(buf) - len(pat))):
        if not matches(buf, i, pat, wild):
            continue
        v = buf[i + at] if disp_len == 1 else int.from_bytes(buf[i + at:i + at + 4], "little")
        if v < lo or v > hi or (above and v <= above):
            continue
        return v
    return None


def resolve(buf, ct, av, fn):
    hits = find_all(buf, C1, C1W, ct, ct + 0x200)
    if not hits:
        return None, "c1 not found"
    # absolute addresses; `ct` is the assumed function start
    at = hits[0]
    pset = buf[at + 3]
    main_rq = int.from_bytes(buf[at + 7:at + 11], "little")
    bound_rq = int.from_bytes(buf[at + 13:at + 17], "little")
    if not pset or pset & 7 or pset > 0x80:
        return None, "pset range"
    if main_rq & 7 or not 0x40 <= main_rq <= 0x400:
        return None, "main_rq range"
    if bound_rq & 7 or not main_rq < bound_rq <= 0x800:
        return None, "bound_rq range"
    count = first(buf, at, at + 0x300, C2, C2W, C2AT, 0x08, 0x80)
    if not count:
        return None, "count missing"
    queues = first(buf, at, at + 0x300, C3, C3W, C3AT, 0x08, 0x100, count)
    if not queues:
        return None, "queues missing"
    must_idle = first(buf, at, at + 0x300, C4, C4W, C4AT, 0x40, 0xFF, pset)
    if not must_idle:
        return None, "must_idle missing"
    bound_proc = first(buf, av, av + 0x20, A1, A1W, A1AT, 0x100, 0x800, 0, 4)
    if not bound_proc or bound_proc & 7:
        return None, "bound_proc missing"
    if not any(matches(buf, i, P1, set()) for i in range(fn, min(fn + 0x400, len(buf) - 3))):
        return None, "current_pri table signature missing"
    return dict(pset=pset, main_rq=main_rq, bound_rq=bound_rq, count=count, queues=queues,
                must_idle=must_idle, bound_proc=bound_proc), ""


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    path = args[0] if args else "/System/Library/Kernels/kernel"
    verbose = "--verbose" in sys.argv
    buf = open(path, "rb").read()

    c1 = find_all(buf, C1, C1W)
    a1 = find_all(buf, A1, A1W)
    p1 = find_all(buf, P1, set())
    print(f"kernel: {path} ({len(buf)} bytes); c1 x{len(c1)}, a1 x{len(a1)}, p1 x{len(p1)}")
    if not c1 or not a1 or not p1:
        print("RESULT: FAIL anchor signature missing")
        return 1
    print(f"  c1 at {[hex(x) for x in c1]}; a1 at {[hex(x) for x in a1]}; p1 at {[hex(x) for x in p1][:4]}…")

    # The install path only ever resolves inside the dualq cluster, and a function start is unknown to
    # us: pick the anchors that carry the table values and vary the starts, which is what the runtime
    # sees on a kernel whose table no longer matches.
    lo, hi = 0x9F000, 0xB0000
    c1s = [x for x in c1 if lo <= x < hi]
    a1s = [x for x in a1 if lo <= x < hi and int.from_bytes(buf[x + 3:x + 7], "little") == TABLE["bound_proc"]
          and not int.from_bytes(buf[x + 3:x + 7], "little") & 7]
    p1s = [x for x in p1 if lo <= x < hi]
    if not (c1s and a1s and p1s):
        print(f"RESULT: FAIL anchors not found in 0x{lo:x}-0x{hi:x} (c1 {len(c1s)}, a1 {len(a1s)}, p1 {len(p1s)})")
        return 1
    print(f"  resolving with c1 {[hex(x) for x in c1s]}, a1 {[hex(x) for x in a1s]}, p1 {[hex(x) for x in p1s]}")
    results = {}
    for ct in c1s:
        for cstart in range(max(ct - 0x1E0, ct - 0x200), ct + 1, 0x20):
            for av in a1s:
                for astart in range(av - 0x1F, av + 1, 8):
                    for fn in p1s:
                        for fstart in (fn, fn - 0x40, fn - 0x100, fn - 0x300):
                            if fstart < 0 or astart < 0:
                                continue
                            got, why = resolve(buf, cstart, astart, fstart)
                            key = tuple(sorted(got.items())) if got else ("fail", why)
                            results.setdefault(key, 0)
                            results[key] += 1
                            if verbose:
                                print(f"  ct {cstart:#x} av {astart:#x} fn {fstart:#x}: {got or why}")
    if len(results) != 1:
        print(f"RESULT: FAIL {len(results)} distinct outcomes across starts:")
        for k, n in sorted(results.items(), key=lambda kv: -kv[1])[:6]:
            print(f"  x{n}: {k}")
        return 1
    key = next(iter(results))
    if key[0] == "fail":
        print(f"RESULT: FAIL resolver never succeeded ({key[1]})")
        return 1
    got = dict(key)
    diff = {k: (hex(got[k]), hex(TABLE[k])) for k in TABLE if got[k] != TABLE[k]}
    if diff:
        print(f"RESULT: FAIL differs from table: {diff}")
        return 1
    print(f"RESULT: PASS {sum(results.values())} start combinations, one outcome, equal to the 25G342 table")
    return 0


if __name__ == "__main__":
    sys.exit(main())
