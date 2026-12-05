"""Compare Save93 equip drain times at the same FPS limit and completed handler count.

Pass launch folders (environment.txt, vm.log, vm-events.csv) or their parent folders.
"""

import argparse
import re
from collections import defaultdict
from pathlib import Path
from statistics import mean, median

from analyze_catchup_ab import catchup_rows
from analyze_gameplay_trace import parse_log, read_csv, stack_metrics


COUNTERS = ("cycles", "extra_calls", "guard_violations", "overrun_pauses")
SETTINGS = ("APBGameplayTraceSHA256", "CatchUpMode", "Target", "EngageBelow", "SkipWaitingCalls",
            "Direct", "SingleChange", "SpeedUpNativeCalls", "iMaxOpsPerFrame")


def capture_dirs(paths):
    captures = set()
    for path in paths:
        if (path / "vm.log").is_file() or (path / "environment.txt").is_file():
            captures.add(path.resolve())
        else:
            found = {p.parent.resolve() for p in path.rglob("environment.txt")}
            if not found:
                raise ValueError(f"No capture found in {path}")
            captures.update(found)
    return sorted(captures)


def counter_totals(rows):
    # A failed trial may record only guard_violations and cycles. Never imply a
    # missing counter was zero. Partial sums are labelled with their coverage.
    rows = list(rows)
    fields = []
    for key in COUNTERS:
        samples = [int(row[key]) for row in rows if key in row]
        value = str(sum(samples)) if samples else "n/a"
        if 0 < len(samples) < len(rows):
            value += f"({len(samples)}/{len(rows)} trials)"
        fields.append(f"{key}={value}")
    return " ".join(fields)


def read_capture(path, groups):
    log_path = path / "vm.log"
    log = log_path.read_text(encoding="utf-8-sig") if log_path.is_file() else ""
    summary = path / "summary.txt"
    failed = summary.is_file() and "status=failed" in summary.read_text(encoding="utf-8-sig").splitlines()
    counters = catchup_rows(log)
    if failed or "gameplay trace aborted" in log or "gameplay trace complete" not in log:
        print(f"Excluded capture {path} (failed or incomplete). Recorded counters: {counter_totals(counters.values())}")
        return

    environment = {}
    for line in (path / "environment.txt").read_text(encoding="utf-8-sig").splitlines():
        key, separator, value = line.partition("=")
        if separator:
            environment[key.strip()] = value.strip()
    limit = int(environment["FramerateLimit"])
    trace = environment.get("TraceMode", "catchup-ab")
    if trace == "catchup-census":
        print(f"Excluded capture {path} (catchup-census measures native counts). {counter_totals(counters.values())}")
        return

    settings = tuple(f"{key}={environment[key]}" for key in SETTINGS if key in environment)
    print(f"Capture {path} trace={trace} fps={limit} {' '.join(settings)}".rstrip())
    phases, ms = parse_log(log_path)
    foreground = {int(trial): float(pct) for trial, pct in
                  re.findall(r"gameplay end trial=(\d+) qpc=\d+ foreground_pct=([\d.]+)", log)}
    events = defaultdict(list)
    for row in read_csv(path / "vm-events.csv"):
        events[int(row["trial"])].append(row)
    found = []
    for trial, phase in phases.items():
        _, _, handlers, opened, drain, *_ = stack_metrics(events[trial], ms)
        mode = "on" if phase["enabled"] else "off"
        row = [(trace, settings, limit, handlers), mode, counters[trial], None]
        found.append(row)
        pct = foreground.get(trial)
        reason = []
        if pct is None:
            reason.append("foreground_pct=unknown")
        elif pct < 95:
            reason.append(f"foreground_pct={pct:.1f}")
        if drain is None:
            reason.append(f"incomplete drain (open={opened})")
        if reason:
            print(f"Excluded timing {path} trial={trial} mode={mode} handlers={handlers}: {', '.join(reason)}")
        else:
            row[3] = drain
    # Only now, so that a capture that turns out to be unreadable halfway leaves nothing behind.
    for key, mode, counts, drain in found:
        groups[key][mode][1].append(counts)
        if drain is not None:
            groups[key][mode][0].append(drain)


def print_groups(groups):
    print("Drain times include trials with foreground_pct >= 95.0 and a completed drain.")
    print("Counters include all trials of the group, including excluded timings.")
    previous = None
    for (trace, settings, limit, handlers), modes in sorted(groups.items()):
        if previous != (trace, settings):
            if settings:
                print(f"Conditions {' '.join(settings)}")
            if trace != "catchup-ab":
                print(f"In {trace}, off/on denote the trace variant. Catch-up runs in both conditions.")
            previous = (trace, settings)
        print(f"trace={trace} fps={limit} handlers={handlers}")
        for condition in ("off", "on"):
            values, counts = modes[condition]
            times = (f"mean_ms={mean(values):.3f} median_ms={median(values):.3f} "
                     f"min_ms={min(values):.3f} max_ms={max(values):.3f}" if values else
                     "mean_ms=n/a median_ms=n/a min_ms=n/a max_ms=n/a")
            print(f"  {condition} n={len(values)} {times} {counter_totals(counts)}")
        off, on = modes["off"][0], modes["on"][0]
        for stat in (mean, median):
            before = stat(off) if off else 0
            reduction = f"{100 * (before - stat(on)) / before:.1f}%" if before and on else "n/a"
            print(f"  {stat.__name__}_drain_reduction={reduction}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("captures", type=Path, nargs="+")
    args = parser.parse_args()
    try:
        captures = capture_dirs(args.captures)
    except ValueError as error:
        parser.exit(1, f"{error}\n")
    groups = defaultdict(lambda: defaultdict(lambda: ([], [])))
    unreadable = []
    for path in captures:
        try:
            read_capture(path, groups)
        except (OSError, LookupError, TypeError, ValueError) as error:
            unreadable.append(path)
            print(f"Excluded capture {path} (unreadable: {error!r})")
    print_groups(groups)
    if unreadable:
        parser.exit(1, f"{len(unreadable)} capture(s) could not be read\n")


if __name__ == "__main__":
    main()
