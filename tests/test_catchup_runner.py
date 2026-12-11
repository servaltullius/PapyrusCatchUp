"""Exercise the Save93 runner with an isolated MO2 tree. Never start a game or a mod manager."""

import ctypes
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

from test_poll_engine_frames import write_library
from test_catchup_summary import TRIALS, write_capture


TESTS = Path(__file__).resolve().parent
RUNNER = TESTS / "run-catchup-ab.ps1"
LOCK_HELPER = Path(os.environ.get("MO2_LOCK_HELPER", r"G:\TAKEALOOK\TOOLS\mo2-lock.ps1"))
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
PREAMBLE = r"""
$ErrorActionPreference = 'Stop'
$fixtureArgs = $env:FIXTURE_ARGS | ConvertFrom-Json -AsHashtable
function Join-Path($Path, $ChildPath) {
    if ($ChildPath -eq 'write-game-dump.ps1' -and $fixtureArgs.Prefix -eq 'dump-folders') {
        return (Microsoft.PowerShell.Management\Join-Path $env:FIXTURE_TEMP 'fixture-dump.ps1')
    }
    if ($ChildPath -eq 'My Games\Skyrim Special Edition\SKSE') {
        return (Microsoft.PowerShell.Management\Join-Path $env:FIXTURE_TEMP 'fake SKSE logs')
    }
    Microsoft.PowerShell.Management\Join-Path $Path $ChildPath
}
function Get-Process {
    [CmdletBinding()] param([string[]]$Name)
    if ($env:FIXTURE_PROCESS -and $env:FIXTURE_PROCESS -in $Name) {
        [pscustomobject]@{ Name=$env:FIXTURE_PROCESS; Id=123456 }
    }
}
function Invoke-CimMethod { throw 'Fixture launch rejected' }
function Stop-Process { throw 'Fixture does not own a game or MO2 process' }
"""

PROCESS_FIXTURE = r"""
. $env:FIXTURE_RUNNER @fixtureArgs
$script:phase = 0
$script:rows = @()
$script:processes = @{}
$script:gamePath = 'C:\Fixture Game\SkyrimSE.exe'
$session = Join-Path (New-Item -ItemType Directory -Path (Join-Path $Mo2Root 'logs') -Force) 'usvfs-fixture.log'
function Add-FixtureProcess($Id, $ParentId, $Name, $Path, $Offset, $From = 0, $Until = 99,
    [switch]$Foreign, [switch]$UnknownBirth) {
    $born = $script:born.AddSeconds($Offset)
    $process = [pscustomobject]@{ Id=$Id; ProcessName=[IO.Path]::GetFileNameWithoutExtension($Name)
        StartTime=$born; ExitTime=$born.AddSeconds(10); ExitCode=17; Until=$Until; Foreign=$Foreign.IsPresent }
    $process | Add-Member ScriptProperty HasExited { $script:phase -ge $this.Until }
    $process | Add-Member ScriptMethod Refresh { }
    $process | Add-Member ScriptMethod CloseMainWindow { return $true }
    $process | Add-Member ScriptMethod WaitForExit {
        param($Milliseconds)
        if ($this.Id -eq 110 -and $Prefix -eq 'before-kill' -and $Milliseconds -eq 25000) {
            Add-FixtureProcess 631 621 SkyrimSE.exe $script:gamePath 5 -Foreign
        }
        if ($Prefix -in 'defer-once','defer-twice','close-error') {
            if ($this.Id -eq 100 -and $Milliseconds -eq 3000) {
                Add-Content -LiteralPath (Join-Path $env:FIXTURE_TEMP 'process-events') 'cmd wait'
            }
            if ($this.Id -eq 110 -and $Milliseconds -eq 25000 -and
                ($Prefix -eq 'defer-twice' -or ($Prefix -eq 'defer-once' -and -not $script:deferredOnce))) {
                $script:failNextScan = $true
                $script:deferredOnce = $true
            }
        }
        if ($Prefix -eq 'new-organizers') {
            if ($this.Id -eq 110 -and -not $script:processes[610]) {
                Add-FixtureProcess 610 400 ModOrganizer.exe $mo2 5
            }
            if ($this.Id -eq 100 -and -not $script:processes[710]) {
                Add-FixtureProcess 710 400 ModOrganizer.exe $mo2 5
                Add-FixtureProcess 720 710 skse64_loader.exe 'skse64_loader.exe' 5
            }
        }
        return $this.HasExited
    }
    $process | Add-Member ScriptMethod Kill {
        Add-Content -LiteralPath (Join-Path $env:FIXTURE_TEMP 'process-events') "kill $($this.Id)"
        $this.Until = $script:phase
    }
    $process | Add-Member ScriptMethod Dispose {
        Add-Content -LiteralPath (Join-Path $env:FIXTURE_TEMP 'disposed') $this.Id
    }
    $script:processes[$Id] = $process
    $commandLine = if ($Name -eq 'cmd.exe') { $script:commandLine } elseif ($Name -eq 'ModOrganizer.exe') {
        $selected = if ($Foreign) { 'APB-CatchUp-Release' } else { 'APB-CatchUp-Test' }
        '"{0}" -p "{1}"' -f $Path,$selected
    }
    $script:rows += [pscustomobject]@{
        ProcessId=$Id; ParentProcessId=$ParentId; Name=$Name; ExecutablePath=$Path; CommandLine=$commandLine
        CreationDate=$(if (-not $UnknownBirth) { $born }); From=$From
    }
}
function Write-FixtureUsvfs($OwnerId = 510, $LoaderId = 520, $GameId = 530, $Path = $script:gamePath, $Offset = 3) {
    @(
        "create config in $OwnerId"
        if ($LoaderId) { "inithooks called mod_organizer_instance in process C:\Fixture Game\skse64_loader.exe:${LoaderId} (log level 1)" }
        "inithooks called mod_organizer_instance in process ${Path}:${GameId} (log level 1)"
    ) | Set-Content -LiteralPath $session
    [IO.File]::SetCreationTimeUtc($session, $script:born.AddSeconds($Offset))
}
function Get-CimInstance($ClassName, $Filter, $Property) {
    if ($Prefix -like 'lost-wmi-reply*' -and ($Filter.Contains("Name='cmd.exe'") -or $Filter -match 'ProcessId=\s*(?:\)|$)')) {
        throw 'Unexpected cmd query without a WMI PID'
    }
    if ($script:failNextScan -and $Filter.Contains("Name='skse64_loader.exe'")) {
        $script:failNextScan = $false
        throw 'transient pre-Kill lookup failure'
    }
    if ($Filter -eq 'ProcessId=100' -and $Prefix -eq 'pin-retry' -and -not $script:pinFailed) {
        $script:pinFailed = $true
        throw 'transient cmd lookup error'
    }
    if ($Filter -match '^ProcessId=(\d+)$') {
        $requested = [int]$Matches[1]
        return ($script:rows | Where-Object { $_.ProcessId -eq $requested -and -not $script:processes[$requested].HasExited })
    }
    $diagnostic = $Filter.Contains("Name='cmd.exe'")
    if ($Prefix -eq 'repeat-errors' -and $script:phase -in 1,2,3 -and -not $diagnostic) {
        if ($Filter.StartsWith('(')) { throw 'fixture tree lookup unavailable' }
        if ($Filter.Contains("Name='skse64_loader.exe'")) { throw 'fixture candidate lookup unavailable' }
    }
    if ($script:cleanupScanFails -and $Filter.Contains("Name='skse64_loader.exe'")) { throw 'fixture cleanup lookup unavailable' }
    if ($Prefix -eq 'tree' -and $diagnostic) { throw 'fixture process snapshot failed' }
    if (-not $diagnostic -and $Prefix -eq 'retry' -and $Filter.Contains("Name='skse64_loader.exe'") -and -not $script:failedQuery) {
        $script:failedQuery = $true
        throw 'one transient candidate query failure'
    }
    $parents = @([regex]::Matches($Filter, 'ParentProcessId=(\d+)') | ForEach-Object { [int]$_.Groups[1].Value })
    $script:rows | Where-Object {
        $_.From -le $script:phase -and -not $script:processes[$_.ProcessId].HasExited -and
        ($_.ParentProcessId -in $parents -or $Filter.Contains("Name='$($_.Name)'"))
    }
}
function Open-LaunchProcess($ProcessId, $CreationDate, $ExpectedName) {
    if ($Prefix -eq 'pin-failed' -and $ProcessId -eq 100) { return $null }
    if ($Prefix -eq 'handle-retry' -and $ProcessId -eq 100 -and -not $script:handleMissed) {
        $script:handleMissed = $true
        return $null
    }
    $process = $script:processes[$ProcessId]
    if ($Prefix -eq 'vanishing-loader' -and $ProcessId -eq 620) { $process.Until = $script:phase; return $null }
    if ($process -and ($process.ProcessName + '.exe') -eq $ExpectedName -and
        (-not $CreationDate -or $process.StartTime -eq $CreationDate)) { return $process }
}
function Get-ProcessEnvironmentVariable($ProcessId, $Name, [ref]$Readable) {
    if ($Name -ne 'APB_CAPTURE_ID') { throw 'Unexpected environment variable' }
    $process = $script:processes[$ProcessId]
    $Readable.Value = $false
    if (-not $process -or $process.HasExited -or $Prefix -eq 'clock-tree' -or ($Prefix -eq 'dead-tree-mo2' -and $ProcessId -eq 130)) { return $null }
    if ($Prefix -eq 'retry' -and $ProcessId -eq 530 -and $script:phase -eq 2) { return $null }
    $Readable.Value = $true
    if ($process.Foreign) { return $null }
    return $script:token
}
"""

