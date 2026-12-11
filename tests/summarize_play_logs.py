"""Summarize PapyrusCatchUp logs (the current one and the kept PapyrusCatchUp-<date>-<time>.log files).

For a folder of logs (the SKSE log folder, with its PapyrusCatchUp subfolder) or single files: per
plugin version and runtime, the sessions, report lines, counted frames, how many of them were below
the engage rate, engaged and held frames, extra cycles and calls, guard violations, overrun pauses,
warnings, the hook sites other plugins had hooked, the lines that say when extra cycles started and
stopped (and whether a log ended while they ran), and the slow-frame lines.
Also summarizes queue scan and frame-end work timings and gaps over one second.
Reads the report line of 0.3.1 and earlier (no below_engage) as well.

Usage: python tests/summarize_play_logs.py <folder or log file> [...]
"""

import re
import sys
from collections import Counter, defaultdict
from dataclasses import dataclass
from pathlib import Path

FIELDS = ("frames", "slow", "below_engage", "engaged", "extra_cycles", "extra_calls", "blocked_skips", "front_skips",
          "order_rebuilds", "guard_violations", "direct_changes", "held_frames", "overrun_pauses", "gate_closes")
# A report line of a few frames says nothing about a stretch of play: 0.3.1 and earlier wrote one
# when a save loaded more than a minute after the game started or play resumed after a long pause,
# and 0.3.2 writes one when extra cycles are turned off for good. Its frame counts stay out of the
# totals and averages; what it says about violations, pauses and cycles is counted like any line.
SHORT_LINE_FRAMES = 5
ALWAYS_COUNTED = ("extra_cycles", "extra_calls", "front_skips", "order_rebuilds", "guard_violations", "overrun_pauses", "gate_closes")
TIMING_MS_FIELDS = ("scan_ms_per_frame", "max_scan_ms", "frame_work_ms_per_frame", "max_frame_work_ms",
                    "max_frame_ms", "max_gap_ms")
TIMING_COUNT_FIELDS = ("max_scan_queue", "max_scan_overflow", "long_gaps")
TIMING_MS = re.compile(rf"\b({'|'.join(TIMING_MS_FIELDS)})=(\d+(?:\.\d+)?)(?=\s|$)")
LOG_TIMESTAMP = re.compile(r"\[(\d\d:\d\d:\d\d(?:\.\d+)?)\]")


@dataclass
class WorkTiming:
    timing_lines: int = 0
    timing_frames: int = 0
    scan_ms_total: float = 0.0
    frame_work_ms_total: float = 0.0
    max_scan_ms: float = 0.0
    max_scan_queue: int = 0
    max_scan_overflow: int = 0
    max_frame_work_ms: float = 0.0
    max_frame_ms: float = 0.0
    long_gaps: int = 0
    max_gap_ms: float = 0.0
    max_scan_location: str = ""
    max_frame_work_location: str = ""

    def add_report(self, line, values, filename):
        milliseconds = dict(TIMING_MS.findall(line))
        if len(milliseconds) != len(TIMING_MS_FIELDS) or not all(name in values for name in TIMING_COUNT_FIELDS):
            return
        milliseconds = {name: float(value) for name, value in milliseconds.items()}

        frames = values["frames"]
        if frames > SHORT_LINE_FRAMES:
            self.timing_frames += frames
            self.scan_ms_total += milliseconds["scan_ms_per_frame"] * frames
            self.frame_work_ms_total += milliseconds["frame_work_ms_per_frame"] * frames

        stamp = LOG_TIMESTAMP.search(line)
        location = f"{filename} at {stamp[0] if stamp else '?'}"
        if self.timing_lines == 0 or milliseconds["max_scan_ms"] > self.max_scan_ms:
            self.max_scan_ms = milliseconds["max_scan_ms"]
            self.max_scan_location = location
        if self.timing_lines == 0 or milliseconds["max_frame_work_ms"] > self.max_frame_work_ms:
            self.max_frame_work_ms = milliseconds["max_frame_work_ms"]
            self.max_frame_work_location = location
        self.max_scan_queue = max(self.max_scan_queue, values["max_scan_queue"])
        self.max_scan_overflow = max(self.max_scan_overflow, values["max_scan_overflow"])
        self.max_frame_ms = max(self.max_frame_ms, milliseconds["max_frame_ms"])
        self.long_gaps += values["long_gaps"]
        self.max_gap_ms = max(self.max_gap_ms, milliseconds["max_gap_ms"])
        self.timing_lines += 1

    def print_summary(self):
        scan_avg = work_avg = "n/a"
        if self.timing_frames:
            scan_avg = f"{self.scan_ms_total / self.timing_frames:.4f}"
            work_avg = f"{self.frame_work_ms_total / self.timing_frames:.4f}"
        print(f"  work timing from {self.timing_lines} report line(s) ({self.timing_frames} counted frames): "
              f"queue scan {scan_avg} ms per frame (carried only; 0 in accelerate), longest {self.max_scan_ms:.3f} ms, "
              f"longest queue {self.max_scan_queue}, longest overflow {self.max_scan_overflow}; "
              f"frame-end work {work_avg} ms per frame, longest {self.max_frame_work_ms:.3f} ms")
        print(f"  longest counted frame {self.max_frame_ms:.3f} ms, gaps over 1 s left out of the frame totals "
              f"{self.long_gaps} (longest {self.max_gap_ms:.3f} ms)")
        print(f"  longest queue scan in {self.max_scan_location}, longest frame-end work in {self.max_frame_work_location}")


