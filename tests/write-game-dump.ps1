param(
    [Parameter(Mandatory)][int]$ProcessId,
    # Folder the dump files go to. Existing files are never overwritten.
    [Parameter(Mandatory)][string]$Folder,
    # Also writes the whole memory of the process (as large as the process; Skyrim with this mod list
    # is several GB). Without it only the small dump is written.
    [switch]$Full
)
# Writes minidumps of a running process for a run that failed, before the run script closes the game:
#   stacks.dmp  every thread's registers and stack, the module list, and memory the stacks point at.
#               Enough to unwind each thread with tests/hang_stacks.py.
#   full.dmp    with -Full: all memory, handles and thread times, to read lock owners and queues.
# dbghelp suspends the target's threads while it writes, so the two dumps are two moments; for a
# process that hangs they show the same state. Each line of output says what was written or why not.
$ErrorActionPreference = 'Stop'
if (-not ('Apb.GameDump' -as [type])) {
    Add-Type -Namespace Apb -Name GameDump -MemberDefinition @'
[DllImport("dbghelp.dll", SetLastError = true)]
public static extern bool MiniDumpWriteDump(IntPtr process, uint processId, Microsoft.Win32.SafeHandles.SafeFileHandle file,
    uint dumpType, IntPtr exception, IntPtr userStream, IntPtr callback);
'@
}
$process = Get-Process -Id $ProcessId
$null = New-Item -ItemType Directory -Path $Folder -Force

# MINIDUMP_TYPE: WithFullMemory 0x2, WithHandleData 0x4, WithUnloadedModules 0x20,
# WithIndirectlyReferencedMemory 0x40, WithFullMemoryInfo 0x800, WithThreadInfo 0x1000.
$kinds = [ordered]@{ 'stacks.dmp' = 0x1060 }
if ($Full) { $kinds['full.dmp'] = 0x1826 }
foreach ($kind in $kinds.GetEnumerator()) {
    $path = Join-Path $Folder $kind.Key
    $watch = [System.Diagnostics.Stopwatch]::StartNew()
    $created = $false
    try {
        $stream = [System.IO.File]::Open($path, 'CreateNew', 'ReadWrite', 'None')
        $created = $true
        try {
            if (-not [Apb.GameDump]::MiniDumpWriteDump($process.Handle, [uint32]$process.Id, $stream.SafeFileHandle, [uint32]$kind.Value,
                    [IntPtr]::Zero, [IntPtr]::Zero, [IntPtr]::Zero)) {
                throw ('MiniDumpWriteDump error 0x{0:X8}' -f [System.Runtime.InteropServices.Marshal]::GetLastWin32Error())
            }
        } finally {
            $stream.Dispose()
        }
        'dump: {0} written, {1:n1} MB in {2:n1} s' -f $kind.Key, ((Get-Item -LiteralPath $path).Length / 1MB), $watch.Elapsed.TotalSeconds
    } catch {
        # A dump that could not be written must not stop the run script from closing the game and
        # putting the profile back; a partial file would read as evidence, so it is removed.
        "dump: $($kind.Key) NOT written: $($_.Exception.Message)"
        if ($created) { Remove-Item -LiteralPath $path -ErrorAction SilentlyContinue }
    }
}