LAUNCH_FIXTURE = r"""
function Invoke-CimMethod($ClassName, $MethodName, $Arguments) {
    $script:commandLine = $Arguments.CommandLine
    $script:token = [regex]::Match($script:commandLine, 'APB_CAPTURE_ID=([a-f0-9]+)').Groups[1].Value
    $script:born = [datetime]::UtcNow
    if ($Prefix -eq 'clock-tree') { $script:born = $script:born.AddSeconds(-30) }
    if ($Prefix -eq 'lost-wmi-reply') {
        Add-FixtureProcess 510 100 ModOrganizer.exe $mo2 1 -From 2
        Add-FixtureProcess 520 510 skse64_loader.exe 'C:\Fixture Game\skse64_loader.exe' 2 -From 3
        Add-FixtureProcess 530 520 SkyrimSE.exe $script:gamePath 3 -From 4
        throw 'fixture lost WMI creation reply'
    }
    $cmdUntil = switch ($Prefix) {
        { $_ -in 'normal','alive-timeout','mixed','unknown-birth','late-game','preclose','unowned-loader' } { 99 }
        same-snapshot { 3 }
        default { 1 }
    }
    Add-FixtureProcess 100 42 cmd.exe 'cmd.exe' 0 -Until $cmdUntil
    if ($Prefix -notin 'empty','candidate-drops','candidate-stays','pin-failed') {
        $mo2Until = if ($Prefix -eq 'dead-tree-mo2') { 2 } elseif ($Prefix -in 'adopt','game-only','game-only-fail','retry') { 1 } else { 99 }
        Add-FixtureProcess 110 100 ModOrganizer.exe $mo2 1 -Until $mo2Until
        if ($Prefix -eq 'preclose') { Add-FixtureBeforeOrganizerClose $script:processes[110] }
    }
    if ($Prefix -in 'normal','tree','same-snapshot','pin-retry','handle-retry','clock-tree','dead-tree-mo2') {
        # The pinned loader has already exited by the time its child appears in CIM.
        $loaderFrom = if ($Prefix -eq 'dead-tree-mo2') { 1 } else { 2 }
        Add-FixtureProcess 120 110 skse64_loader.exe 'C:\Fixture Game\skse64_loader.exe' 2 -From $loaderFrom -Until 3
        Add-FixtureProcess 130 120 SkyrimSE.exe $script:gamePath 3 -From 3
    } elseif ($Prefix -in 'candidate-drops','candidate-stays') {
        $loaderUntil = if ($Prefix -eq 'candidate-drops') { 3 } else { 99 }
        Add-FixtureProcess 520 510 skse64_loader.exe 'C:\Fixture Game\skse64_loader.exe' 3 -From 2 -Until $loaderUntil
    } elseif ($Prefix -notin 'empty','late-game','preclose') {
        $foreign = $Prefix -eq 'external'
        if ($Prefix -in 'adopt','external','pin-failed','retry','extra-mo2') {
            Add-FixtureProcess 510 400 ModOrganizer.exe $mo2 2 -From 2 -Foreign:$foreign
        }
        if ($Prefix -in 'adopt','external','unowned-loader') {
            Add-FixtureProcess 520 510 skse64_loader.exe 'C:\Fixture Game\skse64_loader.exe' 3 -From 2 -Foreign:($foreign -or $Prefix -eq 'unowned-loader')
        }
        if ($Prefix -ne 'unknown-birth') {
            Add-FixtureProcess 530 520 SkyrimSE.exe $script:gamePath 4 -From 2 -Foreign:$foreign
        }
        if ($Prefix -in 'success-mixed','dump-folders') {
            Add-FixtureProcess 630 621 SkyrimSE.exe $script:gamePath 5 -From 2
        }
        if ($Prefix -in 'mixed','unknown-birth') {
            Add-FixtureProcess 630 620 SkyrimSE.exe $script:gamePath 4 -From 2 -Foreign -UnknownBirth:($Prefix -eq 'unknown-birth')
        }
    }
    if ($Prefix -eq 'lost-wmi-reply-immediate') {
        $script:phase = 2
        throw 'fixture lost WMI creation reply'
    }
    @{ ReturnValue=0; ProcessId=100 }
}
function Start-Sleep($Milliseconds) {
    if ($Milliseconds -eq $cmdPinRetryMilliseconds -and $Prefix -in 'pin-retry','handle-retry') { return }
    $script:phase++
    if ($script:phase -eq 2 -and $Prefix -in 'adopt','external') { Write-FixtureUsvfs }
    if ($script:phase -eq 2 -and $Prefix -eq 'adopt') {
        $summary = Join-Path $captureRoot 'launch/summary.txt'
        if (-not (Select-String -LiteralPath $summary -Pattern 'first observation' -Quiet)) {
            throw 'First cmd exit observation was not persisted before the next scan'
        }
    }
    if ($Prefix -in 'empty','candidate-drops','candidate-stays','external','alive-timeout','mixed','unknown-birth','late-game','preclose','unowned-loader') {
        if ($Prefix -eq 'candidate-drops' -and $script:phase -eq 3) { $script:dropTimer = [Diagnostics.Stopwatch]::StartNew() }
        Microsoft.PowerShell.Utility\Start-Sleep -Milliseconds 85
    }
    if ($script:phase -gt 15) { throw 'Fixture waited through too many process snapshots' }
}
function Get-GameBase($Game) { '10000' }
function Start-Process($FilePath, $ArgumentList, $WindowStyle, [switch]$PassThru, $RedirectStandardError) {
    Set-Content -LiteralPath (Join-Path $env:FIXTURE_TEMP 'measured') $ArgumentList[2]
    $null = New-Item -ItemType Directory -Path $logs -Force
    $trace = @(1..8 | ForEach-Object { "gameplay result trial=$_" }) + 'gameplay trace complete'
    if ($Prefix -in 'game-only-fail','dump-folders','close-retry','close-stuck') { $trace = 'gameplay trace aborted in fixture' }
    if ($Prefix -in 'success-mixed','dump-folders') {
        Add-FixtureProcess 622 110 skse64_loader.exe 'skse64_loader.exe' 5
    }
    if ($Prefix -eq 'dump-folders') {
        @'
param($ProcessId, $Folder)
$stream = [IO.File]::Open((Join-Path $Folder 'stacks.dmp'), [IO.FileMode]::CreateNew)
try {
    $bytes = [Text.Encoding]::ASCII.GetBytes([string]$ProcessId)
    $stream.Write($bytes, 0, $bytes.Length)
} finally { $stream.Dispose() }
'@ | Set-Content -LiteralPath (Join-Path $env:FIXTURE_TEMP 'fixture-dump.ps1')
    }
    if ($Prefix -in 'vanishing-loader','success-mixed','temporary-loader','scan-lost') {
        Add-FixtureProcess 620 400 skse64_loader.exe 'skse64_loader.exe' 5 -Foreign
    }
    if ($Prefix -eq 'adopt') {
        $early = Get-Content -LiteralPath (Join-Path $captureRoot 'launch/summary.txt') -Raw
        if ($early -notmatch 'warning=.*adopted Skyrim PID 530') { throw 'Missing adoption warning before measurement' }
    }
    $trace | Set-Content -LiteralPath (Join-Path $logs 'APBGameplayTrace.log')
    Set-Content -LiteralPath (Join-Path $logs 'APBGameplayTrace.csv') 'stub'
    $poller = [pscustomobject]@{ ExitCode=0 }
    $poller | Add-Member ScriptMethod WaitForExit { return $true }
    $poller | Add-Member ScriptMethod Dispose { }
    $poller
}
function Write-Analysis { }
if ($Prefix -eq 'preclose') {
    function Add-FixtureBeforeOrganizerClose($Process) {
        $Process | Add-Member -Force ScriptMethod WaitForExit {
            if (-not $script:processes[630]) { Add-FixtureProcess 630 620 SkyrimSE.exe $script:gamePath 4 -Foreign }
            return $false
        }
    }
}
$script:realCloseWindow = ${function:Close-LaunchWindow}
function Close-LaunchWindow($Process, $Run, [switch]$Game, [switch]$Dump, [switch]$NoDump, $DumpFolder, $BeforeKill, $Warnings) {
    if (-not $Process -or $Process.HasExited) { return }
    Add-Content -LiteralPath (Join-Path $Run 'closes') "$($Process.Id) Game=$Game Dump=$Dump"
    Add-Content -LiteralPath (Join-Path $env:FIXTURE_TEMP 'process-events') "close $($Process.Id)"
    if ($Prefix -eq 'close-error' -and $Process.Id -eq 110) { throw 'fixture MO2 close failed' }
    if ($Prefix -in 'before-kill','defer-once','defer-twice' -and $Process.Id -eq 110) {
        & $script:realCloseWindow @PSBoundParameters
        return
    }
    if ($Game) {
        Add-Content -LiteralPath (Join-Path $Run 'close-detail') "$($Process.Id)|$Dump|$NoDump|$DumpFolder"
        if ($Prefix -eq 'close-stuck' -or ($Prefix -eq 'close-retry' -and -not $script:closeFailed)) {
            $script:closeFailed = $true
            throw 'fixture could not close Skyrim'
        }
    }
    if ($Prefix -eq 'dump-folders' -and $Game) {
        & $script:realCloseWindow @PSBoundParameters
        return
    }
    if ($Prefix -in 'temporary-loader','scan-lost' -and $Game) {
        $script:processes[620].Until = $script:phase
        $script:cleanupScanFails = $Prefix -eq 'scan-lost'
    }
    $Process.Until = $script:phase
    if ($Prefix -eq 'late-game' -and $Process.Id -eq 110) {
        Add-FixtureProcess 530 520 SkyrimSE.exe $script:gamePath 4
    }
}
$launchExitGrace = if ($Prefix -in 'tree','clock-tree') { [timespan]::Zero } else { [timespan]::FromMilliseconds(220) }
if ($Prefix -in 'candidate-stays','external','alive-timeout','mixed','unknown-birth','late-game','preclose','unowned-loader') {
    $gameIdentificationTimeout = [timespan]::FromMilliseconds(575)
}
Backup-Settings
try {
    Invoke-TraceLaunch (Join-Path $captureRoot 'launch') 30 @{ APB_TEST_SAVE='Save93_fixture' } 'fixture'
} finally {
    Restore-Settings
    Set-Content -LiteralPath (Join-Path $env:FIXTURE_TEMP 'snapshots') $script:phase
    if ($script:dropTimer) { Set-Content -LiteralPath (Join-Path $env:FIXTURE_TEMP 'after-drop-ms') $script:dropTimer.ElapsedMilliseconds }
    if ((Get-Content -LiteralPath (Join-Path $captureRoot 'launch/summary.txt') -Raw).Contains($script:token)) {
        throw 'Summary contains an unredacted launch token'
    }
}
"""


