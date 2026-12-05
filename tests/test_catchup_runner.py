"""Exercise the Save93 runner with an isolated MO2 tree. Never start a game or a mod manager."""

import ctypes
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time
import unittest

from test_poll_engine_frames import write_library
from test_catchup_summary import TRIALS, write_capture


TESTS = Path(__file__).resolve().parent
RUNNER = TESTS / "run-catchup-ab.ps1"
PROFILE = "APB-CatchUp-Test"
MODS = ("+APB CatchUp Test\n+Papyrus Tweaks NG 4.2.1\n-Papyrus Catch-Up 0.3.2\n"
        "-APB CatchUp Release Test\n-Adaptive Papyrus Budget 0.3.0\n+TAKEALOOK - MCM and INI\n")
PAPYRUS = ("; 원본\r\n[VM Tweaks (Tweaks that directly alter the script engine)]\r\n"
           "iMaxOpsPerFrame = 500\n[Experimental]\r\nbSpeedUpNativeCalls = true ; timing\r\n").encode("cp949")
LIMITER = "; 값\r\n[Render]\r\nFramerateLimit = 0 ; display\nEnableVSync = false\r\n".encode("utf-8-sig")
MO2_INI = "[General]\r\nselected_profile=원래 프로필\r\n".encode("utf-16")
# After a launch selected the test profile and the user changed something else in MO2.
MO2_INI_RESTORED = "[General]\r\nselected_profile=원래 프로필\r\nchanged_by_user=1\r\n".encode("utf-16")

# Use real files and the real PowerShell entry point. Supply process state at the OS boundary.
PREAMBLE = """
$ErrorActionPreference = 'Stop'
$fixtureArgs = $env:FIXTURE_ARGS | ConvertFrom-Json -AsHashtable
function Get-Process {
    [CmdletBinding()] param([string[]]$Name)
    if ($env:FIXTURE_PROCESS -and $env:FIXTURE_PROCESS -in $Name) {
        [pscustomobject]@{ Name=$env:FIXTURE_PROCESS; Id=123456 }
    }
}
function Invoke-CimMethod { throw 'Fixture launch rejected' }
function Stop-Process { throw 'Fixture does not own a game or MO2 process' }
"""


def snapshot(root):
    # Include directories and file modification times to catch writes that restore identical bytes.
    return {p.relative_to(root): None if p.is_dir() else (p.read_bytes(), p.stat().st_mtime_ns)
            for p in root.rglob("*")}


