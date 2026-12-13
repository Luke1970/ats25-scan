#!/usr/bin/env python3
"""scanall.py - scan all bands with the ATS25 scan firmware and list the stations.

  ATS25_HOST=192.168.1.30 scanall.py [OUTPUT.md]

FM 64-108 MHz (50 kHz steps, RDS for every signal found), LW, MW and the
shortwave broadcast bands (AM).  AM signals are named from the EiBi schedule
(data/sked-*.csv), matched on frequency and the current UTC time.  Writes a
Markdown table and a CSV next to it.
"""
import csv
import datetime
import glob
import os
import statistics
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ats25  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))

AM_BANDS = [  # name, from, to (kHz), step
    ("LW", 153, 279, 9), ("MW", 522, 1701, 9),
    ("120m", 2300, 2495, 5), ("90m", 3200, 3400, 5), ("75m", 3900, 4000, 5),
    ("60m", 4750, 5060, 5), ("49m", 5900, 6200, 5), ("48m", 6205, 6400, 5),
    ("41m", 7200, 7600, 5), ("31m", 9400, 9900, 5), ("25m", 11600, 12200, 5),
    ("22m", 13570, 13870, 5), ("19m", 15100, 15800, 5), ("16m", 17480, 17900, 5),
    ("15m", 18900, 19020, 5), ("13m", 21450, 21850, 5), ("11m", 25600, 26100, 5),
]


def log(*a):
    print(*a, file=sys.stderr, flush=True)


def scan(link, f0, f1, step, dwell):
    rows = []
    for line in link.cmd(f"scan {f0} {f1} {step} {dwell}", timeout=60, show=False):
        p = line.split()
        if p[0] == "S":
            rows.append(tuple(int(x) for x in p[1:]))
    return rows


def peaks(rows, min_rssi, min_snr, merge):
    """Local RSSI maxima above the thresholds; neighbours within `merge` collapse."""
    out = []
    for i, r in enumerate(rows):
        f, rssi, snr = r[0], r[1], r[2]
        around = [x[1] for x in rows[max(0, i - 2):i + 3]]
        if rssi < min_rssi or snr < min_snr or rssi < max(around):
            continue
        if out and f - out[-1][0] <= merge:
            if rssi > out[-1][1]:
                out[-1] = r
        else:
            out.append(r)
    return out


def load_eibi():
    files = sorted(glob.glob(os.path.join(HERE, "..", "data", "sked-*.csv")))
    if not files:
        return []
    sched = []
    with open(files[-1], encoding="latin-1") as fh:
        for row in csv.reader(fh, delimiter=";"):
            try:
                khz = float(row[0])
                t0, t1 = row[1].split("-")
                sched.append((khz, int(t0), int(t1), row[2], row[3], row[4], row[5], row[6]))
            except (ValueError, IndexError):
                continue
    return sched


def on_air(t0, t1, now):
    return t0 <= now < t1 if t0 <= t1 else now >= t0 or now < t1


def eibi_names(sched, khz, now, tol=2.5):
    hits = [s for s in sched if abs(s[0] - khz) <= tol and on_air(s[1], s[2], now)]
    hits.sort(key=lambda s: abs(s[0] - khz))
    names = []
    for s in hits:
        n = f"{s[4]} ({s[3]}{', ' + s[5] if s[5] else ''})"
        if n not in names:
            names.append(n)
    return names


def main():
    outfile = sys.argv[1] if len(sys.argv) > 1 else os.path.expanduser(
        "~/ats25-scan-" + datetime.datetime.now().strftime("%Y%m%d-%H%M") + ".md")
    link = ats25.Link()
    start = datetime.datetime.now(datetime.timezone.utc)
    now = start.hour * 100 + start.minute
    found = []                         # band, freq text, rssi, snr, name, remark

    # ---------------- FM
    log("FM 64-108 MHz ...")
    link.cmd("fm", show=False)
    rows = scan(link, 6400, 10800, 5, 40)
    for f, rssi, snr, mult, st, off in peaks(rows, 22, 5, 15):
        link.cmd(f"t {f}", show=False)
        rds = link.cmd("rds 6000", timeout=12, show=False)[-1].split(None, 5)
        pi, ok, ps = rds[2], rds[4] == "1", rds[5].strip('"').strip()
        name = ps if ps and set(ps) != {"?"} else ""
        remark = []
        if f < 8750:
            remark.append("onder 87,5 MHz: onbekend / mogelijk storing")
        if pi != "0000":
            remark.append("PI " + pi)
        if name and not ok:
            remark.append("RDS onvolledig")
        if st:
            remark.append("stereo")
        found.append(("FM", f"{f / 100:.2f} MHz", rssi, snr, name or "onbekend", ", ".join(remark)))
        log(f"  {f / 100:.2f} MHz rssi {rssi} snr {snr} {name}")

    # ---------------- AM
    sched = load_eibi()
    link.cmd("am", show=False)
    for band, f0, f1, step in AM_BANDS:
        log(f"{band} {f0}-{f1} kHz ...")
        rows = scan(link, f0, f1, step, 250)
        if not rows:
            continue
        floor = statistics.median(r[1] for r in rows)
        for f, rssi, snr in peaks(rows, int(floor) + 6, 3, step):
            names = eibi_names(sched, f, now)
            name = names[0] if names else "onbekend"
            remark = ("ook: " + "; ".join(names[1:3])) if len(names) > 1 else ""
            found.append((band, f"{f} kHz", rssi, snr, name, remark))
            log(f"  {f} kHz rssi {rssi} snr {snr} {name}")

    link.cmd("fm", show=False)
    # ---------------- report
    stamp = start.astimezone().strftime("%d-%m-%Y %H:%M")
    with open(outfile, "w") as fh:
        fh.write(f"# Scan ATS25, {stamp} (UTC {start:%H:%M})\n\n")
        fh.write("| Kanaal | Naam | Band | Frequentie | RSSI | SNR | Opmerking |\n")
        fh.write("|---:|---|---|---:|---:|---:|---|\n")
        for i, (band, freq, rssi, snr, name, rem) in enumerate(found, 1):
            fh.write(f"| {i} | {name} | {band} | {freq} | {rssi} | {snr} | {rem} |\n")
    with open(outfile.rsplit(".", 1)[0] + ".csv", "w", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["kanaal", "naam", "band", "frequentie", "rssi", "snr", "opmerking"])
        for i, r in enumerate(found, 1):
            w.writerow([i, r[4], r[0], r[1], r[2], r[3], r[5]])
    log("written", outfile)
    print(outfile)


if __name__ == "__main__":
    main()
