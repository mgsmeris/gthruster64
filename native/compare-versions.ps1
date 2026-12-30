# Plays the scripted scene of "gthruster64 stress" with two packaged versions of gThruster64 in turn and puts their frame times side by side.
#
#   compare-versions.ps1 -Old 0.2.84 -New 0.2.86 -Check    says whether everything needed is there; starts and changes nothing
#   compare-versions.ps1 -Old 0.2.84 -New 0.2.86           four passes in the order old, new, new, old: about 12 minutes
#
# The packages are release\gthruster64-<version>.zip. Each pass installs its version, and the game plays in single player: no server is
# joined. The first pass that fails ends the series. Whatever happens, the new version and the player's options are put back.
# -Tool names another program in place of gthruster64.exe, to try this script without the game.
param([Parameter(Mandatory)][string]$Old, [Parameter(Mandatory)][string]$New, [string]$Map = 'rp_paralake_city_v6',
      [string]$Game = 'C:\Program Files (x86)\Steam\steamapps\common\GarrysMod', [string]$Tool, [switch]$Check)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$work = Join-Path $PSScriptRoot 'obj\compare'
$installed = Join-Path $Game 'gthruster64'
$options = Join-Path $installed 'gthruster-options.txt'

function Test-GameRunning { [bool](Get-Process gmod_win64, gmod, hl2 -ErrorAction SilentlyContinue) }

function Get-Package([string]$Version) {
    $folder = Join-Path $work $Version
    if (-not (Test-Path "$folder\gthruster64\version.txt")) { Expand-Archive (Join-Path $root "release\gthruster64-$Version.zip") $folder -Force }
    if ((Get-Content "$folder\gthruster64\version.txt" -TotalCount 1).Trim() -ne $Version) { throw "the package of $Version holds another version" }
    "$folder\gthruster64"
}

