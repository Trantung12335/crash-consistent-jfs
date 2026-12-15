#!/usr/bin/env python3
"""SVG charts from results/*.csv using only the Python standard library.
Each mark has a <title> tooltip (hover in a browser); every value also appears in results/summary.md."""
import csv
import os
import statistics as st
import sys
from collections import defaultdict
from xml.sax.saxutils import escape

R = sys.argv[1] if len(sys.argv) > 1 else "results"
OUT = os.path.join(R, "charts")
os.makedirs(OUT, exist_ok=True)

MODES = ["none", "metadata", "data"]
COLOR = {"none": "#257de0", "metadata": "#f47230", "data": "#00b894"}   # validated categorical slots 1-3
TEXT, TEXT2, GRID, SURFACE = "#191919", "#666666", "#e6e6e6", "#ffffff"
FONT = 'font-family="system-ui, -apple-system, Segoe UI, sans-serif"'


def rows(name):
    p = os.path.join(R, name)
    if not os.path.exists(p):
        return []
    with open(p, newline="") as f:
        return list(csv.DictReader(f))


def nice_max(v):
    if v <= 0:
        return 1
    m = 10 ** len(str(int(v))) / 10
    for s in (1, 2, 2.5, 5, 10):
        if s * m >= v:
            return s * m
    return v


def fmt(v):
    return f"{v:,.0f}" if v >= 100 else f"{v:.2f}".rstrip("0").rstrip(".")


def bar_path(x, y, w, h, vertical=True, r=4):
    """Bar with rounded data end, square at the baseline."""
    r = max(0, min(r, w / 2 if vertical else h / 2, h if vertical else w))
    if vertical:
        return f"M{x},{y+h} V{y+r} Q{x},{y} {x+r},{y} H{x+w-r} Q{x+w},{y} {x+w},{y+r} V{y+h} Z"
    return f"M{x},{y} H{x+w-r} Q{x+w},{y} {x+w},{y+r} V{y+h-r} Q{x+w},{y+h} {x+w-r},{y+h} H{x} Z"


def svg(w, h, body, title):
    return (f'<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" viewBox="0 0 {w} {h}" {FONT}>'
            f'<rect width="{w}" height="{h}" fill="{SURFACE}"/>'
            f'<text x="16" y="24" font-size="15" font-weight="600" fill="{TEXT}">{escape(title)}</text>{body}</svg>\n')


def legend(x, y, items):
    out, cx = "", x
    for name in items:
        out += f'<rect x="{cx}" y="{y-9}" width="10" height="10" rx="2" fill="{COLOR[name]}"/>'
        out += f'<text x="{cx+14}" y="{y}" font-size="12" fill="{TEXT2}">{name}</text>'
        cx += 24 + 7 * len(name)
    return out


def grouped_bars(fname, title, ylabel, groups, data, err=None):
    """data[group][mode] = value; err same shape (sd)."""
    W, H, L, T, B = 640, 340, 64, 64, 48
    pw, ph = W - L - 20, H - T - B
    vmax = nice_max(max((data[g][m] + (err[g][m] if err else 0)) for g in groups for m in MODES if m in data[g]))
    body = legend(L, 46, MODES)
    for i in range(5):
        v = vmax * i / 4
        y = T + ph - ph * i / 4
        body += f'<line x1="{L}" x2="{L+pw}" y1="{y}" y2="{y}" stroke="{GRID}" stroke-width="1"/>'
        body += f'<text x="{L-6}" y="{y+4}" font-size="11" text-anchor="end" fill="{TEXT2}">{fmt(v)}</text>'
    body += f'<text x="14" y="{T+ph/2}" font-size="11" fill="{TEXT2}" transform="rotate(-90 14 {T+ph/2})" text-anchor="middle">{escape(ylabel)}</text>'
    gw = pw / len(groups)
    bw = min(48, (gw - 40) / 3)
    for gi, g in enumerate(groups):
        gx = L + gi * gw + (gw - 3 * bw - 4) / 2
        for mi, m in enumerate(MODES):
            if m not in data[g]:
                continue
            v = data[g][m]
            h = ph * v / vmax
            x, y = gx + mi * (bw + 2), T + ph - h
            tip = f"{g} / {m}: {fmt(v)}" + (f" ± {fmt(err[g][m])}" if err else "")
            body += f'<path d="{bar_path(x, y, bw, h)}" fill="{COLOR[m]}"><title>{escape(tip)}</title></path>'
            if err and err[g][m] > 0:
                e = ph * err[g][m] / vmax
                cx = x + bw / 2
                body += f'<line x1="{cx}" x2="{cx}" y1="{y-e}" y2="{y+e}" stroke="{TEXT}" stroke-width="1.5"/>'
                y -= e
            body += f'<text x="{x+bw/2}" y="{y-5}" font-size="11" text-anchor="middle" fill="{TEXT}">{fmt(v)}</text>'
        body += f'<text x="{L+gi*gw+gw/2}" y="{T+ph+20}" font-size="12" text-anchor="middle" fill="{TEXT}">{escape(WORKLOAD.get(g, g))}</text>'
    body += f'<line x1="{L}" x2="{L+pw}" y1="{T+ph}" y2="{T+ph}" stroke="{TEXT2}" stroke-width="1"/>'
    open(os.path.join(OUT, fname), "w").write(svg(W, H, body, title))