def log_files(arguments):
    files = []
    for argument in arguments:
        path = Path(argument)
        if path.is_dir():
            # Earlier sessions are in a folder of their own; builds up to v0.3.2-exp2 kept them beside the log.
            for name in ("PapyrusCatchUp*.log", "AdaptivePapyrusBudget*.log"):
                files += sorted((path / "PapyrusCatchUp").glob(name)) + sorted(path.glob(name))
        elif path.is_file():
            files.append(path)
        else:
            print(f"not found: {argument}")
    # The log folder and its subfolder may both have been named.
    return list({path.resolve(): path for path in files if path.is_file()}.values())


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    files = log_files(sys.argv[1:])
    if not files:
        sys.exit("no log files")
    groups = defaultdict(lambda: {"sessions": 0, "lines": 0, "short": 0, "low_lines": 0, "avg_ms_weighted": 0.0,
                                  "warnings": 0, "starts": 0, "stops": 0, "max_frame_extra_ms": 0.0, **{f: 0 for f in FIELDS}})
    timing_groups = defaultdict(WorkTiming)
    chained, slow_frames, stretch_logs, warnings, unparsed = Counter(), [], [], [], 0
    for path in files:
        text = path.read_text(encoding="utf-8-sig", errors="replace")
        # The stretch lines of this log: how many starts and stops, and the last one of them.
        stretch = {"starts": 0, "stops": 0, "last": None}
        loaded = re.search(r"Loaded (\w+) v([\d-]+) on Skyrim ([\d-]+) \(SKSE (\w+)\)", text)
        key = (loaded[2], loaded[3], loaded[4]) if loaded else ("before 0.3.1", "?", "?")
        group = groups[key]
        timing = timing_groups[key]
        group["sessions"] += 1
        for line in text.splitlines():
            if re.search(r"\] \[(W|E|C)\] ", line):
                group["warnings"] += 1
                warnings.append(f"{path.name}: {line[line.find('] [') + 2:][:200]}")
            hooked = re.search(r"VM catch-up: (.+?) call was already hooked by (.+?); calls", line)
            if hooked:
                chained[(key[1], hooked[1], hooked[2])] += 1
            if "VM catch-up slow frame:" in line or "VM catch-up paused for" in line:
                slow_frames.append(f"{path.name}: {line[line.find('VM catch-up'):][:260]}")
            for kind in ("started", "stopped"):
                prefix = f"VM catch-up: extra cycles {kind}"
                if prefix in line:
                    counter = "starts" if kind == "started" else "stops"
                    group[counter] += 1
                    stretch[counter] += 1
                    stamp = LOG_TIMESTAMP.search(line)
                    detail = line[line.find(prefix) + len(prefix):].lstrip(" ,:")
                    stretch["last"] = (kind, stamp[1] if stamp else "?", detail[:200])
            if "VM catch-up: frames=" not in line:
                continue
            values = {name: int(value) for name, value in re.findall(r"(\w+)=(\d+)(?=\s|$)", line)}
            average = re.search(r"avg_frame_ms=([\d.]+)", line)
            if "frames" not in values or not average:
                unparsed += 1
                continue
            timing.add_report(line, values, path.name)
            if values["frames"] <= SHORT_LINE_FRAMES:
                group["short"] += 1
                for name in ALWAYS_COUNTED:
                    group[name] += values.get(name, 0)
                continue
            group["lines"] += 1
            for name in FIELDS:
                group[name] += values.get(name, 0)
            group["avg_ms_weighted"] += float(average[1]) * values["frames"]
            if float(average[1]) > 20.0:
                group["low_lines"] += 1
            extra = re.search(r"max_frame_extra_ms=([\d.]+)", line)
            if extra:
                group["max_frame_extra_ms"] = max(group["max_frame_extra_ms"], float(extra[1]))
        if stretch["last"]:
            stretch_logs.append((path.name, stretch))

    print(f"{len(files)} log file(s)")
    for (version, runtime, skse), g in sorted(groups.items()):
        frames = g["frames"]
        print(f"\nplugin {version} on Skyrim {runtime} (SKSE {skse}): {g['sessions']} session(s), {g['lines']} report line(s)"
              f"{', ' + str(g['short']) + ' line(s) of at most ' + str(SHORT_LINE_FRAMES) + ' frames kept out of the frame totals' if g['short'] else ''}")
        if frames:
            share = lambda n: f"{n} ({100.0 * n / frames:.1f}%)"
            print(f"  frames {frames}, average {g['avg_ms_weighted'] / frames:.2f} ms, report lines averaging below 50 FPS: {g['low_lines']}")
            print(f"  below the engage rate {share(g['below_engage'])} (0 for logs before 0.3.2), engaged {share(g['engaged'])}, "
                  f"of those held after a load or an overrun {g['held_frames']}")
            print(f"  extra cycles {g['extra_cycles']}, extra calls {g['extra_calls']}, frames with nothing runnable {g['blocked_skips']}, "
                  f"calls passed by the skip rule {g['front_skips']}, queue rebuilds {g['order_rebuilds']}")
            print(f"  longest extra time in a frame {g['max_frame_extra_ms']:.3f} ms, overrun pauses {g['overrun_pauses']}, "
                  f"guard violations {g['guard_violations']}, warnings {g['warnings']}")
        else:
            print(f"  no counted frames, guard violations {g['guard_violations']}, warnings {g['warnings']}")
        timing = timing_groups[(version, runtime, skse)]
        if timing.timing_lines:
            timing.print_summary()
        print(f"  stretches of extra cycles started {g['starts']}, stopped {g['stops']} (0 for logs before these lines existed)")
    if chained:
        print("\nhook sites already hooked by another plugin (runtime, site, owner: sessions):")
        for (runtime, site, owner), count in sorted(chained.items()):
            print(f"  {runtime}  {site}  {owner}: {count}")
    if warnings:
        print(f"\nwarnings and errors ({len(warnings)}, first 20):")
        print("\n".join("  " + w for w in warnings[:20]))
    if stretch_logs:
        # A log whose last stretch line is a start ended while extra cycles were running: the last
        # one ran less than 30 s, plus the time since the VM last updated, before it ended. That is
        # a crash or a game closed while catch-up ran; the log does not say which.
        print(f"\nlast stretch line of each log with any ({len(stretch_logs)} log(s), last 30):")
        for name, stretch in stretch_logs[-30:]:
            kind, stamp, detail = stretch["last"]
            state = "ended while running (crash, or the game closed then)" if kind == "started" else "stopped"
            print(f"  {name}: {state}, {stretch['starts']} start(s) and {stretch['stops']} stop(s); last at {stamp}: {kind} {detail}")
    if slow_frames:
        print(f"\noverrun pauses and slow frames ({len(slow_frames)}, first 30):")
        print("\n".join("  " + s for s in slow_frames[:30]))
    if unparsed:
        print(f"\n{unparsed} report line(s) could not be read (cut off)")


if __name__ == "__main__":
    main()
