"""Exercise the Save93 analysis CLIs with small GameplayTrace.cpp captures."""

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


TESTS = Path(__file__).resolve().parent
TRIALS = (
    # enabled, handlers, time from the final E signal to the last root pop (ms), foreground_pct
    (False, 174, 100, 100.0), (True, 174, 80, 100.0), (True, 202, 300, 95.0), (False, 174, 140, 99.0),
    (True, 174, 2000, 94.9), (False, 202, 400, 100.0), (False, 203, 700, 100.0), (True, 174, 60, 100.0),
)


def write_capture(folder, fps, trials):
    folder.mkdir(parents=True)
    (folder / "environment.txt").write_text(f"FramerateLimit={fps}\nTraceMode=catchup-ab\n", encoding="utf-8")
    # The DLL logs QPC ticks, writes numeric stack/depth/thread/detail and quotes all three names.
    log = ["gameplay trace start form=FEC6580E qpc_hz=10000000 single_change=true"]
    events = ["trial,qpc,kind,stack,depth,name1,name2,name3,thread,detail"]
    render = ["qpc,frame"]
    for index, (enabled, handlers, drain, pct) in enumerate(trials, start=1):
        start = 100_000_000 * index
        flag = str(enabled).lower()
        log.append(f"gameplay window trial={index} equip=true enabled={flag} cells=false qpc={start}")
        previous_rows = len(events)

        def record(ms, kind, stack, name=""):
            class_name = "ArmorMonitor" if name else ""
            events.append(f'{index},{start + ms * 10000},{kind},{stack},0,"{class_name}","","{name}",0,0')

        # SingleChange issues a second request four seconds after the first.
        record(0, "u", 4274403342)
        record(10, "U", 4274403342)
        for stack in range(1, handlers):
            # The three measured waits are 2, 20 and 70 ms. All other roots enter directly.
            wait = {1: 2, 2: 20, 3: 70}.get(stack)
            if wait is not None:
                record(10, "Q", stack)
            record(10 + (wait or 0), "P", stack, "OnObjectUnequipped")
            record(11 + (wait or 0), "O", stack, "OnObjectUnequipped")
        record(4000, "e", 4274403342)
        record(4010, "E", 4274403342)
        record(4012, "P", handlers, "OnObjectEquipped")
        record(4010 + drain, "O", handlers, "OnObjectEquipped")

        log.append(f"gameplay end trial={index} qpc={start + 80_000_000} foreground_pct={pct:.1f}")
        cycles, calls, pauses = (2, 5, 1) if enabled else (0, 0, 0)
        log.append(
            f"catch-up trial={index} enabled={flag} skip_blocked={flag} target_hz=84 "
            f"frames={fps * 8 if enabled else 0} slow={fps * 8 if enabled else 0} engaged={int(enabled)} "
            f"avg_frame_ms={1000 / fps if enabled else 0:.3f} cycles={cycles} with_tasklets={cycles} "
            f"extra_calls={calls} leftover_tasklets=0 idle_stops=0 time_stops=0 blocked_stops=0 "
            f"blocked_skips=0 guard_violations=0 direct_changes=0 change_call_holds=0 front_skips=0 "
            f"order_rebuilds=0 frozen_stops=0 held_frames=0 overrun_pauses={pauses} extra_ms_total=0.000 "
            "extra_ms_per_frame=0.0000 max_frame_extra_ms=0.000 max_update_ms=0.000 max_batch_ms=0.000"
        )
        log.append(f"gameplay result trial={index} equip=true enabled={flag} actions=2 "
                   f"events={len(events) - previous_rows} player=00000000 promoted=0 peak=0 probes="
                   + ",".join(["30.000"] * 32))
        # A missed counter step splits the 60 ms poll gap into two 30 ms frames.
        for delta_ms, frame in ((0, 1), (20, 2), (80, 4), (8000, 5)):
            render.append(f"{start + delta_ms * 10000},{10 * index + frame}")
    log.append("gameplay trace complete")
    (folder / "vm.log").write_text("".join(f"[18:58:31.974] [45536] [I] {line}\n" for line in log),
                                   encoding="utf-8")
    (folder / "vm-events.csv").write_text("\n".join(events) + "\n", encoding="utf-8")
    (folder / "engine-render.csv").write_text("\n".join(render) + "\n", encoding="utf-8")


def run_script(script, *args):
    return subprocess.run([sys.executable, "-B", "-X", "utf8", TESTS / script, *args],
                          check=True, capture_output=True, encoding="utf-8").stdout