LOCK_HELPER_FIXTURE = r"""
$fixtureHelper = Join-Path $fixtureArgs.Mo2Root 'TOOLS\mo2-lock.ps1'
$fixtureLockPath = Join-Path $fixtureArgs.Mo2Root '.mo2-lock.json'
$fixtureLockEvents = Join-Path $env:FIXTURE_TEMP 'lock-events'
function pwsh {
    # Run the unmodified helper against the fixture only, ignoring real game processes.
    $scriptIndex = [array]::IndexOf($args, '-File') + 1
    $lockIndex = [array]::IndexOf($args, '-LockPath') + 1
    if ($scriptIndex -lt 1 -or $args[$scriptIndex] -ne $fixtureHelper -or
        $lockIndex -lt 1 -or $args[$lockIndex] -ne $fixtureLockPath) {
        throw 'Expected the fixture helper and an explicit fixture lock path.'
    }
    $action = $args[$scriptIndex + 1]
    $leaseIndex = [array]::IndexOf($args, '-LeaseMinutes')
    $event = if ($leaseIndex -ge 0) { "$action $($args[$leaseIndex + 1])" } else { $action }
    Add-Content -LiteralPath $fixtureLockEvents $event

    $processName = 'catchup-fixture-no-game'
    if ($env:FIXTURE_LOCK_FAILURE -eq 'release' -and $action -eq 'release') {
        $processName = 'pwsh'
    }
    if ($env:FIXTURE_LOCK_FAILURE -eq 'final-renew' -and $action -eq 'renew' -and $script:fixtureLaunched) {
        & python -B -c 'import sys; print("fixture renew stderr", file=sys.stderr); sys.exit(1)'
        return
    }
    $nativePwsh = (Get-Command pwsh -CommandType Application).Source
    $noisyAcquire = $action -eq 'acquire' -and $env:FIXTURE_ACQUIRE_OUTPUT -eq 'noisy'
    if ($noisyAcquire) { '{"lock":{"id":"earlier stdout line"}}' }
    if ($action -eq 'acquire' -and $env:FIXTURE_ACQUIRE_OUTPUT -in 'invalid', 'invalid-other-owner') {
        if ($env:FIXTURE_ACQUIRE_OUTPUT -eq 'invalid-other-owner') {
            $args[[array]::IndexOf($args, '-Owner') + 1] = 'another runner'
        }
        $null = & $nativePwsh @args -ProcessNames $processName
        '{invalid acquire JSON'
        return
    }
    & $nativePwsh @args -ProcessNames $processName
    if ($noisyAcquire) {
        & python -B -c 'import sys; print("{fixture acquire stderr}", file=sys.stderr); sys.exit(int(sys.argv[1]))' $LASTEXITCODE
    }
}
"""

