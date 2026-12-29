"""Summarize motion.m output using the same sample boundaries for all counters."""
import sys
from pathlib import Path


def summarize(rows):
    first, last = rows[0], rows[-1]
    elapsed = last[2] - first[2]
    published, latched, ticks = (int(last[i] - first[i]) for i in (0, 1, 4))
    if elapsed <= 0 or min(published, latched, ticks) < 0:
        raise ValueError("Invalid sample interval or counter reset")
    print(f"{first[2]:6.2f} {last[2]:6.2f} {published/elapsed:9.3f} "
          f"{latched/elapsed:9.3f} {ticks/elapsed:9.3f} "
          f"{ticks-published:7} {ticks-latched:7}")


if __name__ == "__main__":
    samples = [list(map(float, line.split())) for line in Path(sys.argv[1]).read_text().splitlines()]
    if len(samples) < 2 or any(len(row) != 6 for row in samples):
        raise ValueError("Expected six columns from frameprobe")
    print(" start    end published   latched       VBL   VBL-P   VBL-L")
    start = 0
    for end, row in enumerate(samples):
        if row[2] >= (int(samples[start][2] / 5) + 1) * 5:
            summarize(samples[start:end + 1])
            start = end
    print("Full run")
    summarize(samples)