class CatchUpReports(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        scratch = TESTS.parent / "build"
        scratch.mkdir(exist_ok=True)
        cls.temp = tempfile.TemporaryDirectory(dir=scratch)
        cls.addClassCleanup(cls.temp.cleanup)
        cls.series = Path(cls.temp.name) / "series"
        cls.first = cls.series / "01-30"
        write_capture(cls.first, 30, TRIALS)
        write_capture(cls.series / "02-42", 42, [(e, n, 2 * ms, fg) for e, n, ms, fg in TRIALS])
        second_ms = (90, 70, 300, 100, 2000, 400, 700, 80)
        write_capture(cls.series / "03-30", 30,
                      [(e, n, ms, fg) for (e, n, _, fg), ms in zip(TRIALS, second_ms)])

    def test_release_summary_with_work_timing(self):
        log = Path(self.temp.name) / "PapyrusCatchUp-work-timing.log"
        summary = (
            "VM catch-up: frames={frames} slow={frames} below_engage={frames} engaged=2 avg_frame_ms=25.00 "
            "extra_cycles={cycles} with_tasklets={cycles} extra_calls={calls} leftover_tasklets=0 "
            "idle_stops=2 time_stops=0 blocked_stops=0 "
            "blocked_skips=0 front_skips=0 order_rebuilds=0 guard_violations=0 direct_changes=0 frozen_stops=0 "
            "held_frames=0 overrun_pauses=0 gate_closes=0 extra_ms_per_frame=0.1000 max_frame_extra_ms=0.400 "
            "max_update_ms=0.200 max_batch_ms=0.200 slowest_batch_tasklets=2 max_batch_tasklets=2 "
            "scan_ms_per_frame=0.0500 max_scan_ms=0.120 max_scan_queue=18 max_scan_overflow=2 "
            "frame_work_ms_per_frame=0.1500 max_frame_work_ms=0.450 max_frame_ms=30.000 long_gaps=1 max_gap_ms=1250.000"
        )
        log.write_text(
            f"[18:58:31.974] [45536] [I] {summary.format(frames=6, cycles=2, calls=5)}\n"
            f"[18:58:38.036] [45536] [I] {summary.format(frames=3, cycles=1, calls=2)}\n",
            encoding="utf-8",
        )
        report = run_script("summarize_play_logs.py", log)
        self.assertIn("1 report line(s)", report)
        self.assertIn("1 line(s) of at most 5 frames kept out of the frame totals", report)
        self.assertIn("frames 6, average 25.00 ms", report)
        self.assertIn("extra cycles 3, extra calls 7", report)
        self.assertIn("0.400", report)
        self.assertNotIn("could not be read", report)
        self.assertEqual(report.splitlines()[-4:-1], [
            "  work timing from 2 report line(s) (6 counted frames): queue scan 0.0500 ms per frame "
            "(carried only; 0 in accelerate), longest 0.120 ms, longest queue 18, longest overflow 2; "
            "frame-end work 0.1500 ms per frame, longest 0.450 ms",
            "  longest counted frame 30.000 ms, gaps over 1 s left out of the frame totals 2 (longest 1250.000 ms)",
            "  longest queue scan in PapyrusCatchUp-work-timing.log at [18:58:31.974], "
            "longest frame-end work in PapyrusCatchUp-work-timing.log at [18:58:31.974]",
        ])

    def test_release_summary_with_mixed_work_timing(self):
        log = Path(self.temp.name) / "PapyrusCatchUp-mixed.log"
        log.write_text(
            "[18:59:00.000] [45536] [I] Loaded PapyrusCatchUp v0-3-2-1 on Skyrim 1-6-1170-0 (SKSE 02020080)\n"
            "[18:59:00.500] [45536] [I] VM catch-up: frames=100 avg_frame_ms=25.00\n"
            "[18:59:01.000] [45536] [I] VM catch-up: frames=8 avg_frame_ms=25.00 "
            "scan_ms_per_frame=0.0200 max_scan_ms=0.090 max_scan_queue=28 max_scan_overflow=1 "
            "frame_work_ms_per_frame=0.0800 max_frame_work_ms=0.400 max_frame_ms=50.000 long_gaps=1 max_gap_ms=1200.000\n"
            "[18:59:02.000] [45536] [I] VM catch-up: frames=12 avg_frame_ms=25.00 "
            "scan_ms_per_frame=0.0700 max_scan_ms=0.140 max_scan_queue=16 max_scan_overflow=4 "
            "frame_work_ms_per_frame=0.1800 max_frame_work_ms=0.800 max_frame_ms=100.000 long_gaps=2 max_gap_ms=1400.000\n"
            "[18:59:03.000] [45536] [I] VM catch-up: frames=5 avg_frame_ms=25.00 "
            "scan_ms_per_frame=0.2000 max_scan_ms=0.990 max_scan_queue=20 max_scan_overflow=3 "
            "frame_work_ms_per_frame=0.1000 max_frame_work_ms=0.600 max_frame_ms=120.000 long_gaps=3 max_gap_ms=2500.000\n"
            "[18:59:04.000] [45536] [I] VM catch-up: frames=60 avg_frame_ms=25.00 "
            "scan_ms_per_frame=9.0000 max_scan_ms=99.000 max_scan_queue=99 max_scan_overflow=99 "
            "frame_work_ms_per_frame=9.0000 max_frame_work_ms=99.000 max_frame_ms=990.000 long_gaps=99\n",
            encoding="utf-8",
        )
        report = run_script("summarize_play_logs.py", log)
        # Scan: (8 * .0200 + 12 * .0700) / 20 = .0500. Work: (8 * .0800 + 12 * .1800) / 20 = .1400.
        self.assertEqual(report, (
            "1 log file(s)\n\n"
            "plugin 0-3-2-1 on Skyrim 1-6-1170-0 (SKSE 02020080): 1 session(s), 4 report line(s), "
            "1 line(s) of at most 5 frames kept out of the frame totals\n"
            "  frames 180, average 25.00 ms, report lines averaging below 50 FPS: 4\n"
            "  below the engage rate 0 (0.0%) (0 for logs before 0.3.2), engaged 0 (0.0%), "
            "of those held after a load or an overrun 0\n"
            "  extra cycles 0, extra calls 0, frames with nothing runnable 0, calls passed by the skip rule 0, "
            "queue rebuilds 0\n"
            "  longest extra time in a frame 0.000 ms, overrun pauses 0, guard violations 0, warnings 0\n"
            "  work timing from 3 report line(s) (20 counted frames): queue scan 0.0500 ms per frame "
            "(carried only; 0 in accelerate), longest 0.990 ms, longest queue 28, longest overflow 4; "
            "frame-end work 0.1400 ms per frame, longest 0.800 ms\n"
            "  longest counted frame 120.000 ms, gaps over 1 s left out of the frame totals 6 (longest 2500.000 ms)\n"
            "  longest queue scan in PapyrusCatchUp-mixed.log at [18:59:03.000], "
            "longest frame-end work in PapyrusCatchUp-mixed.log at [18:59:02.000]\n"
            "  stretches of extra cycles started 0, stopped 0 (0 for logs before these lines existed)\n"
        ))

    def test_release_summary_without_work_timing(self):
        log = Path(self.temp.name) / "PapyrusCatchUp-old.log"
        log.write_text(
            "[18:59:00.000] [45536] [I] Loaded PapyrusCatchUp v0-3-2-1 on Skyrim 1-6-1170-0 (SKSE 02020080)\n"
            "[18:59:01.000] [45536] [I] VM catch-up: frames=10 avg_frame_ms=25.00 extra_cycles=5 extra_calls=7\n",
            encoding="utf-8",
        )
        report = run_script("summarize_play_logs.py", log)
        self.assertEqual(report, (
            "1 log file(s)\n\n"
            "plugin 0-3-2-1 on Skyrim 1-6-1170-0 (SKSE 02020080): 1 session(s), 1 report line(s)\n"
            "  frames 10, average 25.00 ms, report lines averaging below 50 FPS: 1\n"
            "  below the engage rate 0 (0.0%) (0 for logs before 0.3.2), engaged 0 (0.0%), "
            "of those held after a load or an overrun 0\n"
            "  extra cycles 5, extra calls 7, frames with nothing runnable 0, calls passed by the skip rule 0, "
            "queue rebuilds 0\n"
            "  longest extra time in a frame 0.000 ms, overrun pauses 0, guard violations 0, warnings 0\n"
            "  stretches of extra cycles started 0, stopped 0 (0 for logs before these lines existed)\n"
        ))

    def test_release_summary_with_only_short_work_timing(self):
        log = Path(self.temp.name) / "PapyrusCatchUp-short.log"
        log.write_text(
            "[18:59:01.000] [45536] [I] VM catch-up: frames=5 avg_frame_ms=25.00 "
            "scan_ms_per_frame=0.0000 max_scan_ms=0.000 max_scan_queue=0 max_scan_overflow=0 "
            "frame_work_ms_per_frame=0.0300 max_frame_work_ms=0.150 max_frame_ms=30.000 long_gaps=0 max_gap_ms=0.000\n",
            encoding="utf-8",
        )
        report = run_script("summarize_play_logs.py", log)
        self.assertEqual(report.splitlines()[-4:-1], [
            "  work timing from 1 report line(s) (0 counted frames): queue scan n/a ms per frame "
            "(carried only; 0 in accelerate), longest 0.000 ms, longest queue 0, longest overflow 0; "
            "frame-end work n/a ms per frame, longest 0.150 ms",
            "  longest counted frame 30.000 ms, gaps over 1 s left out of the frame totals 0 (longest 0.000 ms)",
            "  longest queue scan in PapyrusCatchUp-short.log at [18:59:01.000], "
            "longest frame-end work in PapyrusCatchUp-short.log at [18:59:01.000]",
        ])

    def test_grouped_drain(self):
        # Supplying both the series and its first launch must count that launch once.
        report = run_script("summarize_catchup_runs.py", self.series, self.first)
        group = report.split("trace=catchup-ab fps=30 handlers=174\n")[1].split("trace=")[0]
        self.assertIn("off n=4 mean_ms=107.500 median_ms=100.000 min_ms=90.000 max_ms=140.000", group)
        self.assertIn("on n=4 mean_ms=72.500 median_ms=75.000 min_ms=60.000 max_ms=80.000", group)
        self.assertIn("cycles=12 extra_calls=30 guard_violations=0 overrun_pauses=6", group)
        self.assertIn("mean_drain_reduction=32.6%", group)
        self.assertIn("median_drain_reduction=25.0%", group)
        self.assertEqual(report.count("trial=5 mode=on handlers=174: foreground_pct=94.9"), 3)
        group = report.split("trace=catchup-ab fps=30 handlers=202\n")[1].split("trace=")[0]
        self.assertIn("on n=2 mean_ms=300.000", group)
        self.assertIn("mean_drain_reduction=25.0%", group)
        group = report.split("trace=catchup-ab fps=30 handlers=203\n")[1].split("trace=")[0]
        self.assertIn("off n=2 mean_ms=700.000", group)
        self.assertIn("on n=0 mean_ms=n/a", group)
        self.assertIn("median_drain_reduction=n/a", group)
        group = report.split("trace=catchup-ab fps=42 handlers=174\n")[1].split("trace=")[0]
        self.assertIn("off n=2 mean_ms=240.000", group)
        self.assertIn("on n=2 mean_ms=140.000", group)

    def test_failed_capture(self):
        capture = Path(self.temp.name) / "failed"
        capture.mkdir()
        (capture / "vm.log").write_text(
            "[18:58:31.974] [45536] [E] gameplay trace aborted: catch-up trial=2 enabled=true "
            "frames=239 cycles=3 guard_violations=1\n", encoding="utf-8")
        (capture / "summary.txt").write_text("status=failed\n", encoding="utf-8")
        report = run_script("summarize_catchup_runs.py", capture, self.first)
        self.assertIn("cycles=3 extra_calls=n/a guard_violations=1 overrun_pauses=n/a", report)
        self.assertIn("on n=2 mean_ms=70.000", report)

    def test_unreadable_capture(self):
        # One damaged capture must not take the report of the others with it, nor leave half its trials in it.
        broken = Path(self.temp.name) / "broken"
        write_capture(broken, 30, TRIALS)
        log = (broken / "vm.log").read_text(encoding="utf-8")
        (broken / "vm.log").write_text(log.replace("catch-up trial=8 ", "catch-up lost=8 "), encoding="utf-8")
        result = subprocess.run([sys.executable, "-B", "-X", "utf8", TESTS / "summarize_catchup_runs.py", broken, self.first],
                                capture_output=True, encoding="utf-8")
        self.assertEqual(result.returncode, 1)
        self.assertIn("(unreadable: KeyError", result.stdout)
        self.assertIn("on n=2 mean_ms=70.000", result.stdout)

    def test_incompatible_settings(self):
        other = Path(self.temp.name) / "single"
        write_capture(other, 30, TRIALS)
        with (other / "environment.txt").open("a", encoding="utf-8") as stream:
            stream.write("SingleChange=true\n")
        report = run_script("summarize_catchup_runs.py", self.first, other)
        self.assertEqual(report.count("trace=catchup-ab fps=30 handlers=174\n"), 2)
        self.assertEqual(report.count("on n=2 mean_ms=70.000"), 2)
        self.assertIn("Conditions SingleChange=true", report)
        self.assertIn(str(other), report)

    def test_per_launch_analyzers(self):
        # Only the per-trial rows of analyze_catchup_ab are comparable at matched handler counts.
        report = run_script("analyze_catchup_ab.py", self.first)
        self.assertIn("1 off false 2 2 174 0 100.000 0 0.000 0 0 0", report)
        self.assertIn("3 on true 2 2 202 0 300.000 240 33.333 2 2 5", report)
        report = run_script("analyze_wait_buckets.py", self.first, "33.333")
        self.assertIn("1 off 174 33.3 3 1 1 1 33.3 33.3", report)
        self.assertIn("3 on 202 33.3 3 1 1 1 33.3 33.3", report)
        report = run_script("analyze_engine_frames.py", self.first)
        self.assertIn("1 off 3 26.667 30.000 30.000 30.000 30.000", report)
        self.assertIn("on: frames=12 avg_ms=26.667 median_ms=30.000 p95_ms=30.000 p99_ms=30.000 max_ms=30.000",
                      report)


if __name__ == "__main__":
    unittest.main()