FAULT = {"-": "no fault", "cache": "volatile cache", "torn": "torn writes",
         "recovery-crash": "crash inside recovery", "cache no-barrier": "cache, NO flush barrier"}
GOOD, BAD = "#1a7f37", "#cf222e"   # status colors: pass / fail (never used for series)
WORKLOAD = {"bulk8192": "bulk 8 KiB appends", "random": "random small writes"}


def crash_chart():
    """Share of crash points that FAILED, per mode and fault type. 0 = the journal held."""
    cs = rows("crash_summary.csv")
    if not cs:
        return
    agg = defaultdict(lambda: [0, 0])
    for r in cs:
        k = (r["mode"], r["flags"])
        agg[k][0] += int(r["points"]); agg[k][1] += int(r["fail"])
    fl = list(FAULT)

    def key(k):
        group = 0 if k[0] == "none" else (2 if "no-barrier" in k[1] else 1)
        return (group, fl.index(k[1]) if k[1] in fl else 99, MODES.index(k[0]))
    order = sorted(agg, key=key)
    W, rowh, L, T = 760, 28, 250, 60
    H = T + rowh * len(order) + 44
    pw = W - L - 190
    body = (f'<text x="16" y="44" font-size="12" fill="{TEXT2}">Each row = every crash point of its '
            f'workloads. Green = 0 failures. Red = failed (expected: no journal, or no flush barrier).</text>')
    for i in range(5):
        x = L + pw * i / 4
        body += f'<line x1="{x}" x2="{x}" y1="{T}" y2="{T+rowh*len(order)}" stroke="{GRID}"/>'
        body += f'<text x="{x}" y="{T+rowh*len(order)+16}" font-size="11" text-anchor="middle" fill="{TEXT2}">{25*i}%</text>'
    for i, k in enumerate(order):
        pts, bad = agg[k]
        pct = 100.0 * bad / pts if pts else 0
        y = T + i * rowh + 5
        label = f"{k[0]} · {FAULT.get(k[1], k[1])}"
        body += f'<text x="{L-8}" y="{y+13}" font-size="12" text-anchor="end" fill="{TEXT}">{escape(label)}</text>'
        if bad:
            w = pw * pct / 100
            body += f'<path d="{bar_path(L, y, w, rowh-10, vertical=False)}" fill="{BAD}"><title>{escape(label)}: {bad} of {pts} failed</title></path>'
            body += f'<text x="{L+w+6}" y="{y+13}" font-size="12" font-weight="600" fill="{TEXT}">{pct:.0f}% failed ({bad} of {pts})</text>'
        else:
            body += f'<circle cx="{L+5}" cy="{y+9}" r="5" fill="{GOOD}"><title>{escape(label)}: 0 of {pts} failed</title></circle>'
            body += f'<text x="{L+16}" y="{y+13}" font-size="12" fill="{TEXT}">0 failed (of {pts:,})</text>'
    body += f'<text x="{L+pw/2}" y="{H-8}" font-size="11" text-anchor="middle" fill="{TEXT2}">crash points where fsck or the oracle found an error</text>'
    open(os.path.join(OUT, "crash_consistency.svg"), "w").write(svg(W, H, body, "Crash points that failed, by journal mode and fault type"))


