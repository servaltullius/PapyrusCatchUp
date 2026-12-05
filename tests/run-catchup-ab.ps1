param(
    [Parameter(Mandatory)][ValidatePattern('^[\p{L}\p{N}_-]+(?:\.[\p{L}\p{N}_-]+)*$')][string]$Prefix,
    # Text, because `pwsh -File` passes 30,42 as one string, which [int[]] reads as 3042.
    [ValidateNotNullOrEmpty()][string[]]$Limits = @('30', '42'),
    [ValidateRange('Positive')][int]$Repeat = 2,
    [ValidateRange(30, 144)][int]$Target = 84,
    [ValidateRange(30, 144)][int]$EngageBelow = 50,
    [ValidateSet('accelerate','carried')][string]$CatchUpMode = 'accelerate',
    [ValidateSet('catchup-ab','catchup-exclusions','catchup-holdcalls','catchup-readrule','catchup-getter',
        'catchup-skipfront','catchup-census','catchup-target','catchup-direct')][string]$TraceMode = 'catchup-ab',
    [switch]$NoSkip,
    [ValidateSet('off','on')][string]$SpeedUpNativeCalls = 'off',
    [switch]$SingleChange,
    [switch]$Preflight,
    [switch]$Recover,
    [string]$Mo2Root = 'G:\TAKEALOOK',
    [string]$OutputRoot = (Join-Path $PSScriptRoot '..\captures'),
    [string]$DllPath = (Join-Path $PSScriptRoot '..\build\windows\x64\releasedbg\APBGameplayTrace.dll'),
    [string]$AddressLibrary = (Join-Path $Mo2Root 'mods\Address Library for SKSE Plugins\SKSE\Plugins\versionlib-1-6-1170-0.bin')
)
# One Skyrim process runs all eight Save93 trials. A new process is needed for each FPS limit.
$ErrorActionPreference = 'Stop'
$TraceMode = $TraceMode.ToLowerInvariant()
$CatchUpMode = $CatchUpMode.ToLowerInvariant()
$SpeedUpNativeCalls = $SpeedUpNativeCalls.ToLowerInvariant()
$Mo2Root = [IO.Path]::TrimEndingDirectorySeparator($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Mo2Root))
$OutputRoot = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputRoot)
$captureRoot = Join-Path $OutputRoot $Prefix
$backup = Join-Path $captureRoot 'settings-backup'
$pending = Join-Path $backup 'pending'
$locator = Join-Path $Mo2Root '.catchup-ab-recovery'
$profile = 'APB-CatchUp-Test'
$testMod = 'APB CatchUp Test'
$profileDir = Join-Path $Mo2Root "profiles\$profile"
$profileIni = Join-Path $profileDir 'skyrimcustom.ini'
$modlist = Join-Path $profileDir 'modlist.txt'
$plugins = Join-Path $Mo2Root "mods\$testMod\SKSE\Plugins"
$mo2 = Join-Path $Mo2Root 'ModOrganizer.exe'
$moIni = Join-Path $Mo2Root 'ModOrganizer.ini'
$limiter = Join-Path $plugins 'SSEDisplayTweaks_Custom.ini'
$tweaks = Join-Path $plugins 'PapyrusTweaks.ini'
$poller = Join-Path $PSScriptRoot 'poll_engine_frames.py'
$logs = Join-Path ([Environment]::GetFolderPath('MyDocuments')) 'My Games\Skyrim Special Edition\SKSE'
$frameLimits = @($Limits -split '[,;\s]+' -ne '' | ForEach-Object {
    if ($_ -notmatch '^\d{1,2}$' -or ([int]$_ -ne 0 -and ([int]$_ -lt 20 -or [int]$_ -gt 60))) {
        throw "-Limits takes frame limits from 20 to 60, or 0 for none, not '$_'."
    }
    [int]$_
})
if (-not $frameLimits.Count) { throw '-Limits names no frame limit.' }

function Assert-Idle {
    if (Get-Process SkyrimSE,ModOrganizer -ErrorAction SilentlyContinue) { throw 'Close Skyrim and MO2 first.' }
}

function Wait-Idle([int]$Minutes) {
    # Another tool may use the same MO2 between two launches. Its game is left alone.
    $deadline = [datetime]::UtcNow.AddMinutes($Minutes)
    $told = $false
    while (Get-Process SkyrimSE,ModOrganizer -ErrorAction SilentlyContinue) {
        if ([datetime]::UtcNow -ge $deadline) { throw "Skyrim or MO2 was still running after $Minutes minutes." }
        if (-not $told) { Write-Host "Waiting up to $Minutes minutes for Skyrim and MO2 to close."; $told = $true }
        Start-Sleep -Seconds 5
    }
}

