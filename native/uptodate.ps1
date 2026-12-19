# Exit code 0 when every output named exists and is newer than every input of the native tree: the sources, headers
# and build scripts under native (obj excluded), the game build list (obj\tested_builds.inc) and the LuaJIT library.
# Coarse on purpose: any change rebuilds every output that is checked, which /MP keeps short; an unchanged tree builds
# nothing. Paths are relative to the native folder. Name the DLL or exe, not an import library: the linker leaves
# an import library alone when the exports did not change, so it stays older than the sources.
param([Parameter(Mandatory, ValueFromRemainingArguments)][string[]]$Outputs)
$root = $PSScriptRoot
$oldest = [DateTime]::MaxValue
foreach ($o in $Outputs) {
    $p = Join-Path $root $o
    if (-not [IO.File]::Exists($p)) { exit 1 }
    $t = [IO.File]::GetLastWriteTimeUtc($p)
    if ($t -lt $oldest) { $oldest = $t }
}
$obj = Join-Path $root 'obj'
$extensions = @('.cpp', '.c', '.h', '.hpp', '.inc', '.asm', '.def', '.cmd', '.ps1', '.hlsl', '.hlsli')
$stack = [Collections.Generic.Stack[string]]::new()
$stack.Push($root)
while ($stack.Count) {
    $dir = $stack.Pop()
    foreach ($d in [IO.Directory]::EnumerateDirectories($dir)) {
        if ($d -ne $obj -and -not ([IO.File]::GetAttributes($d) -band [IO.FileAttributes]::ReparsePoint)) { $stack.Push($d) }
    }
    foreach ($f in [IO.Directory]::EnumerateFiles($dir)) {
        if ($extensions -contains [IO.Path]::GetExtension($f).ToLowerInvariant() -and [IO.File]::GetLastWriteTimeUtc($f) -gt $oldest) { exit 1 }
    }
}
foreach ($extra in 'obj\tested_builds.inc', 'obj\luajit\src\lua51.lib') {
    $p = Join-Path $root $extra
    if ([IO.File]::Exists($p) -and [IO.File]::GetLastWriteTimeUtc($p) -gt $oldest) { exit 1 }
}
exit 0
