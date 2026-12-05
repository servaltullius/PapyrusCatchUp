"""Exercise the poller against a real uint32 in a short-lived Python process."""

import csv
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time
import unittest


TESTS = Path(__file__).resolve().parent
POLL = [sys.executable, "-B", str(TESTS / "poll_engine_frames.py")]
TARGET = """
import ctypes
import sys
frame = ctypes.c_uint32(0xFFFFFFFE)
print(hex(ctypes.addressof(frame)), flush=True)
for line in sys.stdin:
    frame.value = int(line)
"""
STATE_RVA = 0x1000
COUNTER_RVA = STATE_RVA + 0x4C


def write_library(path, identifier):
    # Format 2, a full uint32 ID and uint32 RVA (two '7' selectors).
    name = b"SkyrimSE.exe"
    path.write_bytes(struct.pack("<6i", 2, 1, 6, 1170, 0, len(name)) + name
                     + struct.pack("<iiBII", 8, 1, 0x77, identifier, STATE_RVA))


class FramePollTests(unittest.TestCase):
    def setUp(self):
        build = TESTS.parent / "build"
        build.mkdir(exist_ok=True)
        fixture = tempfile.TemporaryDirectory(prefix="frame-test-", dir=build)
        self.addCleanup(fixture.cleanup)
        self.folder = Path(fixture.name)
        self.library = self.folder / "versionlib-1-6-1170-0.bin"
        self.output = self.folder / "engine-render.csv"
        write_library(self.library, 411479)
        self.args = ["--address-library", str(self.library)]

    def test_resolve(self):
        result = subprocess.run(POLL + self.args + ["--resolve"], capture_output=True, text=True, check=True)
        self.assertIn("ID 411479 + 0x4C: counter RVA 0x104C", result.stdout)
        write_library(self.library, 411480)
        result = subprocess.run(POLL + self.args + ["--resolve"], capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("missing Address Library ID 411479", result.stderr)
        write_library(self.library, 411479)
        with self.library.open("r+b") as stream:
            stream.seek(12)
            stream.write(struct.pack("<i", 640))
        result = subprocess.run(POLL + self.args + ["--resolve"], capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("expected a Skyrim 1.6.1170.0 Address Library", result.stderr)

    @unittest.skipUnless(os.name == "nt", "MiniDumpWriteDump requires Windows")
    def test_stack_dump_decodes(self):
        # Keep the worker's environment out of the dump and its artifacts inside the fixture.
        target_env = {"SystemRoot": os.environ["SystemRoot"], "TMP": str(self.folder), "TEMP": str(self.folder)}
        with subprocess.Popen([sys.executable, "-I", "-B", "-S", "-c", TARGET], cwd=self.folder, env=target_env,
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as target:
            try:
                self.assertTrue(target.stdout.readline().startswith("0x"))
                command = ["pwsh", "-NoProfile", "-NonInteractive", "-File", str(TESTS / "write-game-dump.ps1"),
                           "-ProcessId", str(target.pid), "-Folder", str(self.folder)]
                pwsh_env = dict(os.environ, TMP=str(self.folder), TEMP=str(self.folder),
                                PSModuleAnalysisCachePath=str(self.folder / "modules.cache"))
                result = subprocess.run(command, env=pwsh_env, capture_output=True, text=True,
                                        check=True, timeout=30)
                self.assertIn("stacks.dmp written", result.stdout)
            finally:
                target.kill()
        result = subprocess.run([sys.executable, "-B", str(TESTS / "hang_stacks.py"),
                                 str(self.folder / "stacks.dmp"), "--depth", "2"],
                                capture_output=True, text=True, check=True, timeout=30)
        self.assertRegex(result.stdout, r"stacks\.dmp: [1-9]\d* threads")
        self.assertFalse((self.folder / "full.dmp").exists())

    @unittest.skipUnless(os.name == "nt", "ReadProcessMemory requires Windows")
    def test_reads_changed_frames_until_exit(self):
        with subprocess.Popen([sys.executable, "-I", "-B", "-S", "-c", TARGET], stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, text=True) as target:
            try:
                address = int(target.stdout.readline(), 16)
                command = POLL + [str(target.pid), hex(address - COUNTER_RVA), str(self.output)] + self.args
                with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as poller:
                    try:
                        for frame in (0xFFFFFFFE, 0xFFFFFFFF, 0, 19):
                            target.stdin.write(f"{frame}\n")
                            target.stdin.flush()
                            deadline = time.monotonic() + 10
                            while time.monotonic() < deadline:
                                if self.output.exists():
                                    with self.output.open(newline="") as stream:
                                        rows = list(csv.DictReader(stream))
                                    if rows and rows[-1]["frame"] == str(frame):
                                        break
                                if poller.poll() is not None:
                                    self.fail(poller.stderr.read())
                                time.sleep(0.01)
                            else:
                                self.fail(f"frame {frame} did not appear in the CSV")
                        target.stdin.close()
                        self.assertEqual(target.wait(timeout=10), 0)
                        self.assertEqual(poller.communicate(timeout=10), ("", ""))
                        self.assertEqual(poller.returncode, 0)
                    finally:
                        if poller.poll() is None:
                            poller.kill()
            finally:
                if target.poll() is None:
                    target.kill()
        with self.output.open(newline="") as stream:
            rows = list(csv.DictReader(stream))
        self.assertEqual([int(row["frame"]) for row in rows], [0xFFFFFFFE, 0xFFFFFFFF, 0, 19])
        ticks = [int(row["qpc"]) for row in rows]
        self.assertGreater(ticks[0], 0)
        self.assertTrue(all(left < right for left, right in zip(ticks, ticks[1:])))
        # A bad address in a live process must not look like a clean target exit.
        result = subprocess.run(POLL + [str(os.getpid()), "0", str(self.output)] + self.args, capture_output=True)
        self.assertNotEqual(result.returncode, 0)


if __name__ == "__main__":
    unittest.main()