function Get-TestSave {
    $files = @(Get-ChildItem -LiteralPath (Join-Path $profileDir 'saves') -File -Filter 'Save93_*.ess')
    if ($files.Count -ne 1) { throw "Expected exactly one Save93_*.ess, found $($files.Count)." }
    # Quoted cmd arguments still expand %variables%. /v:off disables ! expansion.
    if ($files[0].BaseName -match '[%"\r\n]' -or $mo2 -match '[%"\r\n]') { throw 'Unsupported cmd character in the save name or MO2 path.' }
    $files[0].BaseName
}

function Read-IniText($Path) {
    # Map BOM-less files byte for byte, including ANSI and UTF-8 comments. Decode BOM-marked
    # Unicode with the original encoding; the BOM remains in Text and is written back with it.
    $bytes = [IO.File]::ReadAllBytes($Path)
    $encoding = [Text.Encoding]::Latin1
    foreach ($candidate in [Text.Encoding]::UTF32,[Text.UTF32Encoding]::new($true,$true),
        [Text.Encoding]::Unicode,[Text.Encoding]::BigEndianUnicode,[Text.Encoding]::UTF8) {
        $bom = $candidate.GetPreamble()
        if ($bytes.Length -ge $bom.Length -and
            [Convert]::ToHexString($bytes,0,$bom.Length) -eq [Convert]::ToHexString($bom)) {
            $encoding = $candidate
            break
        }
    }
    [pscustomobject]@{ Text = $encoding.GetString($bytes); Encoding = $encoding }
}

function Get-IniSetting($Path, $Section, $Key) {
    $ini = Read-IniText $Path
    $text = $ini.Text
    $pattern = '(?im)^[\uFEFF \t]*\[(?<section>[^\]\r\n]+)\]|^[ \t]*' + $Key + '[ \t]*=[ \t]*(?<value>[^ \t\r\n;#]+)'
    $currentSection = ''
    $values = @(foreach ($match in [regex]::Matches($text, $pattern)) {
        if ($match.Groups['section'].Success) { $currentSection = $match.Groups['section'].Value }
        elseif ($currentSection -match $Section) { $match.Groups['value'] }
    })
    if ($values.Count -ne 1) { throw "Expected one active $Key in $Path, found $($values.Count)." }
    [pscustomobject]@{ Text = $text; Encoding = $ini.Encoding; Token = $values[0]; Value = $values[0].Value }
}

function Write-IniSetting($Setting, $Path, [string]$Value) {
    $text = $Setting.Text.Remove($Setting.Token.Index, $Setting.Token.Length).Insert($Setting.Token.Index, $Value)
    [IO.File]::WriteAllBytes($Path, $Setting.Encoding.GetBytes($text))
}

function Find-Provider([string]$File, [switch]$AboveTestMod) {
    # The file the game would see without the test mod, or only one that wins over the test mod.
    # modlist.txt lists the highest priority first; overwrite wins over every mod.
    $path = Join-Path $Mo2Root "overwrite\SKSE\Plugins\$File"
    if ([IO.File]::Exists($path)) { return $path }
    foreach ($line in [IO.File]::ReadLines($modlist)) {
        if (-not $line.StartsWith('+')) { continue }
        if ($line.Substring(1).TrimEnd() -eq $testMod) {
            if ($AboveTestMod) { return }
            continue
        }
        $path = Join-Path $Mo2Root "mods\$($line.Substring(1).TrimEnd())\SKSE\Plugins\$File"
        if ([IO.File]::Exists($path)) { return $path }
    }
}

function Get-BaseTweaks {
    $path = Find-Provider 'PapyrusTweaks.ini'
    if (-not $path) { throw 'No enabled mod provides PapyrusTweaks.ini.' }
    $path
}

function Get-TweaksSource {
    if ([IO.File]::Exists($tweaks)) { return $tweaks }
    Get-BaseTweaks
}

function Assert-NoPending {
    $previous = if ([IO.File]::Exists($locator)) {
        $path = [IO.File]::ReadAllText($locator)
        if ([string]::IsNullOrWhiteSpace($path)) {
            throw "Incomplete recovery locator at $locator. Locate the capture with settings-backup/pending for this MO2 and use -Recover."
        }
        $path
    } elseif ([IO.Directory]::Exists($OutputRoot)) {
        foreach ($dir in [IO.Directory]::EnumerateDirectories($OutputRoot)) {
            $marker = Join-Path $dir 'settings-backup\pending'
            if ([IO.File]::Exists($marker) -and [IO.File]::ReadAllText($marker) -eq $Mo2Root) { $dir; break }
        }
    }
    if ($previous) {
        throw "Unrestored settings in '$previous'. Close Skyrim and MO2, then run this script with -Recover -Prefix '$([IO.Path]::GetFileName($previous))' -OutputRoot '$([IO.Path]::GetDirectoryName($previous))' -Mo2Root '$Mo2Root'."
    }
}