LOCK_RUN_FIXTURE = r"""
. $env:FIXTURE_RUNNER @fixtureArgs -Limits 30 -Repeat 1
$fixtureRestore = ${function:Restore-Settings}
function Restore-Settings([int]$WaitMinutes) {
    Add-Content -LiteralPath $fixtureLockEvents "restore $WaitMinutes"
    & $fixtureRestore $WaitMinutes
}
function Invoke-TraceLaunch($Run, $Limit, $Environment, $Hash) {
    $script:fixtureLaunched = $true
    Add-Content -LiteralPath $fixtureLockEvents 'launch'
    $null = New-Item -ItemType Directory -Path $Run
    if ([IO.File]::Exists($fixtureLockPath)) {
        Copy-Item -LiteralPath $fixtureLockPath -Destination (Join-Path $Run 'active-lock.json')
    }
    Set-RunSettings $Limit
    $ini = [IO.File]::ReadAllText($moIni)
    $ini = [regex]::Replace($ini, 'selected_profile=[^\r\n]*', 'selected_profile=@ByteArray(APB-CatchUp-Test)')
    [IO.File]::WriteAllText($moIni, $ini, [Text.Encoding]::Unicode)
    $source = Join-Path $env:FIXTURE_TEMP "shared-lock trace $Prefix"
    Copy-Item -Path (Join-Path $source '*') -Destination $Run
    if ($env:FIXTURE_LOCK_FAILURE -eq 'restore') {
        $script:fixtureIniHandle = [IO.File]::Open($moIni, 'Open', 'Read', 'None')
    }
}
Invoke-CatchupRuns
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
        self.lock_helper = self.mo2 / "TOOLS" / "mo2-lock.ps1"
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

    def shell(self, script, *, process="", args=None, background=False, extra_env=None):
        env = os.environ.copy()
        env.update(FIXTURE_ARGS=json.dumps(self.args if args is None else args), FIXTURE_RUNNER=str(RUNNER),
                   FIXTURE_PROCESS=process, FIXTURE_TEMP=str(self.temp), FIXTURE_INI=str(self.ini),
                   TEMP=str(self.temp), TMP=str(self.temp), PYTHONDONTWRITEBYTECODE="1",
                   POWERSHELL_TELEMETRY_OPTOUT="1", POWERSHELL_UPDATECHECK="Off",
                   PSModuleAnalysisCachePath=str(self.temp / "module-cache"))
        if extra_env:
            env.update(extra_env)
        command = ["pwsh", "-NoProfile", "-NonInteractive", "-Command", PREAMBLE + script]
        common = dict(cwd=TESTS.parent, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                      encoding="utf-8", errors="replace")
        if background:
            return subprocess.Popen(command, **common)
        return subprocess.run(command, timeout=45, **common)

    def preflight(self, label=None, *, prefix="fixture", process="", output_root=None):
        before = snapshot(self.tree)
        args = dict(self.args, Prefix=prefix, OutputRoot=str(output_root or self.output))
        fixture = LOCK_HELPER_FIXTURE if self.lock_helper.is_file() else ""
        result = self.shell(fixture + "& $env:FIXTURE_RUNNER @fixtureArgs -Preflight\nexit $LASTEXITCODE",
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

    def run_process_fixture(self, scenario):
        (self.temp / "measured").unlink(missing_ok=True)
        result = self.shell(PROCESS_FIXTURE + LAUNCH_FIXTURE, args=dict(self.args, Prefix=scenario))
        run = self.output / scenario / "launch"
        summary = run / "summary.txt"
        self.assertTrue(summary.is_file(), result.stdout)
        return result, run, summary.read_text(encoding="utf-8-sig")

    def test_tree_identification_with_and_without_cmd_exit(self):
        for scenario in ("normal", "tree", "same-snapshot", "dead-tree-mo2", "pin-retry", "handle-retry", "clock-tree"):
            with self.subTest(scenario=scenario):
                result, run, summary = self.run_process_fixture(scenario)
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assertIn("status=complete", summary)
                self.assertEqual((self.temp / "measured").read_text().strip(), "130")
                closes = ["130 Game=True Dump=False"]
                if scenario != "dead-tree-mo2":
                    closes.append("110 Game=False Dump=False")
                self.assertEqual((run / "closes").read_text().splitlines(), closes)
                self.assertNotIn("adopted Skyrim", summary)
                if scenario == "normal":
                    self.assertNotIn("== Launch command exited", summary)
                else:
                    self.assertIn("== Launch command exited during identification (first observation)", summary)
                    self.assertIn("== End of identification", summary)
                if scenario == "tree":
                    self.assertIn("diagnostic_error=process snapshot: fixture process snapshot failed", summary)
                if scenario == "dead-tree-mo2":
                    self.assertRegex(summary, r'tree pid=110 .*exited=True .*command_line=.*APB-CatchUp-Test')
                if scenario in ("pin-retry", "handle-retry"):
                    self.assertNotIn("could not be pinned", summary)

    def test_adopts_relaunched_organizer_and_game(self):
        result, run, summary = self.run_process_fixture("adopt")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("status=complete", summary)
        self.assertEqual(summary.count("adopted Skyrim PID 530 using the launch token (MO2 PID 510)."), 1)
        self.assertEqual((self.temp / "measured").read_text().strip(), "530")
        self.assertEqual((run / "closes").read_text().splitlines(), [
            "530 Game=True Dump=False", "510 Game=False Dump=False",
        ])
        self.assertCountEqual((self.temp / "disposed").read_text().splitlines(), ["100", "110", "510", "520", "530"])
        self.assertRegex(summary, r"cmd pid=100 parent_pid=42 name=cmd\.exe start_utc=\S+ exited=True token=unreadable exit_utc=\S+ exit_code=17")
        self.assertRegex(summary, r"tree pid=110 parent_pid=100 name=ModOrganizer\.exe .*exited=True token=unreadable exit_utc=\S+ exit_code=17")
        self.assertIn("adopted pid=510 parent_pid=400 name=ModOrganizer.exe", summary)
        self.assertRegex(summary, r"adopted pid=530 .*token=match")
        self.assertRegex(summary, r"process pid=510 .*token=match command_line=.* -p \"APB-CatchUp-Test\"")
        self.assertRegex(summary, r"process pid=100 .*token=unreadable command_line=.*APB_CAPTURE_ID=<redacted>")
        self.assertIn("process pid=520 parent_pid=510 name=skse64_loader.exe", summary)
        self.assertRegex(summary, r"process pid=530 parent_pid=520 name=SkyrimSE\.exe created_utc=\S+ path=C:\\Fixture Game\\SkyrimSE\.exe")
        self.assertIn("usvfs file=usvfs-fixture.log owner_pids=510", summary)

    def test_external_launch_with_matching_usvfs_is_not_adopted_or_closed(self):
        result, run, summary = self.run_process_fixture("external")
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("status=failed", summary)
        self.assertIn("could not be tied to this launch", summary)
        self.assertIn("usvfs file=usvfs-fixture.log owner_pids=510", summary)
        self.assertRegex(summary, r"process pid=510 .*token=absent command_line=.*APB-CatchUp-Release")
        self.assertNotIn("adopted pid=", summary)
        self.assertNotIn("adopted Skyrim", summary)
        self.assertFalse((self.temp / "measured").exists())
        self.assertFalse((run / "closes").exists())

    def test_adopts_game_without_live_organizer(self):
        for scenario, dump in (("game-only", False), ("game-only-fail", True)):
            with self.subTest(scenario=scenario):
                result, run, summary = self.run_process_fixture(scenario)
                self.assertEqual(result.returncode != 0, dump, result.stdout)
                self.assertIn(f"status={'failed' if dump else 'complete'}", summary)
                self.assertIn("adopted Skyrim PID 530 using the launch token (no live MO2)", summary)
                self.assertEqual((self.temp / "measured").read_text().strip(), "530")
                self.assertEqual((run / "closes").read_text().splitlines(), [f"530 Game=True Dump={dump}"])

    def test_adopts_after_cmd_pin_failure_and_retries_lookup_errors(self):
        for scenario in ("pin-failed", "retry"):
            with self.subTest(scenario=scenario):
                result, run, summary = self.run_process_fixture(scenario)
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assertIn("status=complete", summary)
                self.assertIn("adopted Skyrim PID 530", summary)
                self.assertEqual((run / "closes").read_text().splitlines(), [
                    "530 Game=True Dump=False", "510 Game=False Dump=False",
                ])
                if scenario == "pin-failed":
                    self.assertIn("cmd pid=100 parent_pid=42 pin_failure=open_handle token=unreadable command_line=cmd.exe", summary)
                    self.assertNotIn("(first observation)", summary)
                    self.assertIn("== End of identification", summary)
                else:
                    self.assertIn("diagnostic_error=candidate lookup: one transient candidate query failure", summary)
                    self.assertIn("candidate launch tokens were unavailable; retrying", summary)

    def test_adoption_preserves_and_closes_existing_tree_organizer(self):
        result, run, summary = self.run_process_fixture("extra-mo2")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("adopted Skyrim PID 530 using the launch token (MO2 PID 110)", summary)
        self.assertEqual((run / "closes").read_text().splitlines(), [
            "530 Game=True Dump=False", "110 Game=False Dump=False", "510 Game=False Dump=False",
        ])

    def test_ownership_requires_exact_token_and_matching_process_identity(self):
        result = self.shell(PROCESS_FIXTURE + r"""