function Install-Package([string]$Version) {
    if (Test-GameRunning) { throw 'the game is running' }
    $p = Start-Process (Join-Path (Get-Package $Version) 'gthruster64-launcher.exe') -ArgumentList '--install-to', "`"$Game`"" -Wait -PassThru
    $now = (Get-Content "$installed\version.txt" -TotalCount 1).Trim()
    if ($p.ExitCode -ne 0 -or $now -ne $Version) { throw "installing $Version failed (exit code $($p.ExitCode), $now is installed)" }
    Copy-Item "$work\options.txt" $options -Force
}

$missing = @()
foreach ($v in $Old, $New) { if (-not (Test-Path (Join-Path $root "release\gthruster64-$v.zip"))) { $missing += "release\gthruster64-$v.zip" } }
if (-not (Test-Path $options)) { $missing += $options }
if (-not (Get-Process steam -ErrorAction SilentlyContinue)) { $missing += 'Steam is not running' }
if (Test-GameRunning) { $missing += 'the game is running' }
if ($missing) { "not ready: $($missing -join '; ')"; exit 1 }
New-Item -ItemType Directory -Force $work | Out-Null
foreach ($v in $Old, $New) { Get-Package $v | Out-Null }
if (-not $Tool) {
    # away from a launcher: its captures go to obj\compare\captures then
    New-Item -ItemType Directory -Force "$work\tool" | Out-Null
    Copy-Item (Join-Path (Get-Package $New) 'gthruster64.exe') "$work\tool" -Force
    $Tool = "$work\tool\gthruster64.exe"
}
if ($Check) { "ready: $Old against $New on $Map"; exit 0 }

$series = "compare-$(Get-Date -Format yyyyMMdd-HHmmss)"
$results = Join-Path $work $series
New-Item -ItemType Directory $results | Out-Null
Copy-Item $options "$work\options.txt" -Force
$failed = $false
try {
    $pass = 0
    foreach ($v in $Old, $New, $New, $Old) {
        $pass++
        Install-Package $v
        $started = Get-Date
        "pass $pass of 4: $v"
        & $Tool stress --game $Game --map $Map --modes addon --passes 1 --no-warmup --no-open --name "$series-$pass"
        if ($LASTEXITCODE -ne 0) { throw "pass $pass ($v) did not finish" }
        $json = Get-ChildItem "$work\captures\$series-$pass" -Filter 'result_*.json' -ErrorAction SilentlyContinue | Select-Object -First 1
        if (-not $json) { throw "pass $pass ($v) left no result" }
        Copy-Item $json.FullName "$results\$pass-$v.json"
        $session = Get-ChildItem "$installed\sessions" -Filter *.g64s -ErrorAction SilentlyContinue | Where-Object LastWriteTime -gt $started | Sort-Object LastWriteTime | Select-Object -Last 1
        if ($session) { Copy-Item $session.FullName "$results\$pass-$v.g64s" }
    }
}
catch { "stopped: $($_.Exception.Message)"; $failed = $true }
finally {
    if (Test-GameRunning) { "the game still runs: $New and the options are not put back" } else { Install-Package $New; "$New and the options are put back" }
}

# Per scene, the median of a version's passes.
function Get-Median([double[]]$Values) { $s = @($Values | Sort-Object); if ($s.Count % 2) { $s[($s.Count - 1) / 2] } else { ($s[$s.Count / 2 - 1] + $s[$s.Count / 2]) / 2 } }
function Get-Rows([string]$File) {
    $r = Get-Content $File -Raw | ConvertFrom-Json
    if ($r.focusLostFrames -gt 0) { Write-Warning "$(Split-Path $File -Leaf): the window was not in front for $($r.focusLostFrames) frames, which the game slows down: its slow frames prove nothing" }
    $scenes = @(@{ label = 'All scenes'; index = 0 }) + @(for ($i = 0; $i -lt $r.phases.Count; $i++) { @{ label = $r.phases[$i].label; index = $i + 1 } })
    foreach ($scene in $scenes) {
        $ms = [double[]]@(foreach ($f in $r.frames) { if (-not $scene.index -or $f[2] -eq $scene.index) { $f[1] } })
        if (-not $ms.Count) { continue }
        [Array]::Sort($ms)
        [pscustomobject]@{ Scene = $scene.label; Avg = ($ms | Measure-Object -Average).Average; P95 = $ms[[int](0.95 * ($ms.Count - 1))]; P99 = $ms[[int](0.99 * ($ms.Count - 1))]
            Over33 = @($ms | Where-Object { $_ -gt 33 }).Count; Over100 = @($ms | Where-Object { $_ -gt 100 }).Count }
    }
}
$rows = foreach ($f in Get-ChildItem $results -Filter *.json) { $v = $f.BaseName.Substring(2); Get-Rows $f.FullName | Select-Object *, @{ n = 'Version'; e = { $v } } }
if ($rows) {
    $table = foreach ($scene in $rows.Scene | Select-Object -Unique) {
        foreach ($v in $Old, $New) {
            $mine = @($rows | Where-Object { $_.Scene -eq $scene -and $_.Version -eq $v })
            if (-not $mine) { continue }
            [pscustomobject]@{ Scene = $scene; Version = $v; Passes = $mine.Count; 'Average ms' = '{0:0.00}' -f (Get-Median $mine.Avg); 'p95 ms' = '{0:0.00}' -f (Get-Median $mine.P95)
                'p99 ms' = '{0:0.00}' -f (Get-Median $mine.P99); 'Over 33 ms' = Get-Median $mine.Over33; 'Over 100 ms' = Get-Median $mine.Over100
                'Average of each pass' = ($mine | ForEach-Object { '{0:0.00}' -f $_.Avg }) -join ', ' }
        }
    }
    $table | Format-Table -AutoSize | Out-String -Width 200 | Tee-Object "$results\summary.txt"
}
"results: $results"
if ($failed) { exit 2 }
