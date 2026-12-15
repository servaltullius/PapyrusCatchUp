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
    [string]$DllPath = (Join-Path $(if (Test-Path 'G:\skyrim-build' -PathType Container) { 'G:\skyrim-build\PapyrusCatchUp' } else { "$PSScriptRoot\.." }) 'build\windows\x64\releasedbg\APBGameplayTrace.dll'),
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
$lockIdFile = Join-Path $backup 'lock-id'
$lockHelper = Join-Path $Mo2Root 'TOOLS\mo2-lock.ps1'
$lockPath = Join-Path $Mo2Root '.mo2-lock.json'
$lockOwner = "run-catchup-ab $Prefix"
$lockLeaseMinutes = 60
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
$gameIdentificationTimeout = [timespan]::FromMinutes(3)
$launchExitGrace = [timespan]::FromSeconds(15)
$launchClockTolerance = [timespan]::FromSeconds(60)
$cmdPinAttempts = 3
$cmdPinRetryMilliseconds = 200
$maxGameCloseAttempts = 2
$script:environmentReaderError = $null
$script:environmentReaderErrorReported = $false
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
    # ReadAllLines, not ReadLines: a return inside the loop would leave the file open, and MO2 then
    # cannot save modlist.txt when it exits (Windows "file in use" dialog).
    foreach ($line in [IO.File]::ReadAllLines($modlist)) {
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

function Invoke-SharedLock([string]$Action, [string[]]$Arguments, [switch]$AllowMissingLock) {
    $PSNativeCommandUseErrorActionPreference = $false
    $result = @(& pwsh -NoProfile -NonInteractive -File $lockHelper $Action @Arguments -LockPath $lockPath 2>&1)
    $code = $LASTEXITCODE
    # PowerShell preserves redirected native stderr as ErrorRecord objects.
    $stdout, $stderr = $result.Where({ $_ -isnot [System.Management.Automation.ErrorRecord] }, 'Split')
    $diagnostics = if ($stderr.Count) { " Stderr: $($stderr -join ' ')" }
    if ($code) {
        $message = "MO2 shared lock $Action failed (exit $code): $($stdout -join ' ')$diagnostics"
        if ($AllowMissingLock -and $code -eq 6) { Write-Warning $message; return }
        throw $message
    }

    $json = $stdout | Where-Object { $_ -match '^\s*\{' } | Select-Object -Last 1
    try {
        if (-not $json) { throw 'No JSON object on stdout.' }
        $response = ConvertFrom-Json -InputObject $json
        if ($Action -eq 'acquire' -and -not $response.lock.id) { throw 'No lock id in the acquire response.' }
        return $response
    } catch {
        $problem = $_.Exception.Message
    }

    if ($Action -eq 'acquire') {
        try {
            $status = Invoke-SharedLock status
            if ($status.locked -and $status.expired -eq $false -and $status.lock.owner -ceq $lockOwner -and $status.lock.id) {
                return $status
            }
            $problem += ' Status did not report an active lock with an id owned by this runner.'
        } catch {
            $problem += " Could not read lock status: $($_.Exception.Message)"
        }
    }
    throw "MO2 shared lock $Action returned an invalid response: $problem$diagnostics"
}

function Release-SharedLock([string]$Id, [switch]$Restored, [switch]$AllowMissingLock) {
    $arguments = @('-Id', $Id)
    if ($Restored) { $arguments += '-Restored' }
    $null = Invoke-SharedLock release $arguments -AllowMissingLock:$AllowMissingLock
    if ([IO.File]::Exists($lockIdFile) -and [IO.File]::ReadAllText($lockIdFile) -eq $Id) {
        [IO.File]::Delete($lockIdFile)
    }
}

function Test-Prerequisites {
    $checks = [ordered]@{
        'processes' = { Assert-Idle }
        'shared lock' = {
            if (-not [IO.File]::Exists($lockHelper)) { return 'helper missing' }
            $status = Invoke-SharedLock status
            if ($status.locked -and -not $status.expired) {
                throw "Held by '$($status.lock.owner)' for '$($status.lock.purpose)' until $($status.lock.expiresLocal)."
            }
            if ($status.locked -and @($status.lock.changes).Count) {
                $changes = foreach ($change in $status.lock.changes) { "'$($change.path)' (backup '$($change.backup)')" }
                throw "Expired lock lists pending changes: $($changes -join ', ')."
            }
            if ($status.running) { throw "Close the game and MO2 first. Running: $($status.running -join ', ')." }
        }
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

function Backup-Settings([string]$SharedLockId) {
    Assert-Idle
    Assert-NoPending
    $null = New-Item -ItemType Directory -Path $captureRoot -ErrorAction Stop
    $null = New-Item -ItemType Directory -Path $backup
    foreach ($path in $limiter,$moIni) { [IO.File]::Copy($path, (Join-Path $backup ([IO.Path]::GetFileName($path)))) }
    if ([IO.File]::Exists($tweaks)) { [IO.File]::Copy($tweaks, (Join-Path $backup 'PapyrusTweaks.ini')) }
    else { [IO.File]::WriteAllText((Join-Path $backup 'PapyrusTweaks.absent'), '') }
    if ($SharedLockId) { [IO.File]::WriteAllText($lockIdFile, $SharedLockId) }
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

function Get-LaunchProcessRows($Filter) {
    Get-CimInstance Win32_Process -Filter $Filter -Property Name,ProcessId,ParentProcessId,CreationDate,ExecutablePath,CommandLine
}

function Get-ProcessEnvironmentVariable([int]$ProcessId, [string]$Name, [ref]$Readable) {
    if ($Readable) { $Readable.Value = $false }
    if ($script:environmentReaderError) { return $null }
    try {
        if (-not $IsWindows -or [Runtime.InteropServices.RuntimeInformation]::ProcessArchitecture -ne 'X64') { return $null }
        if (-not ('CatchupProcessEnvironmentV2' -as [type])) {
            try { Add-Type -ErrorAction Stop -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;

public static class CatchupProcessEnvironmentV2
{
    private const uint ProcessQueryLimitedInformation = 0x1000;
    private const uint ProcessVmRead = 0x0010;
    private const int ProcessBasicInformation = 0;
    private const int MaxEnvironmentBytes = 1024 * 1024;
    // Native x64 PEB and RTL_USER_PROCESS_PARAMETERS layout.
    private const int ProcessParametersOffset = 0x20;
    private const int EnvironmentOffset = 0x80;
    private const int EnvironmentSizeOffset = 0x3f0;

    [StructLayout(LayoutKind.Sequential)]
    private struct BasicInformation
    {
        public int ExitStatus;
        public IntPtr PebBaseAddress;
        public UIntPtr AffinityMask;
        public int BasePriority;
        public UIntPtr ProcessId;
        public UIntPtr ParentProcessId;
    }

    [DllImport("kernel32.dll")]
    private static extern SafeProcessHandle OpenProcess(uint access, bool inherit, int processId);

    [DllImport("kernel32.dll")]
    private static extern bool IsWow64Process(SafeProcessHandle process, out bool wow64);

    [DllImport("ntdll.dll")]
    private static extern int NtQueryInformationProcess(SafeProcessHandle process, int informationClass,
        out BasicInformation information, int length, out int returnedLength);

    [DllImport("kernel32.dll")]
    private static extern bool ReadProcessMemory(SafeProcessHandle process, IntPtr address,
        [Out] byte[] bytes, UIntPtr size, out UIntPtr bytesRead);

    private static byte[] Read(SafeProcessHandle process, IntPtr address, int length)
    {
        var bytes = new byte[length];
        return ReadProcessMemory(process, address, bytes, (UIntPtr)length, out UIntPtr read)
            && read.ToUInt64() == (ulong)length ? bytes : null;
    }

    private static IntPtr ReadPointer(SafeProcessHandle process, IntPtr address)
    {
        var bytes = Read(process, address, sizeof(long));
        return bytes == null ? IntPtr.Zero : new IntPtr(BitConverter.ToInt64(bytes, 0));
    }

    public static bool TryGetVariable(int processId, string name, out string value)
    {
        value = null;
        using (var process = OpenProcess(ProcessQueryLimitedInformation | ProcessVmRead, false, processId))
        {
            if (process.IsInvalid || !IsWow64Process(process, out bool wow64) || wow64)
                return false;
            int length = Marshal.SizeOf<BasicInformation>();
            if (NtQueryInformationProcess(process, ProcessBasicInformation, out BasicInformation information,
                length, out int returnedLength) != 0 || returnedLength != length || information.PebBaseAddress == IntPtr.Zero)
                return false;
            var parameters = ReadPointer(process, IntPtr.Add(information.PebBaseAddress, ProcessParametersOffset));
            if (parameters == IntPtr.Zero)
                return false;
            var header = Read(process, parameters, 2 * sizeof(uint));
            if (header == null)
                return false;
            uint maximumLength = BitConverter.ToUInt32(header, 0);
            uint parameterLength = BitConverter.ToUInt32(header, sizeof(uint));
            if (parameterLength < EnvironmentSizeOffset + sizeof(ulong) || maximumLength < parameterLength)
                return false;
            var environment = ReadPointer(process, IntPtr.Add(parameters, EnvironmentOffset));
            if (environment == IntPtr.Zero || (environment.ToInt64() & 1) != 0)
                return false;
            var sizeBytes = Read(process, IntPtr.Add(parameters, EnvironmentSizeOffset), sizeof(ulong));
            ulong size = sizeBytes == null ? 0 : BitConverter.ToUInt64(sizeBytes, 0);
            if (size < 4 || size > MaxEnvironmentBytes || size % 2 != 0)
                return false;

            var bytes = Read(process, environment, (int)size);
            if (bytes == null)
                return false;
            string block = Encoding.Unicode.GetString(bytes);
            int end = block.IndexOf("\0\0", StringComparison.Ordinal);
            if (end < 0)
                return false;
            foreach (var entry in block.Substring(0, end).Split('\0'))
            {
                if (entry.IndexOf('=') == name.Length && entry.StartsWith(name, StringComparison.OrdinalIgnoreCase))
                {
                    value = entry.Substring(name.Length + 1);
                    break;
                }
            }
            return true;
        }
    }
}
'@
            } catch {
                $script:environmentReaderError = $_.Exception.Message -replace '[\r\n]+', ' '
                return $null
            }
        }
        $value = $null
        $ok = [CatchupProcessEnvironmentV2]::TryGetVariable($ProcessId, $Name, [ref]$value)
        if ($Readable) { $Readable.Value = $ok }
        if ($ok) { return $value }
        return $null
    } catch { return $null }
}

function Test-ProcessCreationTime($StartTime, $CreationDate) {
    $null -ne $StartTime -and ($null -eq $CreationDate -or
        [Math]::Abs(($StartTime.ToUniversalTime() - $CreationDate.ToUniversalTime()).Ticks) -le 10)
}

function Open-LaunchProcess([int]$ProcessId, $CreationDate, [string]$ExpectedName) {
    $process = $null
    $pinned = $false
    try {
        $process = [Diagnostics.Process]::GetProcessById($ProcessId)
        $handle = $process.Handle
        if ($null -ne $handle -and $handle -ne [IntPtr]::Zero -and
            (-not $ExpectedName -or ($process.ProcessName + '.exe') -ieq $ExpectedName) -and
            (Test-ProcessCreationTime $process.StartTime $CreationDate)) {
            $pinned = $true
            return $process
        }
    } catch { return $null }
    finally {
        if ($process -and -not $pinned) {
            try { $process.Dispose() } catch { }
        }
    }
    return $null
}

function Get-LaunchTokenStatus($Launch, [int]$ProcessId) {
    $readable = $false
    $value = Get-ProcessEnvironmentVariable $ProcessId 'APB_CAPTURE_ID' ([ref]$readable)
    if (-not $readable) {
        if ($script:environmentReaderError -and -not $script:environmentReaderErrorReported -and $Launch.Summary) {
            try {
                "diagnostic_error=environment reader: $script:environmentReaderError" | Add-Content -LiteralPath $Launch.Summary
                $script:environmentReaderErrorReported = $true
            } catch { }
        }
        return 'unreadable'
    }
    if ($null -eq $value) { return 'absent' }
    if ([string]::Equals($value, $Launch.Token, [StringComparison]::Ordinal)) { return 'match' }
    return 'mismatch'
}

function Update-LaunchOwnership($Launch, [switch]$Identify) {
    $result = @{ TokenGame=$null; RecentOwned=$false; Unreadable=$false; UnownedGame=$false; UnownedLoader=$false }
    $earliestStart = $Launch.Started - $launchClockTolerance
    foreach ($row in (Get-LaunchProcessRows "Name='ModOrganizer.exe' OR Name='skse64_loader.exe' OR Name='SkyrimSE.exe'")) {
        if ($row.Name -eq 'ModOrganizer.exe' -and $row.ExecutablePath -ne $mo2) { continue }
        $id = [int]$row.ProcessId
        $process = $Launch.Tree[$id] ?? $Launch.Adopted[$id]
        $owned = $false
        $tokenStatus = 'unreadable'
        if ($process) {
            if ($process.HasExited) { continue }
            $owned = Test-ProcessCreationTime $process.StartTime $row.CreationDate
            if ($owned -and $Launch.Adopted.ContainsKey($id)) { $tokenStatus = 'match' }
            elseif ($owned -and $Identify) { $tokenStatus = Get-LaunchTokenStatus $Launch $id }
        } else {
            $process = Open-LaunchProcess $id $row.CreationDate $row.Name
            if (-not $process) {
                # Opening can race with exit or PID reuse. Only a still-current row needs protection.
                $current = Get-LaunchProcessRows "ProcessId=$id"
                if (-not $current -or $current.Name -ine $row.Name -or $current.CreationDate -ne $row.CreationDate) { continue }
            } else {
                try {
                    if ($process.HasExited) { continue }
                    $tokenStatus = Get-LaunchTokenStatus $Launch $id
                    if ($process.HasExited) { continue }
                    $born = $row.CreationDate ?? $process.StartTime
                    if ($tokenStatus -eq 'match' -and $born.ToUniversalTime() -ge $earliestStart) {
                        $Launch.Adopted[$id] = $process
                        $Launch.ProcessRows[$id] = $row
                        $owned = $true
                    }
                } finally {
                    if (-not $owned) { $process.Dispose() }
                }
            }
        }
        if ($owned -and $row.Name -eq 'ModOrganizer.exe') {
            $Launch.OwnedOrganizers[$id] = $process
        }
        if ($owned -and $tokenStatus -eq 'match') {
            if ($row.Name -eq 'SkyrimSE.exe' -and -not $result.TokenGame) { $result.TokenGame = $process }
            if (($row.CreationDate ?? $process.StartTime).ToUniversalTime() -ge $earliestStart) {
                $result.RecentOwned = $true
            }
        } elseif (-not $owned) {
            if ($row.Name -eq 'SkyrimSE.exe') { $result.UnownedGame = $true }
            if ($row.Name -eq 'skse64_loader.exe') { $result.UnownedLoader = $true }
        }
        if ($tokenStatus -eq 'unreadable' -and (-not $owned -or $Identify)) { $result.Unreadable = $true }
    }
    return $result
}

function Format-LaunchCommandLine($CommandLine) {
    ($CommandLine -replace '(?i)(APB_CAPTURE_ID=)[^"\s&]+', '$1<redacted>') -replace '[\r\n]', ' '
}

function Set-LaunchLookupError($Launch, $Source, [string]$Message) {
    $previous = $Launch.LookupErrors[$Source]
    if ($Message -and $previous -and $previous.Message -ceq $Message) {
        $previous.Repeats++
        return
    }
    $Launch.LookupErrors.Remove($Source)
    try {
        if ($previous.Repeats) {
            "diagnostic_error=$Source repeated $($previous.Repeats) times" | Add-Content -LiteralPath $Launch.Summary
        }
        if ($Message) {
            $Launch.LookupErrors[$Source] = @{ Message=$Message; Repeats=0 }
            "diagnostic_error=${Source}: $Message" | Add-Content -LiteralPath $Launch.Summary
        }
    } catch { }
}

function Get-LaunchExitDiagnostics($Launch) {
    "snapshot_utc=$([datetime]::UtcNow.ToString('o'))"
    if (-not $Launch.Cmd) {
        $line = "cmd pid=$($Launch.CmdId) parent_pid=$($Launch.CmdInfo.ParentProcessId) pin_failure=$($Launch.PinFailure) token=unreadable command_line=$($Launch.RequestedCommand)"
        if ($Launch.WmiError) { $line += " wmi_error=$($Launch.WmiError)" }
        $line
    }
    foreach ($id in (@($Launch.Tree.Keys) + @($Launch.Adopted.Keys) | Sort-Object)) {
        try {
            $process = $Launch.Tree[$id] ?? $Launch.Adopted[$id]
            $row = $Launch.ProcessRows[$id]
            $kind = if ($id -eq $Launch.CmdId) { 'cmd' } elseif ($Launch.Adopted.ContainsKey($id)) { 'adopted' } else { 'tree' }
            $exited = $process.HasExited
            $line = "$kind pid=$id parent_pid=$($row.ParentProcessId) name=$($row.Name) start_utc=$($process.StartTime.ToUniversalTime().ToString('o')) exited=$exited token=$(Get-LaunchTokenStatus $Launch $id)"
            if ($exited) { $line += " exit_utc=$($process.ExitTime.ToUniversalTime().ToString('o')) exit_code=$($process.ExitCode)" }
            if ($kind -eq 'cmd') { $line += " pin_failure=$($Launch.PinFailure)" }
            if ($row.Name -in 'cmd.exe','ModOrganizer.exe') { $line += " command_line=$(Format-LaunchCommandLine $row.CommandLine)" }
            $line
        } catch { "diagnostic_error=tracked PID ${id}: $($_.Exception.Message)" }
    }
    try {
        $filter = "Name='ModOrganizer.exe' OR Name='skse64_loader.exe' OR Name='SkyrimSE.exe'"
        if ($null -ne $Launch.CmdId) { $filter += " OR (Name='cmd.exe' AND ProcessId=$($Launch.CmdId))" }
        $rows = @(Get-LaunchProcessRows $filter)
        if ($Launch.CmdInfo -and $Launch.CmdId -notin $rows.ProcessId) { $rows += $Launch.CmdInfo }
        foreach ($row in $rows) {
            $born = if ($row.CreationDate) { $row.CreationDate.ToUniversalTime().ToString('o') }
            $line = "process pid=$($row.ProcessId) parent_pid=$($row.ParentProcessId) name=$($row.Name) created_utc=$born path=$($row.ExecutablePath) token=$(Get-LaunchTokenStatus $Launch $row.ProcessId)"
            if ($row.Name -in 'cmd.exe','ModOrganizer.exe') {
                $commandLine = $row.CommandLine
                if ($row.Name -eq 'cmd.exe' -and ($null -eq $commandLine -or -not $commandLine.Contains($Launch.Token))) {
                    $commandLine = '<unverified>'
                }
                $line += " command_line=$(Format-LaunchCommandLine $commandLine)"
            }
            $line
        }
    } catch { "diagnostic_error=process snapshot: $($_.Exception.Message)" }
    try {
        $logDir = Join-Path $Mo2Root 'logs'
        if (Test-Path -LiteralPath $logDir) {
            foreach ($session in (Get-ChildItem -LiteralPath $logDir -Filter 'usvfs-*.log' -File)) {
                if ($session.CreationTimeUtc -lt $Launch.Started) { continue }
                try {
                    $lines = Get-Content -LiteralPath $session.FullName -Raw
                    $owners = foreach ($match in [regex]::Matches([string]$lines, '(?im)^create config in (\d+)\r?$')) {
                        $match.Groups[1].Value
                    }
                    "usvfs file=$($session.Name) owner_pids=$($owners -join ',')"
                } catch { "diagnostic_error=USVFS log $($session.Name): $($_.Exception.Message)" }
            }
        }
    } catch { "diagnostic_error=USVFS logs: $($_.Exception.Message)" }
}

function Write-LaunchExitDiagnostics($Launch, [string]$Phase) {
    try {
        $Phase | Add-Content -LiteralPath $Launch.Summary
        Get-LaunchExitDiagnostics $Launch | Add-Content -LiteralPath $Launch.Summary
    } catch {
        try { "diagnostic_error=$($_.Exception.Message)" | Add-Content -LiteralPath $Launch.Summary } catch { }
    }
}

function Start-TraceGame($Launch, $Environment, $Warnings) {
    Assert-Idle
    $token = [guid]::NewGuid().ToString('N')
    $Launch.Token = $token
    $sets = foreach ($item in $Environment.GetEnumerator()) { 'set "{0}={1}"' -f $item.Key,$item.Value }
    # WMI creates cmd outside the caller's job object. /wait keeps this particular cmd alive
    # while MO2 runs so its descendants can be identified, even on a slow startup.
    $command = 'cmd.exe /d /v:off /c set "APB_CAPTURE_ID={0}" && {1} && start "" /wait "{2}" -p "{3}" "moshortcut://:SKSE"' -f $token,($sets -join ' && '),$mo2,$profile
    $Launch.RequestedCommand = Format-LaunchCommandLine $command
    $Launch.Started = [datetime]::UtcNow
    try {
        $created = Invoke-CimMethod -ClassName Win32_Process -MethodName Create -Arguments @{ CommandLine=$command; CurrentDirectory=$Mo2Root }
    } catch {
        # WMI may have created cmd before delivery of the reply failed. Keep the reason for the
        # diagnostics, since a real failure otherwise shows up only as missing candidates.
        $Launch.WmiError = $_.Exception.Message -replace '[\r\n]+', ' '
        $created = $null
    }
    $root = $null
    if ($null -eq $created) {
        $Launch.PinFailure = 'wmi_reply'
        $Launch.CmdId = $null
    } else {
        if ($created.ReturnValue -ne 0) {
            $Launch.Started = $null
            throw "WMI could not start MO2 (code $($created.ReturnValue))."
        }
        $Launch.CmdId = [int]$created.ProcessId
        $Launch.PinFailure = 'open_handle'
        for ($attempt = 1; $attempt -le $cmdPinAttempts; $attempt++) {
            try {
                if (-not $root) { $root = Open-LaunchProcess $Launch.CmdId $null 'cmd.exe' }
                if ($root) { $Launch.PinFailure = 'query_command_line' }
                $info = Get-LaunchProcessRows "ProcessId=$($Launch.CmdId)"
                if ($info) { $Launch.CmdInfo = $info }
                if ($root) {
                    $Launch.PinFailure = 'verify_command_line_and_creation_time'
                    if ($info.CommandLine -and $info.CommandLine.Contains($token) -and
                        (Test-ProcessCreationTime $root.StartTime $info.CreationDate)) {
                        $Launch.Cmd = $root
                        $Launch.Tree[$root.Id] = $root
                        $Launch.ProcessRows[$root.Id] = $info
                        $Launch.PinFailure = $null
                        break
                    }
                }
            } catch { }
            if (($root -and $root.HasExited) -or $attempt -eq $cmdPinAttempts) { break }
            Start-Sleep -Milliseconds $cmdPinRetryMilliseconds
        }
    }
    $deadline = [datetime]::UtcNow + $gameIdentificationTimeout
    if (-not $Launch.Cmd) {
        if ($root) { $root.Dispose() }
        $Launch.CmdGone = $true
        Write-LaunchExitDiagnostics $Launch '== Launch command could not be pinned'
    }

    $emptySince = $null
    $earliestStart = $Launch.Started - $launchClockTolerance
    $observedExit = [bool]$Launch.PinFailure
    $reportedUnreadable = $false
    try {
        while ([datetime]::UtcNow -lt $deadline) {
            if ($Launch.Cmd -and $Launch.Cmd.HasExited) { $Launch.CmdGone = $true }
            if ($Launch.Tree.Count) {
                # Keep walking from every pinned parent, including the ones that have exited.
                $parents = ($Launch.Tree.Keys | ForEach-Object { "ParentProcessId=$_" }) -join ' OR '
                $children = $null
                try {
                    $children = Get-LaunchProcessRows "($parents) OR Name='SkyrimSE.exe'"
                    Set-LaunchLookupError $Launch 'tree process lookup' ''
                }
                catch {
                    if (-not $Launch.CmdGone -and -not $Launch.Cmd.HasExited) { throw }
                    $Launch.CmdGone = $true
                    Set-LaunchLookupError $Launch 'tree process lookup' $_.Exception.Message
                }
                foreach ($row in $children) {
                    $childId = [int]$row.ProcessId
                    if ($Launch.Tree.ContainsKey($childId) -or $Launch.Adopted.ContainsKey($childId)) { continue }
                    $parent = $Launch.Tree[[int]$row.ParentProcessId]
                    if (-not $parent) {
                        if ($row.Name -ne 'SkyrimSE.exe' -or -not $Launch.MO2 -or
                            -not $Launch.Tree.ContainsKey($Launch.MO2.Id) -or -not (Test-UsvfsGame $Launch.MO2 $row)) { continue }
                        $parent = $Launch.MO2
                    }
                    if (-not $row.CreationDate) { continue }
                    $child = Open-LaunchProcess $childId $row.CreationDate $row.Name
                    if (-not $child) { continue }
                    $related = $false
                    try {
                        $born = $child.StartTime
                        $related = $born -ge $parent.StartTime -and (-not $parent.HasExited -or $parent.ExitTime -ge $born)
                    } catch [InvalidOperationException] { } catch [ComponentModel.Win32Exception] { }
                    if (-not $related) { $child.Dispose(); continue }
                    $Launch.Tree[$childId] = $child
                    $Launch.ProcessRows[$childId] = $row
                    if ($row.Name -eq 'ModOrganizer.exe' -and $row.ExecutablePath -eq $mo2) {
                        $Launch.OwnedOrganizers[$childId] = $child
                        if (-not $Launch.CmdGone -or -not $Launch.MO2 -or $Launch.MO2.HasExited) { $Launch.MO2 = $child }
                    }
                    if ($row.Name -eq 'SkyrimSE.exe' -and (-not $Launch.CmdGone -or -not $Launch.Game -or $Launch.Game.HasExited)) {
                        $Launch.Game = $child
                    }
                }
            }
            if ($Launch.Cmd -and $Launch.Cmd.HasExited) { $Launch.CmdGone = $true }
            if (-not $Launch.CmdGone -and $Launch.Game -and $Launch.MO2) { return }
            if ($Launch.CmdGone) {
                if (-not $observedExit) {
                    $observedExit = $true
                    Write-LaunchExitDiagnostics $Launch '== Launch command exited during identification (first observation)'
                }
                if ($Launch.Game -and -not $Launch.Game.HasExited -and $Launch.Tree.ContainsKey($Launch.Game.Id)) { return }
                $candidates = $null
                try {
                    $candidates = Update-LaunchOwnership $Launch -Identify
                    Set-LaunchLookupError $Launch 'candidate lookup' ''
                } catch { Set-LaunchLookupError $Launch 'candidate lookup' $_.Exception.Message }
                if ($candidates) {
                    if (-not $Launch.MO2 -or $Launch.MO2.HasExited) {
                        $liveMo2 = $Launch.OwnedOrganizers.Values | Where-Object { -not $_.HasExited } | Select-Object -First 1
                        if ($liveMo2) { $Launch.MO2 = $liveMo2 }
                    }
                    if ($candidates.TokenGame -and -not $candidates.TokenGame.HasExited) {
                        if (-not $Launch.Game -or $Launch.Game.HasExited) { $Launch.Game = $candidates.TokenGame }
                        $organizer = if ($Launch.MO2 -and -not $Launch.MO2.HasExited) { "MO2 PID $($Launch.MO2.Id)" } else { 'no live MO2' }
                        $warning = "The launch command exited or could not be pinned; adopted Skyrim PID $($Launch.Game.Id) using the launch token ($organizer)."
                        $Warnings.Add($warning)
                        try {
                            "warning=$warning" | Add-Content -LiteralPath $Launch.Summary
                            $Launch.WrittenWarning = $warning
                        } catch { }
                        return
                    }
                    if ($candidates.Unreadable -and -not $reportedUnreadable) {
                        try { 'diagnostic_error=one or more candidate launch tokens were unavailable; retrying' | Add-Content -LiteralPath $Launch.Summary } catch { }
                    }
                    $reportedUnreadable = $candidates.Unreadable
                }
                $treeMo2 = $Launch.OwnedOrganizers.Values | Where-Object {
                    $Launch.Tree.ContainsKey($_.Id) -and -not $_.HasExited -and
                    $Launch.ProcessRows[$_.Id].CreationDate.ToUniversalTime() -ge $earliestStart
                } | Select-Object -First 1
                if (-not $candidates -or $treeMo2 -or $candidates.RecentOwned) {
                    $emptySince = $null
                } elseif (-not $emptySince) {
                    $emptySince = [datetime]::UtcNow
                } elseif ([datetime]::UtcNow -ge $emptySince + $launchExitGrace) {
                    throw 'The launch command exited before the game was identified, and no launch candidates appeared during the grace period.'
                }
            }
            Start-Sleep -Milliseconds 100
        }
        if (-not $observedExit) { Write-LaunchExitDiagnostics $Launch '== Identification timed out' }
        throw 'Timed out identifying Skyrim in the process tree of this MO2 launch.'
    } finally {
        foreach ($source in @($Launch.LookupErrors.Keys)) { Set-LaunchLookupError $Launch $source '' }
        if ($observedExit) { Write-LaunchExitDiagnostics $Launch '== End of identification' }
    }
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

function Close-LaunchWindow($Process, $Run, [switch]$Game, [switch]$Dump, [switch]$NoDump,
    [string]$DumpFolder = $Run, [scriptblock]$BeforeKill, $Warnings) {
    if (-not $Process -or $Process.HasExited) { return }
    $dumpScript = Join-Path $PSScriptRoot 'write-game-dump.ps1'
    $writeDump = {
        try {
            $null = [IO.Directory]::CreateDirectory($DumpFolder)
            & $dumpScript -ProcessId $Process.Id -Folder $DumpFolder | Add-Content -LiteralPath (Join-Path $Run 'summary.txt')
        }
        catch {
            try { "Dump failed: $($_.Exception.Message)" | Add-Content -LiteralPath (Join-Path $Run 'summary.txt') }
            catch { }
        }
    }
    if ($Game -and $Dump) { & $writeDump }
    if ($Process.HasExited) { return }
    $Process.Refresh()
    $null = $Process.CloseMainWindow()
    if (-not $Process.WaitForExit(25000)) {
        if ($Game -and -not $Dump -and -not $NoDump) { & $writeDump }
        if (-not $Process.HasExited -and $BeforeKill -and -not (& $BeforeKill)) {
            $message = "Preserved MO2 PID $($Process.Id) before Kill after rechecking its clients."
            if ($null -eq $Warnings) { Write-Warning $message }
            elseif (-not $Warnings.Contains($message)) { $Warnings.Add($message) }
            return 'KillDeferred'
        }
        if (-not $Process.HasExited) { $Process.Kill() }
        if (-not $Process.WaitForExit(5000)) { throw "Could not close owned process $($Process.Id)." }
    }
}

function Update-LaunchCleanup($Launch, $Run, $Cleanup, $Warnings) {
    # Re-scan after a close or Kill. The next decision must include children that appeared
    # while a loader or game was stopping, and exclude clients that have already exited.
    do {
        $acted = $false
        $Cleanup.UnownedGame = $false
        $Cleanup.UnownedLoader = $false
        $Cleanup.PreserveMo2 = $false
        if ($Launch.Started) {
            try {
                $snapshot = Update-LaunchOwnership $Launch
                $Cleanup.UnownedGame = $snapshot.UnownedGame
                $Cleanup.UnownedLoader = $snapshot.UnownedLoader
                $Cleanup.PreserveMo2 = $snapshot.UnownedGame -or $snapshot.UnownedLoader
            } catch {
                $Cleanup.PreserveMo2 = $true
                $message = "Could not check for unowned Skyrim or SKSE: $($_.Exception.Message)"
                if (-not $Warnings.Contains($message)) { $Warnings.Add($message) }
            }
        }

        $games = [ordered]@{}
        if ($Launch.Game) { $games[[string]$Launch.Game.Id] = $Launch.Game }
        foreach ($id in $Launch.ProcessRows.Keys) {
            $process = $Launch.Tree[$id] ?? $Launch.Adopted[$id]
            $name = $Launch.ProcessRows[$id].Name
            if ($name -eq 'SkyrimSE.exe') { $games[[string]$id] = $process }
            if ($name -ne 'skse64_loader.exe' -or $process.HasExited) { continue }
            if ($Cleanup.AttemptedLoaders.Add($id)) {
                $acted = $true
                try {
                    $process.Kill()
                    if (-not $process.WaitForExit(5000)) { throw "Owned SKSE loader PID $id could not be stopped." }
                } catch { $Warnings.Add($_.Exception.Message) }
            }
            if (-not $process.HasExited) { $Cleanup.PreserveMo2 = $true }
        }

        $Cleanup.LiveGames = @()
        foreach ($game in $games.Values) {
            if ($game.HasExited) { continue }
            $id = [int]$game.Id
            $attempts = [int]$Cleanup.GameAttempts[$id]
            if ($attempts -lt $maxGameCloseAttempts) {
                $Cleanup.GameAttempts[$id] = $attempts + 1
                $acted = $true
                # The first close keeps the original rule: dump at once after a failure, otherwise
                # only if Skyrim does not exit. A later close of the same game never dumps again.
                $firstClose = $Cleanup.DumpAttempts.Add($id)
                $dump = $Cleanup.Failed -and $firstClose
                $folder = if ($id -eq $Cleanup.MeasuredGameId) { $Run } else { Join-Path $Run "dump-$id" }
                try {
                    Close-LaunchWindow $game $Run -Game -Dump:$dump -NoDump:(-not $firstClose) -DumpFolder $folder
                } catch { $Warnings.Add($_.Exception.Message) }
            }
            if (-not $game.HasExited) {
                $Cleanup.LiveGames += $id
                $Cleanup.PreserveMo2 = $true
            }
        }
    } while ($Launch.Started -and $acted)
}

function Close-OwnedOrganizers($Launch, $Run, $Cleanup, $Warnings) {
    while ($true) {
        Update-LaunchCleanup $Launch $Run $Cleanup $Warnings
        if ($Cleanup.PreserveMo2) { return }
        $organizer = @(
            if ($Launch.MO2) { $Launch.MO2 }
            $Launch.OwnedOrganizers.Values
        ) | Where-Object { -not $_.HasExited -and -not $Cleanup.AttemptedOrganizers.Contains($_.Id) } | Select-Object -First 1
        if (-not $organizer) { return }
        try {
            if ($organizer.WaitForExit(5000)) { continue }
            Update-LaunchCleanup $Launch $Run $Cleanup $Warnings
            if ($Cleanup.PreserveMo2) { return }
            $null = $Cleanup.AttemptedOrganizers.Add($organizer.Id)
            $outcome = Close-LaunchWindow $organizer $Run -Warnings $Warnings -BeforeKill {
                Update-LaunchCleanup $Launch $Run $Cleanup $Warnings
                return (-not $Cleanup.PreserveMo2)
            }
            if ($outcome -eq 'KillDeferred') {
                $null = $Cleanup.AttemptedOrganizers.Remove($organizer.Id)
                return
            }
        } catch {
            $null = $Cleanup.AttemptedOrganizers.Add($organizer.Id)
            $Warnings.Add($_.Exception.Message)
        }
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
    $launch = @{ Cmd=$null; MO2=$null; Game=$null; Tree=@{}; Adopted=@{}; ProcessRows=@{}; OwnedOrganizers=@{}
        LookupErrors=@{}; Summary=$summary }
    $game = $null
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
        Start-TraceGame $launch $Environment $warnings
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
        $cleanup = @{
            Failed=[bool]$problem; MeasuredGameId=$game.Id; GameAttempts=@{}; DumpAttempts=[Collections.Generic.HashSet[int]]::new()
            AttemptedOrganizers=[Collections.Generic.HashSet[int]]::new(); AttemptedLoaders=[Collections.Generic.HashSet[int]]::new()
        }
        foreach ($action in @(
            { Update-LaunchCleanup $launch $Run $cleanup $warnings },
            { if ($render -and -not $render.WaitForExit(5000)) { $render.Kill(); if (-not $render.WaitForExit(5000)) { throw 'Could not close frame poller.' } }
              if ($render -and $render.ExitCode -ne 0 -and -not $framesLost) { throw "Frame poller exit $($render.ExitCode)." } },
            { if ($launch.Started) { Close-OwnedOrganizers $launch $Run $cleanup $warnings } },
            { if ($launch.Cmd -and -not $launch.Cmd.WaitForExit(3000)) {
                  $launch.Cmd.Kill()
                  if (-not $launch.Cmd.WaitForExit(5000)) { throw 'Could not close launch command.' }
              } },
            { if ($launch.Started) {
                  Close-OwnedOrganizers $launch $Run $cleanup $warnings
                  if ($cleanup.UnownedGame) { $warnings.Add('A Skyrim that could not be tied to this launch is still running; close it.') }
                  if ($cleanup.UnownedLoader) { $warnings.Add('An SKSE loader that could not be tied to this launch is still running; close it.') }
                  foreach ($id in $cleanup.LiveGames) { $warnings.Add("Owned Skyrim PID $id could not be closed.") }
              } }
        )) {
            try { & $action } catch { $warnings.Add($_.Exception.Message) }
        }
        try { if ($started) { Save-LaunchLogs $Run $started } }
        catch { $problem = (@($problem, $_.Exception.Message) -ne $null) -join ' / ' }
        foreach ($process in $launch.Tree.Values) { $process.Dispose() }
        foreach ($process in $launch.Adopted.Values) { $process.Dispose() }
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
        if ($launch.WrittenWarning -cne $warning) { "warning=$warning" | Add-Content -LiteralPath $summary }
        Write-Host "  WARNING $warning"
    }
    if ($problem) {
        @('status=failed', $problem) | Add-Content -LiteralPath $summary
        throw $problem
    }
    'status=complete' | Add-Content -LiteralPath $summary
}

function Invoke-CatchupRuns {
    if (-not (Test-Prerequisites)) { exit 1 }
    $hash = (Get-FileHash -LiteralPath $DllPath -Algorithm SHA256).Hash
    $environment = [ordered]@{
        APB_TEST_SAVE=(Get-TestSave); APB_STRESS='0'; APB_GAMEPLAY_TRACE=$TraceMode; APB_CATCHUP_MODE=$CatchUpMode
        APB_CATCHUP_TARGET=$Target; APB_CATCHUP_ENGAGE=$EngageBelow; APB_CATCHUP_SKIP=[int](-not $NoSkip)
        APB_CATCHUP_DIRECT=1; APB_EQUIP_SINGLE=[int]$SingleChange.IsPresent
        APB_CATCHUP_ON=''; APB_QUEST_PROBE=''; APB_SOAK_JB1=''; APB_SURVEY_SAVES=''
    }
    $sharedLockId = $null
    if ([IO.File]::Exists($lockHelper)) {
        $purpose = "TraceMode=$TraceMode Limits=$($frameLimits -join ',') Repeat=$Repeat"
        $sharedLockId = (Invoke-SharedLock acquire @('-Owner', $lockOwner, '-Purpose', $purpose,
            '-Profile', $profile, '-LeaseMinutes', $lockLeaseMinutes)).lock.id
    } else {
        Write-Warning "MO2 shared lock helper missing at '$lockHelper'. Running without the shared lock."
    }
    try { Backup-Settings $sharedLockId } catch {
        if ($sharedLockId) {
            try { Release-SharedLock $sharedLockId } catch {
                Write-Warning "Could not release MO2 shared lock '$sharedLockId' after backup failure. $($_.Exception.Message)"
            }
        }
        throw
    }
    $restoreProblem = $null
    $releaseProblem = $null
    $failed = @()
    try {
        if ($sharedLockId) {
            $tweaksBackup = Join-Path $backup 'PapyrusTweaks.ini'
            if ([IO.File]::Exists((Join-Path $backup 'PapyrusTweaks.absent'))) {
                $tweaksBackup = Join-Path $backup 'PapyrusTweaks.absent'
            }
            foreach ($path in $limiter,$tweaks,$moIni) {
                $saved = if ($path -eq $tweaks) { $tweaksBackup } else { Join-Path $backup ([IO.Path]::GetFileName($path)) }
                $null = Invoke-SharedLock add-change @('-Id', $sharedLockId, '-Path', $path, '-Backup', $saved)
            }
        }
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
                if ($sharedLockId) {
                    $null = Invoke-SharedLock renew @('-Id', $sharedLockId, '-LeaseMinutes', $lockLeaseMinutes)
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
        if ($sharedLockId) {
            try {
                $null = Invoke-SharedLock renew @('-Id', $sharedLockId, '-LeaseMinutes', $lockLeaseMinutes)
            } catch {
                Write-Warning "Could not renew MO2 shared lock '$sharedLockId' before restoring settings. $($_.Exception.Message)"
            }
        }
        try { Restore-Settings 10 } catch {
            $restoreProblem = $_.Exception.Message
            Write-Host "Settings still pending in '$backup'. Close Skyrim and MO2 and repeat this command with -Recover. $restoreProblem"
            if ($sharedLockId) { Write-Host "MO2 shared lock '$sharedLockId' remains." }
        }
        if ($sharedLockId -and -not $restoreProblem) {
            try { Release-SharedLock $sharedLockId -Restored } catch {
                $releaseProblem = $_.Exception.Message
                Write-Host "Could not release MO2 shared lock '$sharedLockId'. Close Skyrim and MO2 and repeat this command with -Recover. $releaseProblem"
            }
        }
    }
    $report = @(& python -X utf8 -B (Join-Path $PSScriptRoot 'summarize_catchup_runs.py') $captureRoot 2>&1)
    $summaryCode = $LASTEXITCODE
    if ($failed.Count) { $report += "Failed launches ($($failed.Count)):"; $report += $failed }
    if ($restoreProblem) { $report += "Restore failed: $restoreProblem" }
    if ($releaseProblem) { $report += "MO2 shared lock release failed: $releaseProblem" }
    $report | Tee-Object -LiteralPath (Join-Path $captureRoot 'summary.txt')
    if ($failed.Count -or $restoreProblem -or $releaseProblem) { exit 1 }
    exit $summaryCode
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
    if ($Recover) {
        if ([IO.File]::Exists($lockIdFile)) {
            $sharedLockId = [IO.File]::ReadAllText($lockIdFile)
            # After a successful restore, the id also allows retrying a failed release.
            if ([IO.File]::Exists($pending)) { Restore-Settings }
            Release-SharedLock $sharedLockId -Restored -AllowMissingLock
        } else {
            Restore-Settings
        }
        exit 0
    }
    Invoke-CatchupRuns
} finally {
    if ($acquired) { $mutex.ReleaseMutex() }
    $mutex.Dispose()
}