def bench_charts():
    b = rows("bench.csv")
    if not b:
        return
    g = defaultdict(list)
    for r in b:
        g[(r["workload"], r["fsync"], r["mode"])].append(r)
    groups = sorted({r["workload"] for r in b})
    for metric, fname, title, ylabel, fs in [
        ("write_amplification", "write_amplification.svg", "Write amplification (device bytes / user bytes)", "ratio", "0"),
        ("ops_per_sec", "throughput_fsync.svg", "Throughput with real fsync (mean ± sd)", "operations per second", "1"),
        ("flushes_per_op", "flushes_per_op.svg", "Flushes (ordering barriers) per operation", "flushes / op", "0")]:
        data, err = defaultdict(dict), defaultdict(dict)
        for wl in groups:
            for m in MODES:
                vals = [float(r[metric]) for r in g.get((wl, fs, m), [])]
                if vals:
                    data[wl][m] = st.mean(vals)
                    err[wl][m] = st.stdev(vals) if len(vals) > 1 else 0.0
        if data:
            grouped_bars(fname, title, ylabel, groups, data, err)


def recovery_chart():
    # without fsync: shows how replay cost grows with size (with fsync, 2 fsync calls dominate; see summary.md)
    rc = [r for r in rows("recovery.csv") if r["fsync"] == "0"] or rows("recovery.csv")
    if not rc:
        return
    g = defaultdict(list)
    for r in rc:
        g[int(r["txn_blocks"])].append(float(r["usec"]))
    xs = sorted(g)
    ys = [st.mean(g[x]) for x in xs]
    W, H, L, T, B = 640, 320, 64, 44, 48
    pw, ph = W - L - 30, H - T - B
    vmax, xmax = nice_max(max(ys)), max(xs)
    body = ""
    for i in range(5):
        y = T + ph - ph * i / 4
        body += f'<line x1="{L}" x2="{L+pw}" y1="{y}" y2="{y}" stroke="{GRID}"/>'
        body += f'<text x="{L-6}" y="{y+4}" font-size="11" text-anchor="end" fill="{TEXT2}">{fmt(vmax*i/4)}</text>'
    pts = [(L + pw * x / xmax, T + ph - ph * y / vmax) for x, y in zip(xs, ys)]
    body += f'<polyline points="{" ".join(f"{x:.1f},{y:.1f}" for x, y in pts)}" fill="none" stroke="{COLOR["none"]}" stroke-width="2"/>'
    for (px, py), x, y in zip(pts, xs, ys):
        body += f'<circle cx="{px}" cy="{py}" r="5" fill="{COLOR["none"]}" stroke="{SURFACE}" stroke-width="2"><title>{x} blocks: {y:.0f} µs</title></circle>'
        body += f'<text x="{px}" y="{T+ph+16}" font-size="11" text-anchor="middle" fill="{TEXT2}">{x}</text>'
        body += f'<text x="{px}" y="{py-10}" font-size="11" text-anchor="middle" fill="{TEXT}">{y:.0f}</text>'
    body += f'<line x1="{L}" x2="{L+pw}" y1="{T+ph}" y2="{T+ph}" stroke="{TEXT2}"/>'
    body += f'<text x="{L+pw/2}" y="{H-8}" font-size="11" text-anchor="middle" fill="{TEXT2}">blocks in the committed transaction</text>'
    body += f'<text x="14" y="{T+ph/2}" font-size="11" fill="{TEXT2}" transform="rotate(-90 14 {T+ph/2})" text-anchor="middle">µs (mean)</text>'
    title = "Recovery time vs transaction size" + (" (real fsync)" if rc[0]["fsync"] == "1" else " (no fsync)")
    open(os.path.join(OUT, "recovery_time.svg"), "w").write(svg(W, H, body, title))


crash_chart()
bench_charts()
recovery_chart()
print("charts written to", OUT)