$script:born = [datetime]::UtcNow
$script:token = 'fixture-token'
function Get-ProcessEnvironmentVariable($ProcessId, $Name, [ref]$Readable) {
    $Readable.Value = $true
    if ($ProcessId -eq 540) { return $script:token.ToUpperInvariant() }
    return $script:token
}
Add-FixtureProcess 530 520 SkyrimSE.exe $script:gamePath -30
Add-FixtureProcess 540 520 SkyrimSE.exe $script:gamePath 2
Add-FixtureProcess 550 520 SkyrimSE.exe $script:gamePath 2
Add-FixtureProcess 560 520 SkyrimSE.exe $script:gamePath -60 -UnknownBirth
Add-FixtureProcess 570 520 SkyrimSE.exe $script:gamePath -10 -UnknownBirth
Add-FixtureProcess 580 520 SkyrimSE.exe $script:gamePath 2 -UnknownBirth
Add-FixtureProcess 590 520 SkyrimSE.exe $script:gamePath -61
Add-FixtureProcess 600 520 SkyrimSE.exe $script:gamePath -60
Add-FixtureProcess 610 520 SkyrimSE.exe $script:gamePath -61 -UnknownBirth
$script:processes[580].ProcessName = 'unrelated'
$script:processes[550].StartTime = $script:born.AddSeconds(3)
$launch = @{ Tree=@{}; Adopted=@{}; ProcessRows=@{}; OwnedOrganizers=@{}; Started=$script:born; Token=$script:token }
$scan = Update-LaunchOwnership $launch -Identify
"adopted=$($launch.Adopted.Keys | Sort-Object | Join-String -Separator ',')"
"recent=$($scan.RecentOwned)"
"token_status=$(Get-LaunchTokenStatus $launch 540)"
""")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(result.stdout.splitlines(), ["adopted=530,560,570,600", "recent=True", "token_status=mismatch"])

    def test_process_handle_checks_creation_time(self):
        result = self.shell(r"""
. $env:FIXTURE_RUNNER @fixtureArgs
$current = [Diagnostics.Process]::GetCurrentProcess()
try {
    $born = $current.StartTime
    $handle = Open-LaunchProcess $PID $born.ToUniversalTime()
    if (-not $handle -or $handle.Id -ne $PID -or -not $handle.Handle) { throw 'Matching process was not pinned' }
    $handle.Dispose()
    $mismatch = Open-LaunchProcess $PID $born.AddSeconds(-1)
    if ($mismatch) { $mismatch.Dispose(); throw 'Mismatched process was pinned' }
    $wrongName = Open-LaunchProcess $PID $null 'SkyrimSE.exe'
    if ($wrongName) { $wrongName.Dispose(); throw 'Mismatched name was pinned' }
    $protected = Open-LaunchProcess 4
    if ($protected) { $protected.Dispose(); throw 'Protected process was pinned' }
} finally {
    $current.Dispose()
}
""")
        self.assertEqual(result.returncode, 0, result.stdout)

    def test_cmd_exit_without_candidates_uses_grace_period(self):
        result, run, summary = self.run_process_fixture("empty")
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("status=failed", summary)
        self.assertIn("no launch candidates appeared during the grace period", summary)
        self.assertIn("== Launch command exited during identification (first observation)", summary)
        self.assertRegex(summary, r"cmd pid=100 .*exited=True token=unreadable exit_utc=\S+ exit_code=17")
        self.assertGreater(int((self.temp / "snapshots").read_text()), 1)
        self.assertFalse((run / "closes").exists())

    def test_owned_candidate_resets_grace_but_never_extends_deadline(self):
        for scenario in ("candidate-drops", "candidate-stays"):
            with self.subTest(scenario=scenario):
                result, run, summary = self.run_process_fixture(scenario)
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertIn("status=failed", summary)
                self.assertFalse((self.temp / "measured").exists())
                if scenario == "candidate-drops":
                    self.assertIn("no launch candidates appeared during the grace period", summary)
                    self.assertGreaterEqual(int((self.temp / "after-drop-ms").read_text()), 210)
                else:
                    self.assertIn("Timed out identifying Skyrim", summary)

    def test_failure_cleanup_rechecks_ownership_while_cmd_is_alive(self):
        closes = {
            "alive-timeout": ["530 Game=True Dump=True", "110 Game=False Dump=False"],
            "mixed": ["530 Game=True Dump=True"],
            "unowned-loader": ["530 Game=True Dump=True"],
            "unknown-birth": [],
            "preclose": [],
            "late-game": ["110 Game=False Dump=False", "530 Game=True Dump=True"],
        }
        for scenario, expected in closes.items():
            with self.subTest(scenario=scenario):
                result, run, summary = self.run_process_fixture(scenario)
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertIn("status=failed", summary)
                self.assertIn("Timed out identifying Skyrim", summary)
                self.assertIn("== Identification timed out", summary)
                self.assertFalse((self.temp / "measured").exists())
                calls = (run / "closes").read_text().splitlines() if (run / "closes").exists() else []
                self.assertEqual(calls, expected)
                self.assertEqual(summary.count("could not be tied to this launch"), int(scenario in {
                    "mixed", "unknown-birth", "preclose", "unowned-loader",
                }))

    def test_cleanup_uses_latest_clients_and_discovers_new_organizers(self):
        for scenario in ("vanishing-loader", "new-organizers", "success-mixed", "before-kill", "temporary-loader", "scan-lost"):
            with self.subTest(scenario=scenario):
                events_path = self.temp / "process-events"
                events_path.unlink(missing_ok=True)
                result, run, summary = self.run_process_fixture(scenario)
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assertIn("status=complete", summary)
                events = events_path.read_text().splitlines()
                if scenario in ("vanishing-loader", "temporary-loader"):
                    self.assertIn("close 110", events)
                    self.assertNotIn("could not be tied", summary)
                elif scenario == "scan-lost":
                    self.assertNotIn("close 110", events)
                    self.assertNotIn("could not be tied", summary)
                    self.assertIn("Could not check for unowned Skyrim or SKSE: fixture cleanup lookup unavailable", summary)
                elif scenario == "new-organizers":
                    self.assertEqual(events, ["close 530", "close 110", "close 610", "kill 720", "close 710"])
                elif scenario == "success-mixed":
                    self.assertEqual(events, ["kill 622", "close 530", "close 630"])
                    self.assertIn("adopted pid=630", summary)
                    self.assertIn("adopted Skyrim PID 530 using the launch token", summary)
                    self.assertEqual((self.temp / "measured").read_text().strip(), "530")
                    self.assertIn("warning=An SKSE loader that could not be tied", summary)
                    self.assertNotIn("warning=A Skyrim", summary)
                    # A successful run closes each owned game without an immediate dump, but keeps the
                    # dump for a game that does not exit within the close timeout.
                    self.assertTrue(all("|False|False|" in line for line in (run / "close-detail").read_text().splitlines()))
                else:
                    self.assertIn("close 110", events)
                    self.assertNotIn("kill 110", events)
                    self.assertIn("warning=Preserved MO2 PID 110 before Kill", summary)
                    self.assertIn("warning=A Skyrim that could not be tied", summary)

    def test_close_retries_without_duplicate_dump_and_separate_dump_folders(self):
        for scenario in ("close-retry", "close-stuck", "dump-folders"):
            with self.subTest(scenario=scenario):
                result, run, summary = self.run_process_fixture(scenario)
                self.assertNotEqual(result.returncode, 0, result.stdout)
                self.assertIn("status=failed", summary)
                details = (run / "close-detail").read_text().splitlines()
                closes = (run / "closes").read_text().splitlines()
                if scenario == "dump-folders":
                    self.assertEqual(details, [f"530|True|False|{run}", f"630|True|False|{run / 'dump-630'}"])
                    self.assertEqual((run / "stacks.dmp").read_bytes(), b"530")
                    self.assertEqual((run / "dump-630" / "stacks.dmp").read_bytes(), b"630")
                else:
                    self.assertEqual(details, [f"530|True|False|{run}", f"530|False|True|{run}"])
                    self.assertEqual("110 Game=False Dump=False" in closes, scenario == "close-retry")
                    self.assertEqual("Owned Skyrim PID 530 could not be closed." in summary, scenario == "close-stuck")

    def test_mo2_kill_deferral_retries_only_in_final_cleanup(self):
        expected = {
            "defer-once": ["close 530", "close 110", "cmd wait", "close 110", "kill 110"],
            "defer-twice": ["close 530", "close 110", "cmd wait", "close 110"],
            "close-error": ["close 530", "close 110", "cmd wait"],
        }
        for scenario, events in expected.items():
            with self.subTest(scenario=scenario):
                path = self.temp / "process-events"
                path.unlink(missing_ok=True)
                result, _, summary = self.run_process_fixture(scenario)
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assertIn("status=complete", summary)
                self.assertEqual(path.read_text().splitlines(), events)
                self.assertEqual(summary.count("warning=Preserved MO2 PID 110 before Kill"), int(scenario != "close-error"))
                if scenario == "close-error":
                    self.assertIn("warning=fixture MO2 close failed", summary)

    def test_lost_wmi_reply_identifies_immediate_and_delayed_game(self):
        for scenario, organizer in (("lost-wmi-reply", 510), ("lost-wmi-reply-immediate", 110)):
            with self.subTest(scenario=scenario):
                path = self.temp / "process-events"
                path.unlink(missing_ok=True)
                result, _, summary = self.run_process_fixture(scenario)
                self.assertEqual(result.returncode, 0, result.stdout)
                self.assertIn("== Launch command could not be pinned", summary)
                self.assertIn("pin_failure=wmi_reply", summary)
                self.assertIn("wmi_error=fixture lost WMI creation reply", summary)
                self.assertNotIn("diagnostic_error=process snapshot", summary)
                self.assertIn(f"adopted Skyrim PID 530 using the launch token (MO2 PID {organizer})", summary)
                self.assertIn("status=complete", summary)
                self.assertEqual((self.temp / "measured").read_text().strip(), "530")
                events = ["close 530", f"close {organizer}"]
                if scenario == "lost-wmi-reply":
                    self.assertGreaterEqual(int((self.temp / "snapshots").read_text()), 4)
                    events.insert(0, "kill 520")
                self.assertEqual(path.read_text().splitlines(), events)

    def test_recurring_lookup_errors_are_summarized_on_recovery(self):
        result, _, summary = self.run_process_fixture("repeat-errors")
        self.assertEqual(result.returncode, 0, result.stdout)
        for source, reason in (("tree process lookup", "tree"), ("candidate lookup", "candidate")):
            self.assertEqual(summary.count(f"diagnostic_error={source}: fixture {reason} lookup unavailable"), 1)
            self.assertEqual(summary.count(f"diagnostic_error={source} repeated 2 times"), 1)

    def test_environment_reader_compile_failure_is_recorded_once(self):
        result = self.shell(r"""