function Test-Prerequisites {
    $checks = [ordered]@{
        'processes' = { Assert-Idle }
        'MO2 executable' = { [IO.File]::OpenRead($mo2).Dispose() }
        'ModOrganizer.ini' = { [IO.File]::OpenRead($moIni).Dispose() }
        'trace DLL' = { (Get-FileHash -LiteralPath $DllPath -Algorithm SHA256).Hash }
        'save loader DLL' = { [IO.File]::OpenRead((Join-Path $plugins 'APBTestSaveLoader.dll')).Dispose() }
        'profile' = { Get-Item -LiteralPath $profileDir -ErrorAction Stop | Out-Null }
        'Save93' = { Get-TestSave }
        'bEnableProfiling' = {
            if ((Get-IniSetting $profileIni '^Papyrus$' 'bEnableProfiling').Value -ne '1') { throw 'Expected bEnableProfiling=1.' }
        }
        'FramerateLimit' = {
            $setting = Get-IniSetting $limiter '^Render$' 'FramerateLimit'
            if ($setting.Value -notmatch '^\d+(\.\d+)?$') { throw "Invalid FramerateLimit '$($setting.Value)'." }
            $setting.Value
        }
        'bSpeedUpNativeCalls' = {
            foreach ($file in @((Get-BaseTweaks), (Get-TweaksSource)) | Select-Object -Unique) {
                $value = (Get-IniSetting $file '^Experimental$' 'bSpeedUpNativeCalls').Value
                if ($value -notin 'true','false') { throw "Invalid bSpeedUpNativeCalls '$value' in $file." }
                $value
            }
        }
        'iMaxOpsPerFrame' = {
            foreach ($file in @((Get-BaseTweaks), (Get-TweaksSource)) | Select-Object -Unique) {
                $value = (Get-IniSetting $file '^VM Tweaks( |$)' 'iMaxOpsPerFrame').Value
                if ($value -notmatch '^\d+$') { throw "Invalid iMaxOpsPerFrame '$value' in $file." }
                $value
            }
        }
        'APB CatchUp Test' = {
            if (-not ((Get-Content -LiteralPath $modlist) -match '^\+APB CatchUp Test\s*$')) { throw 'Enable APB CatchUp Test in the test profile.' }
        }
        'settings priority' = {
            $above = foreach ($file in 'SSEDisplayTweaks_Custom.ini','PapyrusTweaks.ini','APBGameplayTrace.dll') { Find-Provider $file -AboveTestMod }
            if ($above) { throw "These files win over ${testMod}: $($above -join ', ')." }
        }
        'conflicting mods' = {
            $conflicts = (Get-Content -LiteralPath $modlist) -match '^\+(Papyrus Catch-Up.*|APB CatchUp Release Test|Adaptive Papyrus Budget.*)\s*$'
            if ($conflicts) { throw "Disable conflicting mods: $($conflicts -join ', ')." }
        }
        'frame counter' = {
            $result = & python -X utf8 -B $poller --resolve --address-library $AddressLibrary 2>&1
            if ($LASTEXITCODE) { throw ($result -join ' ') }
            $result
        }
        'output' = {
            if (Test-Path -LiteralPath $captureRoot) { throw "Output already exists: $captureRoot" }
            if ([IO.File]::Exists($OutputRoot)) { throw "Output root is a file: $OutputRoot" }
            $captureRoot
        }
        'recovery' = { Assert-NoPending }
        'frame limits' = { $frameLimits -join ', ' }
        'catch-up rates' = { if ($EngageBelow -gt $Target) { throw 'EngageBelow exceeds Target.' } }
    }
    $ok = $true
    foreach ($check in $checks.GetEnumerator()) {
        try {
            $detail = & $check.Value
            Write-Host ("OK   {0} {1}" -f $check.Key, ($detail -join ' '))
        } catch {
            Write-Host ("FAIL {0} - {1}" -f $check.Key, $_.Exception.Message)
            $ok = $false
        }
    }
    return $ok
}

