#!/usr/bin/env python3
"""The sampling profiler's reports (dc/src/dc_prof.c, built with DC_CFLAGS=-DDC_PROF=1) by
function: usage: prof_report.py <ge007.elf> <flycast.log> [report number, default all]
Each report: its samples, then the functions holding the most of them (from the reported
buckets: the busiest ones, not every bucket), with their share of the report's samples."""
import bisect, re, subprocess, sys

elf, log = sys.argv[1], sys.argv[2]
want = int(sys.argv[3]) if len(sys.argv) > 3 else None
nm = subprocess.run(["toolchain/dc/sh-elf/bin/sh-elf-nm", "-n", elf], capture_output=True, text=True).stdout
syms = []
for line in nm.splitlines():
    p = line.split()
    if len(p) == 3 and p[1] in "tTwW":
        syms.append((int(p[0], 16), p[2].lstrip("_")))
addrs = [a for a, _ in syms]

def func(addr):
    i = bisect.bisect_right(addrs, addr) - 1
    return syms[i][1] if i >= 0 else "?"

reports, cur = [], None
for line in open(log, errors="replace"):
    m = re.match(r"prof: (\d+) samples, (\d+) outside", line)
    if m:
        cur = {"samples": int(m.group(1)), "outside": int(m.group(2)), "funcs": {}, "context": ""}
        reports.append(cur)
        continue
    m = re.match(r"prof ([0-9a-f]{8}) (\d+)", line)
    if m and cur is not None:
        f = func(int(m.group(1), 16))
        cur["funcs"][f] = cur["funcs"].get(f, 0) + int(m.group(2))
        continue
    if line.startswith("gfx time") and cur is not None and not cur["context"]:
        cur["context"] = line.strip()
for n, r in enumerate(reports):
    if want is not None and n != want:
        continue
    total = max(r["samples"], 1)
    print("report %d: %d samples (%d outside the code)  next: %s" % (n, r["samples"], r["outside"], r["context"][:80]))
    for f, c in sorted(r["funcs"].items(), key=lambda x: -x[1])[:25]:
        print("  %5.1f%%  %s" % (100.0 * c / total, f))