. $env:FIXTURE_RUNNER @fixtureArgs
$script:compiles = 0
function Add-Type { $script:compiles++; throw 'fixture compiler unavailable' }
$launch = @{ Token='fixture'; Summary=(Join-Path $env:FIXTURE_TEMP 'diagnostic.txt') }
foreach ($id in 510,530) {
    if ((Get-LaunchTokenStatus $launch $id) -ne 'unreadable') { throw 'Unexpected token status' }
}
if ($script:compiles -ne 1) { throw 'Repeated native compilation' }
""")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual((self.temp / "diagnostic.txt").read_text().splitlines(),
                         ["diagnostic_error=environment reader: fixture compiler unavailable"])

    def test_reads_environment_of_owned_children(self):
        token = os.urandom(16).hex() + "=é"
        env = {key: val for key, val in os.environ.items() if key.upper() != "APB_CAPTURE_ID"}
        children = []
        try:
            for child_env, flags in ((dict(env, apb_capture_id=token), 0x4), (env, 0),
                                     (dict(env, A000_PADDING="x" * 7000, apb_capture_id=token), 0)):
                children.append(subprocess.Popen([sys.executable, "-c", "import time; time.sleep(30)"],
                                                 env=child_env, cwd=self.temp, creationflags=flags | subprocess.CREATE_NO_WINDOW))
            wow64_ping = Path(os.environ["SystemRoot"]) / "SysWOW64" / "PING.EXE"
            wow64 = None
            if wow64_ping.is_file():
                wow64 = subprocess.Popen([str(wow64_ping), "-n", "20", "127.0.0.1"], cwd=self.temp,
                                         env=dict(env, APB_CAPTURE_ID=token), stdout=subprocess.DEVNULL,
                                         creationflags=subprocess.CREATE_NO_WINDOW)
                children.append(wow64)
            # Keep the exited child's PID for the same reader invocation.
            dead = subprocess.Popen([sys.executable, "-c", "pass"], cwd=self.temp, creationflags=subprocess.CREATE_NO_WINDOW)
            children.append(dead)
            dead.wait(timeout=10)
            result = self.shell(f"""
Add-Type 'public static class CatchupProcessEnvironment {{ }}'
. $env:FIXTURE_RUNNER @fixtureArgs
$launch = @{{ Token=$env:FIXTURE_EXPECTED_VALUE }}
foreach ($id in {children[0].pid},{children[2].pid}) {{
    if ((Get-LaunchTokenStatus $launch $id) -ne 'match') {{ throw "Expected child token for PID $id" }}
}}
if ((Get-LaunchTokenStatus $launch {children[1].pid}) -ne 'absent') {{ throw 'Missing variable was not distinguished' }}
foreach ($id in @({dead.pid},4{", " + str(wow64.pid) if wow64 else ""})) {{
    if ((Get-LaunchTokenStatus $launch $id) -ne 'unreadable') {{ throw "Expected unreadable PID $id" }}
}}
""", extra_env={"FIXTURE_EXPECTED_VALUE": token})
            self.assertEqual(result.returncode, 0, result.stdout)
        finally:
            for child in children:
                if child.poll() is None:
                    child.kill()
                child.wait(timeout=10)

    def test_cmd_start_wait_child_inherits_token(self):
        result = self.shell(r"""
