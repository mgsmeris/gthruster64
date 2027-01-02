# Exit code 0 when every output named was built from the inputs as they are now. Otherwise exit code 1, and the start of
# the build that has to follow is noted beside each output (<output>.stamp). An output counts only when it is not older
# than its stamp and no input is newer than the stamp: a source saved while the compiler runs, or a build that failed
# and left the old file, is seen by the next check.
# Inputs: the sources, headers and build scripts under native (obj excluded), the game build list
# (obj\tested_builds.inc), the LuaJIT library and the folders of the SDKs that the builds read.
# Coarse on purpose: any change rebuilds every output that is checked, which /MP keeps short; an unchanged tree builds
# nothing. Paths are relative to the native folder. Name the DLL or exe, not an import library: the linker leaves
# an import library alone when the exports did not change, so it stays older than the sources.
#   -Tests               the outputs are test programs: the files of the tests are inputs too
#   -BuildStart <file>   check only, against this one file, written when the build of all the outputs began
[CmdletBinding(PositionalBinding = $false)]
param([switch]$Tests, [string]$BuildStart, [Parameter(ValueFromRemainingArguments)][string[]]$Outputs)
$ErrorActionPreference = 'Stop'
if (-not $Outputs) { throw 'uptodate.ps1: no output named' }
$root = $PSScriptRoot

function Exit-Stale {
    if (-not $BuildStart) { foreach ($o in $Outputs) { [IO.File]::WriteAllText((Join-Path $root "$o.stamp"), '') } }
    exit 1
}

if ($env:G64_REBUILD) { Exit-Stale }
$begun = [DateTime]::MaxValue
foreach ($o in $Outputs) {
    $output = Join-Path $root $o
    $stamp = if ($BuildStart) { Join-Path $root $BuildStart } else { "$output.stamp" }
    if (-not [IO.File]::Exists($output) -or -not [IO.File]::Exists($stamp)) { Exit-Stale }
    $time = [IO.File]::GetLastWriteTimeUtc($stamp)
    if ([IO.File]::GetLastWriteTimeUtc($output) -lt $time) { Exit-Stale }
    if ($time -lt $begun) { $begun = $time }
}

foreach ($extra in 'obj\tested_builds.inc', 'obj\luajit\src\lua51.lib') {
    $file = Join-Path $root $extra
    if ([IO.File]::Exists($file) -and [IO.File]::GetLastWriteTimeUtc($file) -gt $begun) { Exit-Stale }
}

$obj = Join-Path $root 'obj'
$extensions = '.cpp', '.c', '.h', '.hpp', '.inl', '.inc', '.asm', '.def', '.cmd', '.ps1', '.hlsl', '.hlsli'
# These scripts run after a build and do not change what it makes.
$notBuilding = 'package.cmd', 'run-tests.cmd', 'run-tests.ps1', 'check-build.ps1', 'check-game.ps1', 'next-version.ps1', 'gen-dependencies.ps1'
# The files of the tests (drawtest.cpp, bare_shaders_test.h, fstest_addon.inc, test_files.h): no shipped file includes one.
$testFile = 'test(s|_\w+)?\.(cpp|h|inc)$'
if (-not $Tests) { $notBuilding += 'build-tests.cmd' }
$folders = [Collections.Generic.Stack[IO.DirectoryInfo]]::new()
$folders.Push([IO.DirectoryInfo]$root)
foreach ($sdk in 'sdk2013\mp\src\public', 'sdk2013\mp\src\tier1', 'sdk2013\mp\src\common', 'sdk2013\mp\src\materialsystem',
                 'sdk2013\mp\src\utils\lzma\C', 'third_party\nvidia-dlss\include', 'third_party\amd-fsr\api\include',
                 'third_party\amd-fsr\upscalers\include', 'third_party\amd-fsr\framegeneration\include') {
    $folder = Join-Path (Split-Path $root) $sdk
    if ([IO.Directory]::Exists($folder)) { $folders.Push([IO.DirectoryInfo]$folder) }
}
while ($folders.Count) {
    $folder = $folders.Pop()
    foreach ($d in $folder.EnumerateDirectories()) {
        if ($d.FullName -ne $obj -and -not ($d.Attributes -band [IO.FileAttributes]::ReparsePoint)) { $folders.Push($d) }
    }
    foreach ($f in $folder.EnumerateFiles()) {
        if ($f.LastWriteTimeUtc -le $begun -or $extensions -notcontains $f.Extension -or $notBuilding -contains $f.Name) { continue }
        if ($Tests -or $f.Name -notmatch $testFile) { Exit-Stale }
    }
}
exit 0