class CatchupRunnerTest(unittest.TestCase):
    def setUp(self):
        build = TESTS.parent / "build"
        build.mkdir(exist_ok=True)
        fixture = tempfile.TemporaryDirectory(prefix="catchup-runner-", dir=build)
        self.addCleanup(fixture.cleanup)
        self.temp = Path(fixture.name)
        self.tree = self.temp / "fixture"
        self.mo2 = self.tree / "MO2 with spaces"
        self.output = self.tree / "capture output"
        self.plugins = self.mo2 / "mods" / "APB CatchUp Test" / "SKSE" / "Plugins"
        self.plugins.mkdir(parents=True)
        self.limiter = self.plugins / "SSEDisplayTweaks_Custom.ini"
        self.limiter.write_bytes(LIMITER)
        self.override = self.plugins / "PapyrusTweaks.ini"
        self.source = self.mo2 / "mods" / "TAKEALOOK - MCM and INI" / "SKSE" / "Plugins" / self.override.name
        self.source.parent.mkdir(parents=True)
        self.source.write_bytes(PAPYRUS)
        self.exe = self.mo2 / "ModOrganizer.exe"
        self.exe.write_bytes(b"unexecutable test fixture")
        self.ini = self.mo2 / "ModOrganizer.ini"
        self.ini.write_bytes(MO2_INI)
        self.dll = self.tree / "APBGameplayTrace.dll"
        self.dll.write_bytes(b"test trace DLL")
        self.loader = self.plugins / "APBTestSaveLoader.dll"
        self.loader.write_bytes(b"test save loader DLL")
        self.profile = self.mo2 / "profiles" / PROFILE
        saves = self.profile / "saves"
        saves.mkdir(parents=True)
        self.save = saves / "Save93_fixture.ess"
        self.save.touch()
        self.custom = self.profile / "skyrimcustom.ini"
        self.custom.write_bytes(b"[Papyrus]\r\nbEnableProfiling=1\r\n")
        self.modlist = self.profile / "modlist.txt"
        self.modlist.write_bytes(MODS.encode("utf-8-sig"))
        self.library = self.tree / "versionlib-1-6-1170-0.bin"
        write_library(self.library, 411479)
        self.args = {"Prefix": "fixture", "Mo2Root": str(self.mo2), "OutputRoot": str(self.output),
                     "DllPath": str(self.dll), "AddressLibrary": str(self.library)}

    def shell(self, script, *, process="", args=None, background=False):
        env = os.environ.copy()
        env.update(FIXTURE_ARGS=json.dumps(self.args if args is None else args), FIXTURE_RUNNER=str(RUNNER),
                   FIXTURE_PROCESS=process, FIXTURE_TEMP=str(self.temp), FIXTURE_INI=str(self.ini),
                   TEMP=str(self.temp), TMP=str(self.temp), PYTHONDONTWRITEBYTECODE="1",
                   POWERSHELL_TELEMETRY_OPTOUT="1", POWERSHELL_UPDATECHECK="Off",
                   PSModuleAnalysisCachePath=str(self.temp / "module-cache"))
        command = ["pwsh", "-NoProfile", "-NonInteractive", "-Command", PREAMBLE + script]
        common = dict(cwd=TESTS.parent, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                      encoding="utf-8", errors="replace")
        if background:
            return subprocess.Popen(command, **common)
        return subprocess.run(command, timeout=45, **common)

    def preflight(self, label=None, *, prefix="fixture", process="", output_root=None):
        before = snapshot(self.tree)
        args = dict(self.args, Prefix=prefix, OutputRoot=str(output_root or self.output))
        result = self.shell("& $env:FIXTURE_RUNNER @fixtureArgs -Preflight\nexit $LASTEXITCODE",
                            args=args, process=process)
        self.assertEqual(before, snapshot(self.tree), "Preflight changed the fixture")
        if label is None:
            self.assertEqual(result.returncode, 0, result.stdout)
            self.assertRegex(result.stdout, r"(?m)^OK\b")
            self.assertNotRegex(result.stdout, r"(?m)^FAIL\b")
        else:
            self.assertNotEqual(result.returncode, 0, result.stdout)
            self.assertRegex(result.stdout, rf"(?im)^FAIL\b[^\r\n]*{label}")
        return result.stdout

    def test_preflight(self):
        self.preflight()
        for process in ("SkyrimSE", "ModOrganizer"):
            with self.subTest(process=process):
                self.preflight("process", process=process)

        bad_inputs = [
            ("MO2 executable", self.exe, None),
            ("ModOrganizer.ini", self.ini, None),
            ("trace DLL", self.dll, None),
            ("save loader DLL", self.loader, None),
            ("Save93", self.save, None),
            ("Save93", self.save.with_name("Save93_duplicate.ess"), b"second save"),
            ("bEnableProfiling", self.custom, b"[Papyrus]\nbEnableProfiling=0\n"),
            ("bEnableProfiling", self.custom, b"[General]\nbEnableProfiling=1\n[Papyrus]\n;bEnableProfiling=1\n"),
            ("FramerateLimit", self.limiter, b"[Render]\n;FramerateLimit = 0\n"),
            ("bSpeedUpNativeCalls", self.source, PAPYRUS.replace(b"bSpeedUpNativeCalls", b"unrelated")),
            ("iMaxOpsPerFrame", self.source, PAPYRUS.replace(b"iMaxOpsPerFrame", b"unrelated")),
            ("iMaxOpsPerFrame", self.override, PAPYRUS.replace(b"iMaxOpsPerFrame", b"unrelated")),
            ("APB CatchUp Test", self.modlist, MODS.replace("+APB CatchUp Test", "-APB CatchUp Test").encode()),
            ("frame counter", self.library, None),
        ]
        for mod in ("Papyrus Catch-Up 0.3.2", "APB CatchUp Release Test", "Adaptive Papyrus Budget 0.3.0"):
            bad_inputs.append(("conflicting mods", self.modlist, MODS.replace("-" + mod, "+" + mod).encode()))
        for label, path, value in bad_inputs:
            with self.subTest(check=label, file=path.name, value=value):
                old = path.read_bytes() if path.exists() else None
                if value is None:
                    path.unlink()
                else:
                    path.write_bytes(value)
                try:
                    self.preflight(label)
                finally:
                    if old is None:
                        path.unlink()
                    else:
                        path.write_bytes(old)
        write_library(self.library, 411480)
        self.preflight("frame counter")
        write_library(self.library, 411479)
        other = self.profile.with_name("unselected")
        self.profile.rename(other)
        self.preflight("profile")
        other.rename(self.profile)
        taken = self.output / "fixture"
        taken.mkdir(parents=True)
        (taken / "keep.txt").write_bytes(b"previous capture")
        self.preflight("output")

    def test_existing_override_restored(self):
        existing = PAPYRUS.replace(b"true", b"false") + b"; test profile only\n"
        self.override.write_bytes(existing)
        result = self.shell("""
. $env:FIXTURE_RUNNER @fixtureArgs -SpeedUpNativeCalls on
Backup-Settings
try {
    Set-RunSettings 30
    $plugins = Join-Path $fixtureArgs.Mo2Root 'mods/APB CatchUp Test/SKSE/Plugins'
    Copy-Item -LiteralPath (Join-Path $plugins 'SSEDisplayTweaks_Custom.ini') -Destination (Join-Path $env:FIXTURE_TEMP 'active-limit')
    Copy-Item -LiteralPath (Join-Path $plugins 'PapyrusTweaks.ini') -Destination (Join-Path $env:FIXTURE_TEMP 'active-tweaks')
    $ini = [IO.File]::ReadAllText($env:FIXTURE_INI)
    $ini = [regex]::Replace($ini, 'selected_profile=[^\r\n]*', 'selected_profile=@ByteArray(APB-CatchUp-Test)')
    [IO.File]::WriteAllText($env:FIXTURE_INI, $ini + "changed_by_user=1`r`n", [Text.Encoding]::Unicode)
} finally {
    Restore-Settings
}
""")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual((self.temp / "active-limit").read_bytes(), LIMITER.replace(b"= 0", b"= 30"))
        self.assertEqual((self.temp / "active-tweaks").read_bytes(), existing.replace(b"false", b"true"))
        self.assertEqual(self.limiter.read_bytes(), LIMITER)
        self.assertEqual(self.override.read_bytes(), existing)
        self.assertEqual(self.source.read_bytes(), PAPYRUS)
        self.assertEqual(self.ini.read_bytes(), MO2_INI_RESTORED)
        self.preflight(prefix="second")

    def test_failed_launches_report_all_four_limits(self):
        result = self.shell(r"""
function Invoke-CimMethod {
    param($ClassName, $MethodName, $Arguments)
    if ($ClassName -ne 'Win32_Process' -or $MethodName -ne 'Create') { throw 'Unexpected WMI call' }
    $path = Join-Path $fixtureArgs.Mo2Root 'mods/APB CatchUp Test/SKSE/Plugins/SSEDisplayTweaks_Custom.ini'
    $active = [regex]::Match([IO.File]::ReadAllText($path), 'FramerateLimit\s*=\s*(\d+)').Groups[1].Value
    [IO.File]::AppendAllText((Join-Path $env:FIXTURE_TEMP 'attempts'), "$active $($Arguments.CommandLine)`n")
    @{ ReturnValue = 2; ProcessId = 0 }
}
function Start-Sleep { }
& $env:FIXTURE_RUNNER @fixtureArgs
exit $LASTEXITCODE
""")
        self.assertNotEqual(result.returncode, 0, result.stdout)
        attempts = (self.temp / "attempts").read_text(encoding="utf-8").splitlines()
        self.assertEqual([line.split(" ", 1)[0] for line in attempts], ["30", "42", "30", "42"])
        for line in attempts:
            for assignment in ("APB_TEST_SAVE=Save93_fixture", "APB_STRESS=0", "APB_GAMEPLAY_TRACE=catchup-ab",
                               "APB_CATCHUP_ENGAGE=50", "APB_CATCHUP_TARGET=84", "APB_CATCHUP_MODE=accelerate",
                               "APB_CATCHUP_SKIP=1", "APB_CATCHUP_DIRECT=1"):
                self.assertIn(assignment, line)
        digest = hashlib.sha256(self.dll.read_bytes()).hexdigest()
        for index, limit in enumerate((30, 42, 30, 42), 1):
            run = self.output / "fixture" / f"{index:02d}-{limit}fps"
            summary = (run / "summary.txt").read_text(encoding="utf-8-sig").lower()
            self.assertIn("status=failed", summary)
            environment = (run / "environment.txt").read_text(encoding="utf-8-sig")
            for condition in (f"FramerateLimit={limit}", "TraceMode=catchup-ab", "CatchUpMode=accelerate",
                              "Target=84", "EngageBelow=50", "SkipWaitingCalls=True", "SingleChange=False",
                              "SpeedUpNativeCalls=off", "Direct=1", "+Papyrus Tweaks NG 4.2.1",
                              "+APB CatchUp Test", "iMaxOpsPerFrame"):
                self.assertIn(condition, environment)
            self.assertIn(digest, environment.lower())
        self.assertEqual((self.plugins / self.dll.name).read_bytes(), self.dll.read_bytes())
        self.assertEqual(self.limiter.read_bytes(), LIMITER)
        self.assertFalse(self.override.exists())
        self.assertEqual(self.ini.read_bytes(), MO2_INI)

    def test_forced_termination_and_recovery(self):
        child = self.shell("""
. $env:FIXTURE_RUNNER @fixtureArgs
Backup-Settings
Set-RunSettings 42
    $ini = [IO.File]::ReadAllText($env:FIXTURE_INI)
    $ini = [regex]::Replace($ini, 'selected_profile=[^\r\n]*', 'selected_profile=@ByteArray(APB-CatchUp-Test)')
    [IO.File]::WriteAllText($env:FIXTURE_INI, $ini + "changed_by_user=1`r`n", [Text.Encoding]::Unicode)
[IO.File]::WriteAllText((Join-Path $env:FIXTURE_TEMP 'ready'), 'ready')
Start-Sleep -Seconds 120
""", background=True)
        try:
            ready = self.temp / "ready"
            deadline = time.monotonic() + 20
            while not ready.exists():
                if child.poll() is not None:
                    self.fail(child.stdout.read())
                self.assertLess(time.monotonic(), deadline, "Timed out waiting for the settings change")
                time.sleep(0.05)
            self.assertEqual(self.limiter.read_bytes(), LIMITER.replace(b"= 0", b"= 42"))
            self.assertEqual(self.override.read_bytes(), PAPYRUS.replace(b"true", b"false"))
        finally:
            child.kill()
            child.communicate(timeout=10)

        message = self.preflight("recovery", prefix="second", output_root=self.tree / "another output")
        self.assertIn("-Recover", message)
        result = self.shell("& $env:FIXTURE_RUNNER @fixtureArgs -Recover\nexit $LASTEXITCODE")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(self.limiter.read_bytes(), LIMITER)
        self.assertFalse(self.override.exists())
        self.assertEqual(self.source.read_bytes(), PAPYRUS)
        self.assertEqual(self.ini.read_bytes(), MO2_INI_RESTORED)
        self.preflight(prefix="second")

    def test_limits_as_one_string(self):
        # `pwsh -File` hands over "30,42" as text.
        def run(limits):
            command = ["pwsh", "-NoProfile", "-NonInteractive", "-File", str(RUNNER), "-Preflight", "-Limits", limits]
            command += [part for key, value in self.args.items() for part in (f"-{key}", value)]
            return subprocess.run(command, capture_output=True, encoding="utf-8", errors="replace", timeout=45)
        self.assertRegex(run("30,42").stdout, r"(?m)^OK   frame limits 30, 42\s*$")
        refused = run("3042")
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn("-Limits takes frame limits", refused.stdout + refused.stderr)

    def test_settings_must_win(self):
        overwrite = self.mo2 / "overwrite" / "SKSE" / "Plugins"
        overwrite.mkdir(parents=True)
        (overwrite / "PapyrusTweaks.ini").write_bytes(PAPYRUS)
        self.preflight("settings priority")

    def test_waits_for_another_game(self):
        result = self.shell("""
. $env:FIXTURE_RUNNER @fixtureArgs
$script:calls = 0
function Get-Process { [CmdletBinding()] param([string[]]$Name) if (++$script:calls -le 3) { 'busy' } }
function Start-Sleep { }
Wait-Idle 1
"waited calls=$script:calls"
$script:calls = 0
try { Wait-Idle 0 } catch { "refused: $($_.Exception.Message)" }
""")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("waited calls=4", result.stdout)
        self.assertIn("refused: Skyrim or MO2 was still running", result.stdout)

    def test_trace_loop(self):
        source = self.temp / "trace source"
        write_capture(source, 30, TRIALS)
        partial_csv = "\n".join((source / "vm-events.csv").read_text().splitlines()[:2]) + "\n"
        (source / "partial.csv").write_bytes(partial_csv.encode())
        abort = "[18:58:31.974] [45536] [E] gameplay trace aborted: no equipped weapon or body armor"
        (source / "abort.log").write_bytes(abort.encode())
        logs = self.temp / "fake SKSE logs"
        logs.mkdir()
        # A stale display log must never be copied into any of the three launches.
        (logs / "SSEDisplayTweaks.log").write_bytes(b"previous display log")
        for outcome in ("complete", "analysis", "aborted", "exited"):
            with self.subTest(outcome=outcome):
                result = self.shell("""
. $env:FIXTURE_RUNNER @fixtureArgs -SingleChange
$source = Join-Path $env:FIXTURE_TEMP 'trace source'
$logs = Join-Path $env:FIXTURE_TEMP 'fake SKSE logs'
function Start-TraceGame($Launch, $Environment) {
    $vm = Join-Path $logs 'APBGameplayTrace.log'
    $csv = Join-Path $logs 'APBGameplayTrace.csv'
    $trace = if ($Prefix -eq 'aborted') { 'abort.log' } else { 'vm.log' }
    $events = if ($Prefix -in 'complete','analysis') { 'vm-events.csv' } else { 'partial.csv' }
    [IO.File]::WriteAllBytes($vm, [IO.File]::ReadAllBytes((Join-Path $source $trace)))
    [IO.File]::WriteAllBytes($csv, [IO.File]::ReadAllBytes((Join-Path $source $events)))
    [IO.File]::WriteAllText((Join-Path $logs 'APBTestSaveLoader.log'), 'current loader')
    # A game which exited without writing its trace leaves a previous completed log in place.
    if ($Prefix -eq 'exited') { [IO.File]::SetLastWriteTimeUtc($vm, [datetime]::UtcNow.AddDays(-1)) }
    $Launch.Game = [pscustomobject]@{ Id=101; MainModule=@{BaseAddress=[IntPtr]65536}
        HasExited=($Prefix -eq 'exited'); ExitCode=17 }
}
function Start-Process {
    param($FilePath, $ArgumentList, $WindowStyle, [switch]$PassThru, $RedirectStandardError)
    Copy-Item -LiteralPath (Join-Path $source 'engine-render.csv') -Destination ($ArgumentList[4].Trim('"'))
    $pollerProcess = [pscustomobject]@{ HasExited=$false; ExitCode=0 }
    $pollerProcess | Add-Member ScriptMethod WaitForExit { return $true }
    $pollerProcess | Add-Member ScriptMethod Dispose { }
    $pollerProcess
}
function Close-LaunchWindow($Process, $Run, [switch]$Game, [switch]$Dump) {
    if ($Game -and -not $Process.HasExited) {
        "Dump=$($Dump.IsPresent)" | Set-Content -LiteralPath (Join-Path $Run 'close-request')
    }
}
function Start-Sleep { throw 'No new game data in fixture' }
if ($Prefix -eq 'analysis') { function Write-Analysis { throw 'an analyzer broke' } }
Backup-Settings
try {
    Invoke-TraceLaunch (Join-Path $captureRoot 'launch') 30 @{ APB_TEST_SAVE='Save93_fixture' } (Get-FileHash $DllPath).Hash
} finally {
    Restore-Settings
}
""", args=dict(self.args, Prefix=outcome))
                run = self.output / outcome / "launch"
                summary = (run / "summary.txt").read_text(encoding="utf-8-sig")
                self.assertEqual((run / "loader.log").read_bytes(), b"current loader")
                self.assertFalse((run / "display.log").exists())
                if outcome == "analysis":
                    # The eight trials are there: a broken report must not cost the measurement.
                    self.assertEqual(result.returncode, 0, result.stdout)
                    self.assertIn("status=complete", summary)
                    self.assertIn("warning=an analyzer broke", summary)
                    self.assertIn("WARNING: this trial does not count", result.stdout)
                elif outcome == "complete":
                    self.assertEqual(result.returncode, 0, result.stdout)
                    self.assertIn("status=complete", summary)
                    self.assertIn("trace=catchup-ab fps=30 handlers=174", summary)
                    self.assertIn("off n=2 mean_ms=120.000", summary)
                    self.assertIn("on n=2 mean_ms=70.000", summary)
                    self.assertIn("trace=catchup-ab fps=30 handlers=202", summary)
                    self.assertNotIn("drain_median_ms=", summary)
                    self.assertNotIn("drain median change on vs off", summary)
                    self.assertNotIn("analyze_gameplay_trace.py", summary)
                    for name in ("vm.log", "vm-events.csv", "engine-render.csv"):
                        self.assertEqual((run / name).read_bytes(), (source / name).read_bytes())
                    self.assertEqual((run / "close-request").read_text().strip(), "Dump=False")
                else:
                    self.assertNotEqual(result.returncode, 0, result.stdout)
                    self.assertIn("status=failed", summary)
                    self.assertEqual((run / "vm-events.csv").read_bytes(), partial_csv.encode())
                    if outcome == "aborted":
                        self.assertIn(abort, summary)
                        self.assertEqual((run / "vm.log").read_bytes(), abort.encode())
                        self.assertEqual((run / "close-request").read_text().strip(), "Dump=True")
                    else:
                        self.assertIn("Skyrim exited before the trace completed", summary)
                        self.assertFalse((run / "vm.log").exists())
                        self.assertFalse((run / "close-request").exists())

    def test_base_address_of_suspended_game(self):
        # As skse64_loader does it: created suspended (0x4), resumed later.
        game = subprocess.Popen(["ping.exe", "-n", "30", "127.0.0.1"], creationflags=0x4 | subprocess.CREATE_NO_WINDOW,
                                stdout=subprocess.DEVNULL)
        runner = None
        try:
            runner = self.shell(f"""
. $env:FIXTURE_RUNNER @fixtureArgs
$game = [Diagnostics.Process]::GetProcessById({game.pid})
"suspended=$($null -eq $game.MainModule)"
"base=$(Get-GameBase $game)"
""", background=True)
            self.assertEqual(runner.stdout.readline().strip(), "suspended=True")
            time.sleep(1)
            self.assertIsNone(runner.poll(), "The runner must wait while the game is suspended")
            ctypes.WinDLL("ntdll").NtResumeProcess(ctypes.c_void_p(int(game._handle)))
            output, _ = runner.communicate(timeout=30)
            self.assertEqual(runner.returncode, 0, output)
            self.assertRegex(output, r"(?m)^base=[0-9A-F]{5,}$")
        finally:
            if runner and runner.poll() is None:
                runner.kill()
                runner.communicate()
            game.kill()
            game.wait()

    def test_usvfs_owner_after_loader_exit(self):
        result = self.shell(r"""
. $env:FIXTURE_RUNNER @fixtureArgs
$logdir = New-Item -ItemType Directory -Path (Join-Path $Mo2Root 'logs')
$session = Join-Path $logdir 'usvfs-first.log'
$other = Join-Path $logdir 'usvfs-second.log'
$organizer = @{ Id=100; StartTime=[datetime]::Now.AddMinutes(-1) }
$row = @{ ProcessId=300; ParentProcessId=200; ExecutablePath='G:\Stock Game\SkyrimSE.exe' }
$ownerLine = 'create config in 100'
$loaderLine = 'inithooks called mod_organizer_instance in process G:\Stock Game\skse64_loader.exe:200 (log level 1)'
$gameLine = 'inithooks called mod_organizer_instance in process G:\Stock Game\SkyrimSE.exe:300 (log level 1)'
$ownerLine, $loaderLine, $gameLine | Set-Content -LiteralPath $session
$cases = [ordered]@{ match=Test-UsvfsGame $organizer $row }
foreach ($field in 'Id', 'ParentProcessId', 'ProcessId', 'ExecutablePath') {
    $obj = if ($field -eq 'Id') { $organizer } else { $row }
    $old = $obj[$field]
    $obj[$field] = if ($field -eq 'ExecutablePath') { 'G:\Other\SkyrimSE.exe' } else { 999 }
    $cases[$field] = Test-UsvfsGame $organizer $row
    $obj[$field] = $old
}
[IO.File]::SetCreationTimeUtc($session, [datetime]::UtcNow.AddMinutes(-5))
$cases['stale'] = Test-UsvfsGame $organizer $row
[IO.File]::SetCreationTimeUtc($session, [datetime]::UtcNow)
$ownerLine, $loaderLine | Set-Content -LiteralPath $session
'create config in 999', $gameLine | Set-Content -LiteralPath $other
$cases['split'] = Test-UsvfsGame $organizer $row
$cases | ConvertTo-Json -Compress
""")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(json.loads(result.stdout), {
            "match": True, "Id": False, "ParentProcessId": False, "ProcessId": False, "ExecutablePath": False,
            "stale": False, "split": False,
        })


if __name__ == "__main__":
    unittest.main()