function Backup-Settings {
    Assert-Idle
    Assert-NoPending
    $null = New-Item -ItemType Directory -Path $captureRoot -ErrorAction Stop
    $null = New-Item -ItemType Directory -Path $backup
    foreach ($path in $limiter,$moIni) { [IO.File]::Copy($path, (Join-Path $backup ([IO.Path]::GetFileName($path)))) }
    if ([IO.File]::Exists($tweaks)) { [IO.File]::Copy($tweaks, (Join-Path $backup 'PapyrusTweaks.ini')) }
    else { [IO.File]::WriteAllText((Join-Path $backup 'PapyrusTweaks.absent'), '') }
    # Publish the journal before the first external write. The locator also covers a later
    # invocation using another output root. The originals remain with the capture after restore.
    [IO.File]::WriteAllText($pending, $Mo2Root)
    [IO.File]::WriteAllText($locator, $captureRoot)
}

function Set-RunSettings([int]$Limit) {
    Assert-Idle
    if (-not [IO.File]::Exists($pending)) { throw 'Settings have not been backed up.' }
    Write-IniSetting (Get-IniSetting $limiter '^Render$' 'FramerateLimit') $limiter $Limit
    $source = Get-TweaksSource
    Write-IniSetting (Get-IniSetting $source '^Experimental$' 'bSpeedUpNativeCalls') $tweaks (($SpeedUpNativeCalls -eq 'on').ToString().ToLowerInvariant())
}

function Restore-SelectedProfile {
    # Only the profile the launches selected. Anything else in ModOrganizer.ini may have been changed
    # on purpose since the backup, which after a crash can be days old.
    $pattern = '(?m)^selected_profile=[^\r\n]*'
    $current = Read-IniText $moIni
    $selected = [regex]::Match($current.Text, $pattern)
    $before = [regex]::Match((Read-IniText (Join-Path $backup 'ModOrganizer.ini')).Text, $pattern)
    if (-not $before.Success -or -not $selected.Success -or -not $selected.Value.Contains($profile)) { return }
    $text = $current.Text.Remove($selected.Index, $selected.Length).Insert($selected.Index, $before.Value)
    [IO.File]::WriteAllBytes($moIni, $current.Encoding.GetBytes($text))
}

function Restore-Settings([int]$WaitMinutes = 0) {
    if ($WaitMinutes) { Wait-Idle $WaitMinutes } else { Assert-Idle }
    if ([IO.File]::ReadAllText($pending) -ne $Mo2Root) { throw "Backup does not belong to $Mo2Root." }
    $recorded = if ([IO.File]::Exists($locator)) { [IO.File]::ReadAllText($locator) }
    if ($recorded -and $recorded -ne $captureRoot) {
        throw "Another capture owns this MO2 installation. See $locator."
    }
    Restore-SelectedProfile
    [IO.File]::Copy((Join-Path $backup ([IO.Path]::GetFileName($limiter))), $limiter, $true)
    if ([IO.File]::Exists((Join-Path $backup 'PapyrusTweaks.absent'))) { [IO.File]::Delete($tweaks) }
    else { [IO.File]::Copy((Join-Path $backup 'PapyrusTweaks.ini'), $tweaks, $true) }
    [IO.File]::Delete($locator)
    [IO.File]::Delete($pending)
    Write-Host "Restored settings from $backup"
}

function Test-UsvfsGame($Organizer, $GameRow) {
    # The SKSE loader can exit between two process snapshots. In that case require three
    # identities in the *same new* USVFS log: this MO2, Skyrim's parent loader and Skyrim.
    if (-not $Organizer -or -not $GameRow.ExecutablePath) { return $false }
    $sessions = Get-ChildItem -LiteralPath (Join-Path $Mo2Root 'logs') -Filter 'usvfs-*.log' -File -ErrorAction SilentlyContinue
    $owner = "(?m)^create config in $($Organizer.Id)\r?$"
    $loader = "(?m)^inithooks called .* in process [^\r\n]*\\skse64_loader\.exe:$($GameRow.ParentProcessId) "
    $game = "(?m)^inithooks called .* in process $([regex]::Escape($GameRow.ExecutablePath)):$($GameRow.ProcessId) "
    foreach ($session in $sessions) {
        if ($session.CreationTimeUtc -lt $Organizer.StartTime.ToUniversalTime()) { continue }
        $lines = Get-Content -LiteralPath $session.FullName -Raw -ErrorAction SilentlyContinue
        if ($lines -match $owner -and $lines -match $loader -and $lines -match $game) { return $true }
    }
    return $false
}

