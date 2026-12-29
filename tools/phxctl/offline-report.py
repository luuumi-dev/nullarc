#!/usr/bin/env python3
"""Summarize deterministic host tests and the profile/mode/fault matrix."""
from collections import Counter
from pathlib import Path
import platform
import re
import sys

if len(sys.argv) != 3:
    raise SystemExit("usage: offline-report.py <test-log> <profile-mode-scenario-matrix>")
log_path = Path(sys.argv[1])
matrix_path = Path(sys.argv[2])
log = log_path.read_text(errors="replace")
if "All unit tests passed successfully!" not in log:
    raise SystemExit("test log does not contain the full-suite success marker")

records = []
for line in matrix_path.read_text(errors="replace").splitlines():
    fields = [part.strip() for part in line.split("|")]
    if len(fields) == 6 and fields[0] != "profile":
        records.append(fields)
if not records:
    raise SystemExit("profile/mode/scenario matrix is empty or malformed")
expected = {
    (profile, mode, scenario)
    for profile in ("off", "bringup-diagnostic", "display-only", "full-accel", "recovery-framebuffer")
    for mode in ("diagnostic", "cpu-fallback", "gpu-copy", "direct-scanout", "auto")
    for scenario in ("normal", "allocation-failure", "stalled-fence", "tlb-timeout", "stale-generation",
                     "display-failure", "invalid-format", "no-cpu-framebuffer", "device-reset")
}
actual = {(row[0], row[1], row[2]) for row in records}
if len(actual) != len(records) or actual != expected:
    missing = expected - actual
    extra = actual - expected
    raise SystemExit(f"profile/mode/scenario matrix mismatch: rows={len(records)} missing={len(missing)} extra={len(extra)}")
valid_statuses = {"PASS", "PASS->CPU", "PASS->CPU->RECOVERED", "N/A-profile-gated"}
if any(row[3] not in valid_statuses for row in records):
    raise SystemExit("profile/mode/scenario matrix contains an unknown result")

counts = re.findall(r"Ran (\d+) tests? in ([0-9.]+)s", log)
python_tests = sum(int(n) for n, _ in counts)
python_seconds = sum(float(seconds) for _, seconds in counts)
native_binaries = len(re.findall(r"^Running build/tests/test_[^\s]+\.\.\.$", log, re.MULTILINE))
statuses = Counter(row[3] for row in records)
scenarios = sorted({row[2] for row in records})
normal = {(row[0], row[1]): row[4] for row in records if row[2] == "normal"}
profiles = list(dict.fromkeys(row[0] for row in records))
modes = list(dict.fromkeys(row[1] for row in records))

print("# nullarc-x offline verification")
print()
print("- Result: **PASS** — `make test`")
print(f"- Host: `{platform.platform()}`")
print("- Physical GPU exercised: **no**")
print("- Hardware assertions: **not made**; native BAR5 adapter is source-only here, and IOKit/fence/vblank/firmware paths were not exercised")
print(f"- Python tests: **{python_tests}** across {len(counts)} suites ({python_seconds:.1f}s)")
print(f"- Native C++ test binaries: **{native_binaries}**")
print(f"- Profile × mode × scenario rows: **{len(records)}**; CPU fallback after injected GPU faults: **{statuses['PASS->CPU']}**")
print(f"- Device-reset recovery model: **{statuses['PASS->CPU->RECOVERED']}** full-accel mode combinations recovered after verified retry fence")
print(f"- Profile-gated N/A rows: **{statuses['N/A-profile-gated']}**; scenarios: {', '.join(scenarios)}")
print(f"- Detailed log: `{log_path}`")
print(f"- Full matrix: `{matrix_path}`")
print()
print("## Baseline selected path")
print()
print("| Profile | " + " | ".join(modes) + " |")
print("|---|" + "|".join("---" for _ in modes) + "|")
for profile in profiles:
    print("| " + profile + " | " + " | ".join(normal[(profile, mode)] for mode in modes) + " |")
