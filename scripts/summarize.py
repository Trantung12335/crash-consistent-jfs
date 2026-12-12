#!/usr/bin/env python3
"""Turn the raw CSV files in results/ into Markdown tables (mean, standard deviation, n)."""
import csv
import os
import statistics as st
import sys
from collections import Counter, defaultdict

R = sys.argv[1] if len(sys.argv) > 1 else "results"


def rows(name):
    p = os.path.join(R, name)
    if not os.path.exists(p):
        return []
    with open(p, newline="") as f:
        return list(csv.DictReader(f))


def ms(vals, fmt="{:.2f}"):
    vals = [float(v) for v in vals]
    if not vals:
        return "-"
    sd = st.stdev(vals) if len(vals) > 1 else 0.0
    return (fmt + " ± " + fmt).format(st.mean(vals), sd)


def table(head, body):
    out = ["| " + " | ".join(head) + " |", "|" + "---|" * len(head)]
    out += ["| " + " | ".join(str(c) for c in r) + " |" for r in body]
    return "\n".join(out)


print("## Crash matrix (every crash point)\n")
cs = rows("crash_summary.csv")
print(table(["mode", "workload", "flags", "writes", "points", "pass", "fail", "old", "new", "mixed", "neither", "recovery-crash pts"],
            [[r["mode"], r["workload"], r["flags"], r["writes"], r["points"], r["pass"], r["fail"], r["old"], r["new"],
              r["mixed"], r["neither"], r["recovery_crash_points"]] for r in cs]))

sw = rows("sweep_summary.csv")
if sw:
    print("\n## Wide sweep (random workloads of 60 operations)\n")
    agg = defaultdict(lambda: [0, 0, 0, 0])
    for r in sw:
        a = agg[(r["mode"], r["flags"].split(" ")[0] if r["flags"] != "-" else "-")]
        a[0] += 1; a[1] += int(r["points"]); a[2] += int(r["pass"]); a[3] += int(r["fail"])
    print(table(["mode", "flags", "runs", "crash points", "pass", "fail"], [[k[0], k[1], *v] for k, v in sorted(agg.items())]))
    print(f"\nTotal: {sum(v[1] for v in agg.values())} crash points, {sum(v[3] for v in agg.values())} failures.")

pts = rows("crash_points.csv")
if pts:
    print("\n## What goes wrong without a journal (mode none, first violation per failing crash point)\n")
    c = Counter()
    for r in pts:
        if r["mode"] == "none" and r["pass"] == "0":
            v = r["first_violation"]
            kind = v.split(":")[0] if v else "fsck clean, wrong content"
            if "leak" in v: kind += " leak"
            elif "dangling" in v: kind += " dangling"
            elif "orphan" in v: kind += " orphan"
            elif "bitmap=" in v: kind += " bitmap/type mismatch"
            elif "not allocated" in v: kind += " entry to free inode"
            elif "directory entries" in v: kind += " two entries"
            c[kind] += 1
    print(table(["failure kind", "crash points"], c.most_common()))
    nb = Counter((r["mode"], r["state"]) for r in pts if "no-barrier" in r["flags"])
    if nb:
        print("\n## Ablation: write cache without flush barriers (states after recovery)\n")
        print(table(["mode", "state", "crash points"], [[k[0], k[1], v] for k, v in sorted(nb.items())]))

b = rows("bench.csv")
if b:
    print("\n## Performance (mean ± sd over repetitions; same seeds for every mode)\n")
    g = defaultdict(list)
    for r in b:
        g[(r["workload"], r["fsync"], r["mode"])].append(r)
    body = []
    for k in sorted(g, key=lambda k: (k[0], k[1], ["none", "metadata", "data"].index(k[2]))):
        rs = g[k]
        body.append([k[0], "on" if k[1] == "1" else "off", k[2], len(rs), ms([r["ops_per_sec"] for r in rs], "{:.0f}"),
                     ms([r["writes_per_op"] for r in rs]), ms([r["flushes_per_op"] for r in rs]),
                     ms([r["write_amplification"] for r in rs])])
    print(table(["workload", "fsync", "mode", "n", "ops/s", "writes/op", "flushes/op", "write amplification"], body))

rc = rows("recovery.csv")
if rc:
    print("\n## Recovery time for one committed transaction (µs, mean ± sd)\n")
    g = defaultdict(list)
    for r in rc:
        g[(int(r["txn_blocks"]), r["fsync"])].append(r)
    print(table(["blocks in transaction", "fsync", "n", "time (µs)", "recovery writes", "replayed"],
                [[k[0], "on" if k[1] == "1" else "off", len(v), ms([r["usec"] for r in v], "{:.0f}"), v[0]["recovery_writes"],
                  all(r["recovered"] == "replayed" for r in v)] for k, v in sorted(g.items())]))