function Start-TraceGame($Launch, $Environment) {
    Assert-Idle
    $token = [guid]::NewGuid().ToString('N')
    $sets = foreach ($item in $Environment.GetEnumerator()) { 'set "{0}={1}"' -f $item.Key,$item.Value }
    # WMI creates cmd outside the caller's job object. /wait keeps this particular cmd alive
    # while MO2 runs so its descendants can be identified, even on a slow startup.
    $command = 'cmd.exe /d /v:off /c set "APB_CAPTURE_ID={0}" && {1} && start "" /wait "{2}" -p "{3}" "moshortcut://:SKSE"' -f $token,($sets -join ' && '),$mo2,$profile
    $created = Invoke-CimMethod -ClassName Win32_Process -MethodName Create -Arguments @{ CommandLine=$command; CurrentDirectory=$Mo2Root }
    if ($created.ReturnValue -ne 0) { throw "WMI could not start MO2 (code $($created.ReturnValue))." }
    $root = [Diagnostics.Process]::GetProcessById($created.ProcessId)
    $null = $root.Handle
    $rootInfo = Get-CimInstance Win32_Process -Filter "ProcessId=$($root.Id)" -Property CommandLine
    if (-not $rootInfo -or -not $rootInfo.CommandLine.Contains($token)) { throw 'Could not identify the launch command.' }
    $Launch.Cmd = $root
    $Launch.Tree[$root.Id] = $root

    $deadline = [datetime]::UtcNow.AddMinutes(3)
    while ([datetime]::UtcNow -lt $deadline) {
        # Walk actual parent/child relationships, including MO2 helpers and the SKSE loader.
        # Keep an open process handle and check creation time before accepting a child PID.
        $parents = ($Launch.Tree.Keys | ForEach-Object { "ParentProcessId=$_" }) -join ' OR '
        $children = Get-CimInstance Win32_Process -Filter "($parents) OR Name='SkyrimSE.exe'" -Property Name,ProcessId,ParentProcessId,CreationDate,ExecutablePath
        foreach ($row in $children) {
            $childId = [int]$row.ProcessId
            if ($Launch.Tree.ContainsKey($childId)) { continue }
            $parent = $Launch.Tree[[int]$row.ParentProcessId]
            if (-not $parent) {
                if ($row.Name -ne 'SkyrimSE.exe' -or -not (Test-UsvfsGame $Launch.MO2 $row)) { continue }
                $parent = $Launch.MO2
            }
            try {
                $child = [Diagnostics.Process]::GetProcessById($childId)
                $null = $child.Handle
                $born = $child.StartTime
                if ([Math]::Abs(($born - $row.CreationDate).Ticks) -gt 10 -or $born -lt $parent.StartTime -or
                    ($parent.HasExited -and $parent.ExitTime -lt $born)) { $child.Dispose(); continue }
            } catch [ArgumentException] { continue } catch [InvalidOperationException] { continue } catch [ComponentModel.Win32Exception] { continue }
            $Launch.Tree[$childId] = $child
            if ($row.Name -eq 'ModOrganizer.exe' -and $row.ExecutablePath -eq $mo2) { $Launch.MO2 = $child }
            if ($row.Name -eq 'SkyrimSE.exe') { $Launch.Game = $child }
        }
        if ($Launch.Game -and $Launch.MO2) { return }
        if ($root.HasExited) { throw 'The launch command exited before the game was identified.' }
        Start-Sleep -Milliseconds 100
    }
    throw 'Timed out identifying Skyrim in the process tree of this MO2 launch.'
}

function Get-GameBase($Game) {
    # skse64_loader creates Skyrim suspended and resumes it after injecting SKSE. Until then the
    # process has no module list and MainModule is null.
    $deadline = [datetime]::UtcNow.AddSeconds(60)
    while (-not $Game.MainModule) {
        if ($Game.HasExited) { throw "Skyrim exited during startup (code $($Game.ExitCode))." }
        if ([datetime]::UtcNow -ge $deadline) { throw 'Timed out reading the base address of Skyrim.' }
        Start-Sleep -Milliseconds 250
        $Game.Refresh()
    }
    '{0:X}' -f $Game.MainModule.BaseAddress.ToInt64()
}

function Close-LaunchWindow($Process, $Run, [switch]$Game, [switch]$Dump) {
    if (-not $Process -or $Process.HasExited) { return }
    $dumpScript = Join-Path $PSScriptRoot 'write-game-dump.ps1'
    $writeDump = {
        try { & $dumpScript -ProcessId $Process.Id -Folder $Run | Add-Content -LiteralPath (Join-Path $Run 'summary.txt') }
        catch { "Dump failed: $($_.Exception.Message)" | Add-Content -LiteralPath (Join-Path $Run 'summary.txt') }
    }
    if ($Game -and $Dump) { & $writeDump }
    if ($Process.HasExited) { return }
    $Process.Refresh()
    $null = $Process.CloseMainWindow()
    if (-not $Process.WaitForExit(25000)) {
        if ($Game -and -not $Dump) { & $writeDump }
        if (-not $Process.HasExited) { $Process.Kill() }
        if (-not $Process.WaitForExit(5000)) { throw "Could not close owned process $($Process.Id)." }
    }
}

