#!/usr/bin/env python3
"""Verify IntelHybridCores' instruction signatures and kernel struct offsets against a
kernel binary, without installing the kext.  Usage: check_ihc.py [path-to-kernel]"""
import os, re, struct, subprocess, sys

KERNEL = sys.argv[1] if len(sys.argv) > 1 else "/System/Library/Kernels/kernel"
data = open(KERNEL, "rb").read()
assert data[:4] == b"\xcf\xfa\xed\xfe", "not a 64-bit LE Mach-O"

ncmds = struct.unpack_from("<I", data, 16)[0]
off, segs = 32, []
for _ in range(ncmds):
    cmd, size = struct.unpack_from("<II", data, off)
    if cmd == 0x19:
        name = data[off + 8:off + 24].split(b"\0")[0].decode()
        vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<QQQQ", data, off + 24)
        segs.append((name, vmaddr, vmsize, fileoff, filesize))
    off += size

syms = {}
for line in subprocess.run(["nm", "-n", KERNEL], capture_output=True, text=True).stdout.splitlines():
    p = line.split()
    if len(p) == 3:
        syms[p[2]] = int(p[0], 16)


def foff(addr):
    for _, vmaddr, vmsize, fileoff, filesize in segs:
        if vmaddr <= addr < vmaddr + vmsize:
            return fileoff + (addr - vmaddr)
    raise KeyError(hex(addr))


def fn(sym, n=0x400):
    o = foff(syms[sym])
    return data[o:o + n]


def disp(buf, prefix):
    """first match of prefix followed by a 4-byte displacement"""
    m = re.search(re.escape(prefix) + b"(.{4})", buf, re.S)
    if not m:
        return -1, 0
    return m.start(), struct.unpack_from("<I", buf, m.start() + len(prefix))[0]


print(f"kernel: {KERNEL}")
print(f"choose_processor_smt @ {syms.get('_choose_processor_smt', 0):#x}")
buf = fn("_choose_processor_smt", 0x600)
found = {}
for name, pat in [("pset.pref", b"\x49\x8b\x95"),
                  ("pset.migr", b"\x49\x8b\x8d"),
                  ("proc.prim", b"\x4c\x8b\xb6")]:
    i, d = disp(buf, pat)
    found[name] = d if i >= 0 else None
    print(f"  {name:<10} {'+%#x' % i if i >= 0 else 'NOT FOUND':<12} offset {('0x%x' % d) if i >= 0 else '-'}")

m = re.search(rb"\x66\x41\x83\xbc\x24(....)\x61", buf)
print(f"  thread.pri {'+%#x' % m.start() if m else 'NOT FOUND':<12} offset "
      f"{('0x%x' % struct.unpack_from('<I', m.group(1))[0]) if m else '-'}")

tbl = syms.get("_sched_dualq_dispatch")
if tbl:
    o = foff(tbl)
    ptr = lambda x: struct.unpack_from("<Q", data, o + x)[0]
    ct, cp, av = ptr(0x30), ptr(0x58), ptr(0xf0)
    print(f"\nsched_dualq: choose_thread {ct:#x}  choose_processor {cp:#x}  "
          f"{'OK' if cp == syms['_choose_processor_smt'] else 'MISMATCH'}  avoid {av:#x}")
    if ct:
        b = data[foff(ct):foff(ct) + 0x140]
        for n, p in [("runq.count", b"\x83\x7f\x18\x00"), ("runq.queues", b"\x48\x8b\x44\xc7\x20"),
                     ("must_idle", b"\xc6\x41\x71\x01")]:
            print(f"  choose_thread.{n:<12} {'match' if b.find(p) >= 0 else 'NOT FOUND'}")
    if av:
        b = data[foff(av):foff(av) + 0x20]
        i, d = disp(b, b"\x4c\x8b\xb6")
        print(f"  thread.bound  {'offset 0x%x' % d if i >= 0 else 'NOT FOUND'}")

ok = (found["pset.pref"] == 0x8a0 and found["pset.migr"] == 0x8a8 and
      found["proc.prim"] == 0x618 and m is not None and
      struct.unpack_from("<I", m.group(1))[0] == 0x434)
print("\ncompatible with IntelHybridCores 0.3.0 constants:", "YES" if ok else "NO (needs a layout port)")
