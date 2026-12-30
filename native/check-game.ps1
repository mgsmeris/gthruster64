# check-game.ps1 <tested-builds.txt of the package>: stops (exit code 1 and one line) when the package would name another
# game build as tested than it should.
#  - The DLLs carry the hashes of the game they were built next to (obj\tested_builds.inc); the package's list, which the
#    launcher reads, must name the same game.
#  - The game must be the one of the last package (tested-builds\tested-builds.txt, tracked). After a game update that is
#    allowed only with -NewGame: the tests and the game itself have to be tried on it first.
param([Parameter(Mandatory)][string]$List, [switch]$NewGame)
$ErrorActionPreference = 'Stop'

function Read-Hashes([string]$file) {
    $hashes = @{}
    foreach ($line in Get-Content -LiteralPath $file) {
        if ($line -match '^\s*"?([0-9a-f]{64}) ([^"]+?)(\\n")?\s*$') { $hashes[$Matches[2].Replace('\\', '\')] = $Matches[1] }
    }
    if (-not $hashes.Count) { throw "$file names no game file" }
    $hashes
}

$package = Read-Hashes $List
$embedded = Read-Hashes (Join-Path $PSScriptRoot 'obj\tested_builds.inc')
$tracked = Read-Hashes (Join-Path $PSScriptRoot 'tested-builds\tested-builds.txt')

$other = $embedded.Keys | Where-Object { $package[$_] -ne $embedded[$_] } | Sort-Object
if ($other) {
    Write-Host "the DLLs were built for another game build than the package names ($($other -join ', ')). Run build.cmd, build-tests.cmd and run-tests.cmd again; without the game here, package once next to the game and commit both lists in native\tested-builds"
    exit 1
}
$changed = $tracked.Keys | Where-Object { $package[$_] -ne $tracked[$_] } | Sort-Object
if ($changed -and -not $NewGame) {
    Write-Host "Garry's Mod changed since the last package ($($changed -join ', ')). When the tests passed and the game was tried with it: package.cmd newgame"
    exit 1
}
exit 0