function Save-LaunchLogs($Run, [datetime]$Started) {
    $files = @{'APBGameplayTrace.log'='vm.log'; 'APBGameplayTrace.csv'='vm-events.csv';
        'APBTestSaveLoader.log'='loader.log'; 'SSEDisplayTweaks.log'='display.log'}
    $errors = @()
    foreach ($file in $files.GetEnumerator()) {
        $item = Get-Item -LiteralPath (Join-Path $logs $file.Key) -ErrorAction SilentlyContinue
        if ($item -and $item.LastWriteTimeUtc -ge $Started) {
            try { Copy-Item -LiteralPath $item.FullName -Destination (Join-Path $Run $file.Value) }
            catch { $errors += $_.Exception.Message }
        }
    }
    if ($errors) { throw ($errors -join ' / ') }
}

function Write-Analysis($Run, $Limit) {
    $summary = Join-Path $Run 'summary.txt'
    $scripts = @('analyze_catchup_ab.py', 'analyze_wait_buckets.py', 'analyze_engine_frames.py')
    if (Test-Path -LiteralPath (Join-Path $Run 'present.csv')) { $scripts += 'analyze_gameplay_trace.py' }
    $errors = @()
    foreach ($script in $scripts) {
        $arguments = @('-X','utf8','-B', (Join-Path $PSScriptRoot $script), $Run)
        if ($script -eq 'analyze_wait_buckets.py' -and $Limit -gt 0) {
            $arguments += (1000.0 / $Limit).ToString([Globalization.CultureInfo]::InvariantCulture)
        }
        $result = @(& python @arguments 2>&1)
        $code = $LASTEXITCODE
        # These older tools also print a drain median pooled across different handler counts.
        # Keep their per-trial measurements; the grouped report below computes reductions.
        $result = $result -notmatch '^(off: drain_median_ms=|on: drain_median_ms=|drain median change on vs off:)'
        if ($script -eq 'analyze_gameplay_trace.py') {
            $result = $result -replace ' drain_median_ms=\S+', ''
        }
        @("== $script") + $result | Add-Content -LiteralPath $summary
        if ($code) { $errors += "$script failed (exit $code)" }
    }
    $result = & python -X utf8 -B (Join-Path $PSScriptRoot 'summarize_catchup_runs.py') $Run 2>&1
    $code = $LASTEXITCODE
    $result | Add-Content -LiteralPath $summary
    if ($code) { $errors += "summarize_catchup_runs.py failed (exit $code)" }
    if ($errors) { throw "$($errors -join ', '). See $summary." }
}

