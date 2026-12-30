# Prints the version of the next local package: one above the highest of release-version.txt, the version tags and the
# number of the last package made in any worktree of this repository, which is kept in git's common folder. So two
# packages never carry the same version, whatever branch they are made on.
#   -Current            print the version in release-version.txt instead (package.cmd release)
#   -Record <version>   note the version of a finished package in release-version.txt and in git's common folder
param([switch]$Current, [string]$Record)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$versionFile = Join-Path $root 'release-version.txt'
$format = '^\d+\.\d+\.\d+$'

$counterFile = $null
$tags = @()
if (-not $Current -and (Test-Path -LiteralPath (Join-Path $root '.git'))) {
    $common = git -C $root rev-parse --git-common-dir
    if ($LASTEXITCODE -ne 0) { throw 'git does not find its folder' }
    if (-not [IO.Path]::IsPathRooted($common)) { $common = Join-Path $root $common }
    $counterFile = Join-Path $common 'gthruster64-version'
    $tags = @(git -C $root tag --list 'v*')
    if ($LASTEXITCODE -ne 0) { throw 'git does not list its tags' }
}

if ($Record) {
    if ($Record -notmatch $format) { throw "not a version: $Record" }
    if ($counterFile) { [IO.File]::WriteAllText($counterFile, "$Record`r`n") }
    [IO.File]::WriteAllText($versionFile, "$Record`r`n")
    exit 0
}

$own = [IO.File]::ReadAllText($versionFile).Trim()
if ($own -notmatch $format) { throw "release-version.txt must hold a version like 0.2.79, not '$own'" }
if ($Current) { $own; exit 0 }

$used = @($own) + ($tags -replace '^v', '')
if ($counterFile -and (Test-Path -LiteralPath $counterFile)) { $used += [IO.File]::ReadAllText($counterFile).Trim() }
$highest = $used | Where-Object { $_ -match $format } | ForEach-Object { [version]$_ } | Sort-Object | Select-Object -Last 1
'{0}.{1}.{2}' -f $highest.Major, $highest.Minor, ($highest.Build + 1)
exit 0