. $env:FIXTURE_RUNNER @fixtureArgs
$ping = Join-Path $env:FIXTURE_TEMP 'fixture ping.exe'
Copy-Item -LiteralPath (Join-Path $env:SystemRoot 'System32/PING.EXE') -Destination $ping
$launch = @{ Token=[guid]::NewGuid().ToString('N') }
$info = [Diagnostics.ProcessStartInfo]::new($env:ComSpec)
$info.WorkingDirectory = $env:FIXTURE_TEMP
$info.UseShellExecute = $false
$info.CreateNoWindow = $true
$info.Arguments = '/d /v:off /c set "APB_CAPTURE_ID={0}" && start "" /wait "{1}" -n 12 127.0.0.1 >nul' -f $launch.Token,$ping
$cmd = [Diagnostics.Process]::Start($info)
$child = $null
try {
    $deadline = [datetime]::UtcNow.AddSeconds(8)
    do {
        $row = Get-LaunchProcessRows "ParentProcessId=$($cmd.Id)" | Where-Object ExecutablePath -eq $ping
        if ($row) {
            $child = Open-LaunchProcess $row.ProcessId $row.CreationDate $row.Name
            if (-not $child) { throw 'Could not pin the fixture ping process' }
            if ((Get-LaunchTokenStatus $launch $child.Id) -ne 'match') { throw 'cmd child did not inherit token' }
            break
        }
        Start-Sleep -Milliseconds 50
    } while (-not $cmd.HasExited -and [datetime]::UtcNow -lt $deadline)
    if (-not $row) { throw 'Could not find the fixture ping child' }
} finally {
    try {
        if (-not $cmd.HasExited) { $cmd.Kill($true) }
        $cmd.WaitForExit()
    } finally {
        if ($child) {
            if (-not $child.HasExited) { $child.Kill() }
            $child.WaitForExit()
            $child.Dispose()
        }
        $cmd.Dispose()
    }
}
""")
        self.assertEqual(result.returncode, 0, result.stdout)

    def test_dump_summary_failure_does_not_skip_close_or_kill(self):
        result = self.shell(r"""
. $env:FIXTURE_RUNNER @fixtureArgs
$fixtureDumpPath = Join-Path $env:FIXTURE_TEMP 'fixture-dump.ps1'
Set-Content -LiteralPath $fixtureDumpPath 'param($ProcessId, $Folder); "fixture dump"'
function Join-Path($Path, $ChildPath) {
    if ($ChildPath -eq 'write-game-dump.ps1') { return $fixtureDumpPath }
    Microsoft.PowerShell.Management\Join-Path $Path $ChildPath
}
$script:summaryWrites = 0
function Add-Content {
    [CmdletBinding()] param($LiteralPath, [Parameter(ValueFromPipeline)]$Value)
    process { $script:summaryWrites++; throw 'fixture summary write failed' }
}
$game = [pscustomobject]@{ Id=530; HasExited=$false; CloseRequested=$false }
$game | Add-Member ScriptMethod Refresh { }
$game | Add-Member ScriptMethod CloseMainWindow { $this.CloseRequested = $true; return $false }
$game | Add-Member ScriptMethod WaitForExit { return $this.HasExited }
$game | Add-Member ScriptMethod Kill { $this.HasExited = $true }
Close-LaunchWindow $game $env:FIXTURE_TEMP -Game -Dump
if ($script:summaryWrites -ne 2 -or -not $game.CloseRequested -or -not $game.HasExited) {
    throw 'Close or Kill was skipped following the summary failure'
}
""")
        self.assertEqual(result.returncode, 0, result.stdout)

    def install_lock_helper(self):
        if not LOCK_HELPER.is_file():
            self.skipTest(f"MO2 lock helper not found: {LOCK_HELPER}")
        self.lock_helper.parent.mkdir()
        shutil.copyfile(LOCK_HELPER, self.lock_helper)
        self.lock_path = self.mo2 / ".mo2-lock.json"
        self.settings_backup = self.output / self.args["Prefix"] / "settings-backup"

    def fixture_lock(self, *arguments):
        return self.shell(LOCK_HELPER_FIXTURE + r"""
$lockArguments = $env:FIXTURE_LOCK_ARGUMENTS | ConvertFrom-Json
pwsh -NoProfile -NonInteractive -File $fixtureHelper @lockArguments -LockPath $fixtureLockPath
exit $LASTEXITCODE
""", extra_env={"FIXTURE_LOCK_ARGUMENTS": json.dumps(arguments)})

    def run_lock_fixture(self, *, prefix="fixture", failure="", acquire_output=""):
        write_capture(self.temp / f"shared-lock trace {prefix}", 30, TRIALS)
        return self.shell(LOCK_HELPER_FIXTURE + LOCK_RUN_FIXTURE, args=dict(self.args, Prefix=prefix),
                          extra_env={"FIXTURE_LOCK_FAILURE": failure, "FIXTURE_ACQUIRE_OUTPUT": acquire_output})

    def test_shared_lock_blocks_other_owner_before_backup(self):
        self.install_lock_helper()
        other = self.fixture_lock("acquire", "-Owner", "다른 세션", "-Purpose", "profile check")
        self.assertEqual(other.returncode, 0, other.stdout)
        lock = json.loads(other.stdout)["lock"]
        preflight = self.preflight("shared lock")
        before = snapshot(self.tree)
        result = self.shell(LOCK_HELPER_FIXTURE + "& $env:FIXTURE_RUNNER @fixtureArgs\nexit $LASTEXITCODE")
        self.assertNotEqual(result.returncode, 0, result.stdout)
        for output in (preflight, result.stdout):
            for detail in (lock["owner"], lock["purpose"], lock["expiresLocal"]):
                self.assertIn(detail, output)
        self.assertFalse(self.settings_backup.exists())
        self.assertEqual(snapshot(self.tree), before)

    def test_preflight_rejects_active_shared_lock_with_same_owner(self):
        self.install_lock_helper()
        owner = f"run-catchup-ab {self.args['Prefix']}"
        result = self.fixture_lock("acquire", "-Owner", owner, "-Purpose", "same owner check")
        self.assertEqual(result.returncode, 0, result.stdout)
        lock = json.loads(result.stdout)["lock"]
        output = self.preflight("shared lock")
        for detail in (owner, lock["purpose"], lock["expiresLocal"]):
            self.assertIn(detail, output)

    def test_preflight_allows_expired_shared_lock_without_changes(self):
        self.install_lock_helper()
        result = self.fixture_lock("acquire", "-Owner", "other", "-Purpose", "expired check", "-LeaseMinutes", "-1")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertRegex(self.preflight(), r"(?m)^OK   shared lock\b")

    def test_preflight_rejects_expired_shared_lock_with_changes(self):
        self.install_lock_helper()
        result = self.fixture_lock("acquire", "-Owner", "other", "-Purpose", "expired check", "-LeaseMinutes", "-1")
        self.assertEqual(result.returncode, 0, result.stdout)
        saved = self.settings_backup / self.limiter.name
        changed = self.fixture_lock("add-change", "-Id", json.loads(result.stdout)["lock"]["id"],
                                    "-Path", str(self.limiter), "-Backup", str(saved))
        self.assertEqual(changed.returncode, 0, changed.stdout)
        output = self.preflight("shared lock")
        self.assertIn(str(self.limiter), output)
        self.assertIn(str(saved), output)

    def test_shared_lock_renews_for_sixty_minutes_before_launch_and_restore(self):
        self.install_lock_helper()
        result = self.run_lock_fixture()
        self.assertEqual(result.returncode, 0, result.stdout)
        events = (self.temp / "lock-events").read_text(encoding="utf-8").splitlines()
        self.assertIn("acquire 60", events)
        self.assertEqual(events[-5:], ["renew 60", "launch", "renew 60", "restore 10", "release"])

    def test_shared_lock_final_renew_failure_warns_and_restores(self):
        self.install_lock_helper()
        result = self.run_lock_fixture(failure="final-renew")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("before restoring settings", result.stdout)
        self.assertIn("renew failed (exit 1)", result.stdout)
        self.assertIn("fixture renew stderr", result.stdout)
        self.assertIn("Restored settings from", result.stdout)
        self.assertEqual(self.limiter.read_bytes(), LIMITER)
        self.assertEqual(self.ini.read_bytes(), MO2_INI)
        self.assertFalse(self.override.exists())
        self.assertFalse(self.lock_path.exists())

    def test_shared_lock_acquire_uses_last_stdout_json_and_ignores_stderr(self):
        self.install_lock_helper()
        result = self.run_lock_fixture(acquire_output="noisy")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("trace=catchup-ab fps=30 handlers=174", result.stdout)
        self.assertNotIn("fixture acquire stderr", result.stdout)
        self.assertFalse(self.lock_path.exists())
        events = (self.temp / "lock-events").read_text(encoding="utf-8").splitlines()
        self.assertEqual(events.count("status"), 1, events)

    def test_shared_lock_recovers_acquire_id_from_status_on_invalid_json(self):
        self.install_lock_helper()
        result = self.run_lock_fixture(acquire_output="invalid")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("trace=catchup-ab fps=30 handlers=174", result.stdout)
        self.assertFalse(self.lock_path.exists())
        events = (self.temp / "lock-events").read_text(encoding="utf-8").splitlines()
        self.assertEqual(events[:3], ["status", "acquire 60", "status"])

    def test_shared_lock_rejects_status_from_other_owner_after_invalid_acquire_json(self):
        self.install_lock_helper()
        result = self.run_lock_fixture(acquire_output="invalid-other-owner")
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("Status did not report an active lock", result.stdout)
        self.assertFalse(self.settings_backup.exists())
        self.assertEqual(json.loads(self.lock_path.read_text(encoding="utf-8"))["owner"], "another runner")

    def test_shared_lock_released_after_successful_run(self):
        self.install_lock_helper()
        self.assertRegex(self.preflight(), r"(?m)^OK   shared lock\b")
        self.assertFalse(self.lock_path.exists())
        result = self.run_lock_fixture()
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("trace=catchup-ab fps=30 handlers=174", result.stdout)
        self.assertFalse(self.lock_path.exists())
        self.assertFalse((self.settings_backup / "lock-id").exists())
        self.assertFalse((self.settings_backup / "pending").exists())
        self.assertFalse((self.mo2 / ".catchup-ab-recovery").exists())
        self.assertEqual(self.limiter.read_bytes(), LIMITER)
        self.assertEqual(self.ini.read_bytes(), MO2_INI)
        self.assertFalse(self.override.exists())

    def test_shared_lock_released_on_backup_failure(self):
        self.install_lock_helper()
        before = snapshot(self.mo2)
        result = self.shell(LOCK_HELPER_FIXTURE + r"""