function Invoke-TraceLaunch($Run, $Limit, $Environment, $Hash) {
    $summary = Join-Path $Run 'summary.txt'
    $launch = @{ Cmd=$null; MO2=$null; Game=$null; Tree=@{} }
    $render = $null
    # $problem: there is no usable measurement. $warnings: there is one, but something beside it failed.
    $problem = $null
    $warnings = [Collections.Generic.List[string]]::new()
    $started = $null
    $null = New-Item -ItemType Directory -Path $Run
    $environmentPath = Join-Path $Run 'environment.txt'
    @(
        "APBGameplayTraceSHA256=$Hash"
        "FramerateLimit=$Limit"
        "TraceMode=$TraceMode"
        "CatchUpMode=$CatchUpMode"
        "Target=$Target"
        "EngageBelow=$EngageBelow"
        "SkipWaitingCalls=$(-not $NoSkip)"
        'Direct=1'
        "SingleChange=$([bool]$SingleChange)"
        "SpeedUpNativeCalls=$SpeedUpNativeCalls"
        "Profile=$profile"
        "Save=$($Environment.APB_TEST_SAVE)"
        "AddressLibrary=$AddressLibrary"
        "Repeat=$Repeat"
        "Limits=$($frameLimits -join ',')"
        foreach ($entry in $Environment.GetEnumerator()) { "$($entry.Key)=$($entry.Value)" }
    ) | Set-Content -LiteralPath $environmentPath -Encoding utf8
    try {
        @(
            "iMaxOpsPerFrame=$((Get-IniSetting (Get-TweaksSource) '^VM Tweaks( |$)' 'iMaxOpsPerFrame').Value)"
            "bEnableProfiling=$((Get-IniSetting $profileIni '^Papyrus$' 'bEnableProfiling').Value)"
            (Get-Content -LiteralPath $profileIni) -match '^\s*(bEnableLogging|bEnableTrace)\s*='
            (Get-Content -LiteralPath $modlist) -match '^\+.*(Papyrus Tweaks|Papyrus Catch-Up|APB)'
        ) | Add-Content -LiteralPath $environmentPath
        Set-RunSettings $Limit
        "bSpeedUpNativeCalls=$((Get-IniSetting $tweaks '^Experimental$' 'bSpeedUpNativeCalls').Value)" | Add-Content -LiteralPath $environmentPath
        $started = [datetime]::UtcNow
        Start-TraceGame $launch $Environment
        $game = $launch.Game
        $base = Get-GameBase $game
        $frameArgs = @('-B', ('"' + $poller + '"'), $game.Id, $base, ('"' + (Join-Path $Run 'engine-render.csv') + '"'),
            '--address-library', ('"' + $AddressLibrary + '"'))
        $render = Start-Process -FilePath (Get-Command python).Source -ArgumentList $frameArgs -WindowStyle Hidden -PassThru -RedirectStandardError (Join-Path $Run 'render.stderr.txt')
        $deadline = [datetime]::UtcNow.AddMinutes(14)
        $vmLog = Join-Path $logs 'APBGameplayTrace.log'
        $shown = 0
        $framesLost = $false
        while ($true) {
            $item = Get-Item -LiteralPath $vmLog -ErrorAction SilentlyContinue
            if ($item -and $item.LastWriteTimeUtc -ge $started) {
                $lines = @(Get-Content -LiteralPath $vmLog)
                foreach ($line in @($lines -match 'gameplay end trial=') | Select-Object -Skip $shown) {
                    $shown++
                    $front = [regex]::Match($line, 'foreground_pct=([\d.]+)').Groups[1].Value
                    $note = if ($front -and [double]::Parse($front, [Globalization.CultureInfo]::InvariantCulture) -lt 95) {
                        '. WARNING: this trial does not count; keep the game window in front' }
                    Write-Host "  trial $shown of 8 done, game in front $front%$note"
                }
                $aborted = $lines -match 'gameplay trace aborted'
                if ($aborted) { throw $aborted[-1] }
                if ($lines -match 'gameplay trace complete') {
                    $count = @($lines -match 'gameplay result trial=').Count
                    if ($count -ne 8) { throw "Trace completed with $count results, expected 8." }
                    break
                }
            }
            if ($game.HasExited) { throw "Skyrim exited before the trace completed (code $($game.ExitCode))." }
            if ($render.HasExited -and -not $framesLost) {
                $framesLost = $true
                $warnings.Add('The frame poller stopped early; see render.stderr.txt. Frame times are incomplete.')
            }
            if ([datetime]::UtcNow -ge $deadline) { throw 'Timed out waiting for the eight trials.' }
            Start-Sleep -Seconds 2
        }
    } catch {
        $problem = $_.Exception.Message
    } finally {
        # Use only pinned handles from this launch. Attempt each cleanup even if another fails. What fails
        # here does not touch the measurement, except for the logs that hold it.
        foreach ($action in @(
            { Close-LaunchWindow $launch.Game $Run -Game -Dump:([bool]$problem) },
            { if ($render -and -not $render.WaitForExit(5000)) { $render.Kill(); if (-not $render.WaitForExit(5000)) { throw 'Could not close frame poller.' } }
              if ($render -and $render.ExitCode -ne 0 -and -not $framesLost) { throw "Frame poller exit $($render.ExitCode)." } },
            { if ($launch.MO2 -and -not $launch.MO2.WaitForExit(5000)) { Close-LaunchWindow $launch.MO2 $Run } },
            { if ($launch.Cmd -and -not $launch.Cmd.WaitForExit(3000)) {
                  $launch.Cmd.Kill()
                  if (-not $launch.Cmd.WaitForExit(5000)) { throw 'Could not close launch command.' }
              } }
        )) {
            try { & $action } catch { $warnings.Add($_.Exception.Message) }
        }
        try { if ($started) { Save-LaunchLogs $Run $started } }
        catch { $problem = (@($problem, $_.Exception.Message) -ne $null) -join ' / ' }
        if ($launch.MO2 -and -not $launch.Game -and (Get-Process SkyrimSE -ErrorAction SilentlyContinue)) {
            $problem += ' A Skyrim that could not be tied to this launch is still running; close it.'
        }
        foreach ($process in $launch.Tree.Values) { $process.Dispose() }
        if ($render) { $render.Dispose() }
    }
    if (-not $problem) {
        $missing = 'vm.log','vm-events.csv' | Where-Object { -not [IO.File]::Exists((Join-Path $Run $_)) }
        if ($missing) { $problem = "Not saved: $($missing -join ', ')." }
    }
    if (-not $problem) {
        try { Write-Analysis $Run $Limit } catch { $warnings.Add($_.Exception.Message) }
    }
    foreach ($warning in $warnings) {
        "warning=$warning" | Add-Content -LiteralPath $summary
        Write-Host "  WARNING $warning"
    }
    if ($problem) {
        @('status=failed', $problem) | Add-Content -LiteralPath $summary
        throw $problem
    }
    'status=complete' | Add-Content -LiteralPath $summary
}

