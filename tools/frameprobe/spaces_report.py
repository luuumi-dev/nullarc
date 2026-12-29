"""Measure throughput in active one-second windows, retaining low-flip windows."""
import sys
from pathlib import Path

for path in sys.argv[1:]:
    rows = [list(map(float, s.split())) for s in Path(path).read_text().splitlines()]
    if not rows or any(len(row) not in (8, 9) for row in rows):
        raise ValueError(f"Bad spaces trace {path}")
    periods = []
    for second in range(int(rows[-1][0])):
        part = [r for r in rows if second <= r[0] < second + 1]
        if len(part) < 2:
            continue
        published = int(part[-1][2] - part[0][2])
        latched = int(part[-1][3] - part[0][3])
        if published >= 60:
            periods.append((published, latched))
    print(path, len(periods), "active seconds")
    if periods:
        sent, shown = map(sum, zip(*periods))
        print(f"{shown} flips / {sent} published ({100 * shown / sent:.2f}%)")
        print("Lowest flip count", min(p[1] for p in periods))
    before = rows[0]
    gaps = []
    for row in rows[1:]:
        if row[3] != before[3]:
            gaps.append((int(row[2] - before[2]), round(row[0] - before[0], 3)))
            before = row
    if gaps:
        print("Most publications between observed flips (count, seconds)", max(gaps))