function New-Item {
    [CmdletBinding()] param($ItemType, $Path)
    throw 'fixture could not create the capture directory'
}
& $env:FIXTURE_RUNNER @fixtureArgs
exit $LASTEXITCODE
""")
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn("fixture could not create the capture directory", result.stdout)
        self.assertNotIn("Could not release MO2 shared lock", result.stdout)
        self.assertFalse(self.settings_backup.exists())
        self.assertEqual(snapshot(self.mo2), before)

    def test_shared_lock_records_all_restored_files_during_launch(self):
        self.install_lock_helper()
        for prefix, saved_tweaks in (("fixture", "PapyrusTweaks.absent"), ("override", "PapyrusTweaks.ini")):
            with self.subTest(saved_tweaks=saved_tweaks):
                if prefix == "override":
                    self.override.write_bytes(PAPYRUS)
                result = self.run_lock_fixture(prefix=prefix)
                self.assertEqual(result.returncode, 0, result.stdout)
                capture = self.output / prefix
                lock = json.loads((capture / "01-30fps" / "active-lock.json").read_text(encoding="utf-8"))
                self.assertEqual(lock["owner"], f"run-catchup-ab {prefix}")
                self.assertEqual(lock["purpose"], "TraceMode=catchup-ab Limits=30 Repeat=1")
                self.assertEqual(lock["profile"], PROFILE)
                self.assertEqual({Path(change["path"]): Path(change["backup"]) for change in lock["changes"]}, {
                    self.limiter: capture / "settings-backup" / self.limiter.name,
                    self.override: capture / "settings-backup" / saved_tweaks,
                    self.ini: capture / "settings-backup" / self.ini.name,
                })
                self.assertEqual(len(lock["changes"]), 3)
                self.assertFalse(self.lock_path.exists())

    def test_shared_lock_retained_on_restore_failure(self):
        self.install_lock_helper()
        result = self.run_lock_fixture(failure="restore")
        self.assertNotEqual(result.returncode, 0, result.stdout)
        lock = json.loads(self.lock_path.read_text(encoding="utf-8"))
        self.assertEqual(lock["id"], (self.settings_backup / "lock-id").read_text(encoding="utf-8"))
        self.assertIn(f"MO2 shared lock '{lock['id']}' remains", result.stdout)
        self.assertIn("-Recover", result.stdout)
        self.assertTrue((self.settings_backup / "pending").exists())
        self.assertEqual(len(lock["changes"]), 3)
        lock["expiresUnix"] = 1
        self.lock_path.write_text(json.dumps(lock), encoding="utf-8")
        later = self.fixture_lock("acquire", "-Owner", "other", "-Purpose", "after expiry")
        self.assertEqual(later.returncode, 5, later.stdout)
        self.assertEqual(json.loads(later.stdout)["lock"]["changes"], lock["changes"])

    def test_recover_releases_shared_lock_from_journal(self):
        self.install_lock_helper()
        failed = self.run_lock_fixture(failure="restore")
        self.assertNotEqual(failed.returncode, 0, failed.stdout)
        self.assertTrue(self.lock_path.exists())
        result = self.shell(LOCK_HELPER_FIXTURE + "& $env:FIXTURE_RUNNER @fixtureArgs -Recover\nexit $LASTEXITCODE")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("Restored settings from", result.stdout)
        self.assertFalse(self.lock_path.exists())
        self.assertFalse((self.settings_backup / "lock-id").exists())
        self.assertFalse((self.settings_backup / "pending").exists())
        self.assertEqual(self.limiter.read_bytes(), LIMITER)
        self.assertEqual(self.ini.read_bytes(), MO2_INI)
        self.assertFalse(self.override.exists())

    def test_shared_lock_release_can_be_retried_after_restore(self):
        self.install_lock_helper()
        failed = self.run_lock_fixture(failure="release")
        self.assertNotEqual(failed.returncode, 0, failed.stdout)
        self.assertIn("release failed (exit 7)", failed.stdout)
        self.assertTrue(self.lock_path.exists())
        self.assertTrue((self.settings_backup / "lock-id").exists())
        self.assertFalse((self.settings_backup / "pending").exists())
        result = self.shell(LOCK_HELPER_FIXTURE + "& $env:FIXTURE_RUNNER @fixtureArgs -Recover\nexit $LASTEXITCODE")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertFalse(self.lock_path.exists())
        self.assertFalse((self.settings_backup / "lock-id").exists())

    def test_recover_warns_when_shared_lock_id_differs(self):
        self.install_lock_helper()
        failed = self.run_lock_fixture(failure="release")
        self.assertNotEqual(failed.returncode, 0, failed.stdout)
        self.assertTrue((self.settings_backup / "lock-id").exists())
        self.lock_path.unlink()
        other = self.fixture_lock("acquire", "-Owner", "other", "-Purpose", "profile check")
        self.assertEqual(other.returncode, 0, other.stdout)
        before = snapshot(self.mo2)
        result = self.shell(LOCK_HELPER_FIXTURE + "& $env:FIXTURE_RUNNER @fixtureArgs -Recover\nexit $LASTEXITCODE")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertIn("release failed (exit 6)", result.stdout)
        self.assertFalse((self.settings_backup / "lock-id").exists())
        self.assertEqual(snapshot(self.mo2), before)

    def test_missing_shared_lock_helper_preserves_run_with_one_warning(self):
        self.assertIn("OK   shared lock helper missing", self.preflight())
        result = self.run_lock_fixture()
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(result.stdout.count("MO2 shared lock helper missing"), 1, result.stdout)
        self.assertIn("trace=catchup-ab fps=30 handlers=174", result.stdout)
        self.assertFalse((self.mo2 / ".mo2-lock.json").exists())
        self.assertEqual(self.limiter.read_bytes(), LIMITER)
        self.assertEqual(self.ini.read_bytes(), MO2_INI)
        self.assertFalse(self.override.exists())


if __name__ == "__main__":
    unittest.main()