if ($MyInvocation.InvocationName -eq '.') { return }
if ($Preflight) {
    if (Test-Prerequisites) { exit 0 }
    exit 1
}

# Serialize competing runners for this installation, including recovery. A killed runner
# automatically releases the mutex; its on-disk journal survives.
$key = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData([Text.Encoding]::UTF8.GetBytes($Mo2Root.ToUpperInvariant())))
$mutex = [Threading.Mutex]::new($false, "Global\APB-CatchUp-$key")
$acquired = $false
try {
    try { $acquired = $mutex.WaitOne(0) } catch [Threading.AbandonedMutexException] { $acquired = $true }
    if (-not $acquired) { throw 'Another runner is using this MO2 installation.' }
    if ($Recover) { Restore-Settings; exit 0 }
    if (-not (Test-Prerequisites)) { exit 1 }
    $hash = (Get-FileHash -LiteralPath $DllPath -Algorithm SHA256).Hash
    $environment = [ordered]@{
        APB_TEST_SAVE=(Get-TestSave); APB_STRESS='0'; APB_GAMEPLAY_TRACE=$TraceMode; APB_CATCHUP_MODE=$CatchUpMode
        APB_CATCHUP_TARGET=$Target; APB_CATCHUP_ENGAGE=$EngageBelow; APB_CATCHUP_SKIP=[int](-not $NoSkip)
        APB_CATCHUP_DIRECT=1; APB_EQUIP_SINGLE=[int]$SingleChange.IsPresent
        APB_CATCHUP_ON=''; APB_QUEST_PROBE=''; APB_SOAK_JB1=''; APB_SURVEY_SAVES=''
    }
    Backup-Settings
    $restoreProblem = $null
    $failed = @()
    try {
        $deployed = Join-Path $plugins 'APBGameplayTrace.dll'
        if (-not [IO.File]::Exists($deployed) -or (Get-FileHash -LiteralPath $deployed).Hash -ne $hash) {
            Copy-Item -LiteralPath $DllPath -Destination $deployed -Force
        }
        if ((Get-FileHash -LiteralPath $deployed).Hash -ne $hash) { throw 'Deployed trace DLL hash mismatch.' }
        $index = 0
        $blocked = $false
        for ($round = 1; $round -le $Repeat; $round++) {
            foreach ($limit in $frameLimits) {
                $index++
                $name = '{0:D2}-{1}fps' -f $index,$limit
                if ($blocked) { $failed += "$name - not started"; continue }
                try { Wait-Idle 10 } catch {
                    # It would only time out again for every launch that is left.
                    $blocked = $true
                    $failed += "$name - $($_.Exception.Message)"
                    Write-Host "FAIL $($failed[-1])"
                    continue
                }
                Write-Host "Starting $name ($index of $($Repeat * $frameLimits.Count))"
                try {
                    Invoke-TraceLaunch (Join-Path $captureRoot $name) $limit $environment $hash
                } catch {
                    $failed += "$name - $($_.Exception.Message)"
                    Write-Host "FAIL $($failed[-1])"
                }
            }
        }
    } finally {
        try { Restore-Settings 10 } catch {
            $restoreProblem = $_.Exception.Message
            Write-Host "Settings still pending in '$backup'. Close Skyrim and MO2 and repeat this command with -Recover. $restoreProblem"
        }
    }
    $report = @(& python -X utf8 -B (Join-Path $PSScriptRoot 'summarize_catchup_runs.py') $captureRoot 2>&1)
    $summaryCode = $LASTEXITCODE
    if ($failed.Count) { $report += "Failed launches ($($failed.Count)):"; $report += $failed }
    if ($restoreProblem) { $report += "Restore failed: $restoreProblem" }
    $report | Tee-Object -LiteralPath (Join-Path $captureRoot 'summary.txt')
    if ($failed.Count -or $restoreProblem) { exit 1 }
    exit $summaryCode
} finally {
    if ($acquired) { $mutex.ReleaseMutex() }
    $mutex.Dispose()
}
