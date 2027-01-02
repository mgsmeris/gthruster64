# The test run behind run-tests.cmd. Every test is a program with an exit code. A test that leaves out the comparison it
# is for, because the game or a device is missing, says so in a line that $skipLine matches, and counts as SKIPPED.
# A test that ends with $leftOutExitCode left such a comparison out although nothing said that the game may be missing,
# and has failed: the nogame run passes --no-game to such a test.
param([Parameter(ValueFromRemainingArguments)][string[]]$Names)
$ErrorActionPreference = 'Stop'
$timeLimitMinutes = 20
$linesOfFailure = 30
$leftOutExitCode = 3
$skipLine = '^\s*skip\s|SKIPPED|[a-z:,] skipped$|not compared$|is not exercised$|adapter: not available$'
# one check among many in its test: named beside the PASS
$smallSkip = 'pack cache: SKIPPED|image resize: SKIPPED|^\s+SKIPPED: |SKIPPED  lua_pcall|one part SKIPPED|no model with|is not exercised$'
$checkLine = '^\s*(PASS|ok)\b'

$gameFolder = 'C:\Program Files (x86)\Steam\steamapps\common\GarrysMod'      # the tests look for the game here
$gameBin = Join-Path $gameFolder 'bin\win64'
$obj = Join-Path $PSScriptRoot 'obj'
$logs = Join-Path $obj 'test-logs'
$work = Join-Path $obj 'test-work'
$selftestModule = Join-Path $obj 'selftest-module'
Set-Location -LiteralPath $PSScriptRoot

# -NoGame: runs without the game and a graphics card. -GameDlls: the program imports the game's tier0.dll and vstdlib.dll.
# -Skip: why the test cannot run here.
function New-Test([string]$Name, [string]$Arguments, [string]$Folder = 'obj', [switch]$NoGame, [switch]$GameDlls, [string]$Skip) {
    [pscustomobject]@{ Name = $Name
                       Title = "$Name $Arguments".Replace("$PSScriptRoot\", '').Replace('"', '').Trim()
                       Program = "$Folder\$Name.exe"; Arguments = $Arguments
                       NoGame = [bool]$NoGame; GameDlls = [bool]$GameDlls; Skip = $Skip }
}

$corpus = $env:G64_SHADER_CORPUS
$noCorpus = if (-not $corpus -or -not (Test-Path -LiteralPath (Join-Path $corpus 'index.txt'))) { 'G64_SHADER_CORPUS names no folder made by shadercorpus.py' }
$noFrameGeneration = if (-not (Test-Path -LiteralPath "$PSScriptRoot\..\third_party\amd-fsr\framegeneration\include\ffx_framegeneration.h")) { "AMD's frame generation is not in third_party" }

$noGameRun = "$Names" -eq 'nogame'
$fullRun = -not $Names
# the last argument of a test that ends with $leftOutExitCode when it does not find the game
$gameMayBeMissing = if ($noGameRun) { ' --no-game' }

$tests = @(
    New-Test launchertest -NoGame
    New-Test redirecttest -NoGame
    New-Test coretest "`"$obj\gthruster64_core.dll`"" -NoGame
    New-Test telemetrytest "`"$obj\gthruster64-ingame.dll`"$gameMayBeMissing" -NoGame
    New-Test profilertest -NoGame
    New-Test memstattest -NoGame
    New-Test sessiontest "`"$work\sessiontest`"" -NoGame
    New-Test luasessiontest "`"$work\luasessiontest`"" -NoGame
    New-Test conformselftest -NoGame
    New-Test msconform -Folder 'obj\ms' -NoGame
    New-Test streamtest -NoGame
    New-Test queuetest -NoGame
    # these judge times and need no game, but a quiet computer
    New-Test costtest "`"$work\costtest`""
    New-Test luacosttest
    New-Test gcsteptest
    New-Test selftest "`"$selftestModule`""
    New-Test vmdiff
    New-Test gcassert
    New-Test jitcov
    New-Test luaccalltest
    New-Test luaccalltest 'newvm'
    New-Test entsfindtest
    New-Test entsfindtest 'newvm'
    New-Test weaponfieldstest
    New-Test weaponfieldstest 'newvm'
    New-Test allocbench "`"$gameBin`""
    New-Test loadtest
    New-Test engineframetest
    New-Test posebufferstest
    New-Test packetstest
    New-Test packetreadertest "`"$obj\gthruster64_core.dll`""
    New-Test sqlfilestest
    New-Test entitywalktest
    New-Test predictioncopytest
    New-Test sequencetest
    New-Test lightmarkstest
    New-Test lightblockstest
    New-Test lightmapteamtest
    New-Test lightcachetest
    New-Test depthfilltest
    New-Test treewalkstest
    New-Test leafsystemtest
    New-Test shadowcuttest "`"$obj\gthruster64_core.dll`""
    New-Test farviewtest
    New-Test propdrawtest
    New-Test propambienttest
    New-Test proprelighttest
    New-Test voxelbitstest
    New-Test videooptionstest
    New-Test generatedframelimittest
    New-Test framegenpolicytest -NoGame
    New-Test framegenmoduletest -Skip $noFrameGeneration
    New-Test spawnmenutest
    New-Test steamprogresstest
    New-Test modelrefreshtest
    New-Test fontcachetest
    New-Test textdrawtest
    New-Test picturestest "`"$work\picturestest`""
    New-Test fstest
    New-Test dctest
    New-Test srtest
    New-Test modeltest
    New-Test asynctest
    New-Test srdrawtest
    New-Test fronttest
    New-Test triangletest
    New-Test vertextest
    New-Test eyeglinttest
    New-Test vcstest
    New-Test shadertest "`"$corpus`"" -Skip $noCorpus
    New-Test shadereq "`"$corpus`"" -Skip $noCorpus
    New-Test sa12test
    New-Test sa12dlltest
    New-Test texturetest
    New-Test lightmaptest
    New-Test matsystest
    New-Test p7test
    New-Test drawtest
    New-Test drawtest '--bare'
    New-Test materialstreamtest
    New-Test layouttest
    New-Test occluderpyramidtest
    New-Test softwareoccludertest
    foreach ($mode in 0, 1, 2) { New-Test matsystemtest $mode -GameDlls }
    foreach ($mode in 1, 2) { New-Test studiotest $mode -GameDlls }
    foreach ($arguments in '0', '1', '2', '1 studio=ours decals=1', '2 studio=ours decals=1', '2 system=game studio=ours files=game decals=1',
                           '1 studio=ours files=game shadows=1', '2 studio=ours files=game shadows=1 quality=soft,reversed map=2048', '1 studio=ours',
                           '2 studio=ours files=ours', '2 studio=ours files=game entities=60', '2 studio=ours files=game', '2 studio=game files=ours', '2 system=game files=ours') {
        New-Test moduletest $arguments -GameDlls
    }
)

function Stop-Run([string]$why) {
    Write-Host "run-tests.cmd: $why"
    exit 1
}

if ($noGameRun) { $tests = @($tests | Where-Object NoGame) }
elseif ($Names) {
    $unknown = $Names | Where-Object { $tests.Name -notcontains $_ }
    if ($unknown) { Stop-Run "no test is called $($unknown -join ', ')" }
    $tests = @($tests | Where-Object { $Names -contains $_.Name })
}
if ($fullRun) {
    Remove-Item -LiteralPath 'obj\tests-passed.txt' -ErrorAction SilentlyContinue
    if (-not (Test-Path -LiteralPath (Join-Path $gameBin 'engine.dll'))) { Stop-Run "Garry's Mod is not in $gameFolder. Without the game: run-tests.cmd nogame" }
}

# A pass says something only about the present sources. Named tests run as they are, for work on one of them.
if ($fullRun -or $noGameRun) {
    & .\check-build.ps1
    if ($LASTEXITCODE -ne 0) { exit 1 }
    $programs = @($tests.Program | Select-Object -Unique | Where-Object { Test-Path -LiteralPath $_ })
    if (-not $programs) { Stop-Run 'no test is built. Run build-tests.cmd first' }
    & .\uptodate.ps1 -Tests -BuildStart 'obj\tests.stamp' -Outputs $programs
    if ($LASTEXITCODE -ne 0) { Stop-Run 'the tests are older than the sources, or the last build-tests.cmd did not reach its end. Run build-tests.cmd first' }
}

foreach ($folder in $logs, $work) {
    if (Test-Path -LiteralPath $folder) { Remove-Item -LiteralPath $folder -Recurse -Force }
    $null = New-Item -ItemType Directory -Path $folder
}
foreach ($name in 'sessiontest', 'luasessiontest', 'costtest') { $null = New-Item -ItemType Directory -Path (Join-Path $work $name) }

# selftest loads the module from a folder that also holds the list of call sites which "gthruster64.exe gcsites" writes.
if ($tests.Name -contains 'selftest') {
    $sites = Get-Item '..\bin\Release\net10.0-windows\gthruster64-gc-sites.txt', '..\dist\gthruster64-gc-sites.txt' -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTimeUtc | Select-Object -Last 1
    if (-not $sites) { Stop-Run 'selftest needs gthruster64-gc-sites.txt. Run dotnet build -c Release, then bin\Release\net10.0-windows\gthruster64.exe gcsites' }
    $null = New-Item -ItemType Directory -Path $selftestModule -Force
    Copy-Item -LiteralPath 'obj\gthruster64-ingame.dll', 'obj\gthruster64_core.dll', $sites.FullName -Destination $selftestModule -Force
}

function Invoke-Test($test) {
    if ($test.Skip) { return [pscustomobject]@{ Result = 'SKIPPED'; Note = $test.Skip; Log = $null } }
    $program = Join-Path $PSScriptRoot $test.Program
    if (-not (Test-Path -LiteralPath $program)) { return [pscustomobject]@{ Result = 'FAIL'; Note = "$($test.Program) is not built"; Log = $null } }
    $log = Join-Path $logs (($test.Title -replace '[^\w=.,-]+', ' ').Trim() + '.log')

    # cmd.exe writes both output streams to the log in their order, and hands on the exit code
    $start = New-Object Diagnostics.ProcessStartInfo
    $start.FileName = $env:ComSpec
    $start.Arguments = '/d /s /c ""{0}" {1} >"{2}" 2>&1"' -f $program, $test.Arguments, $log
    $start.WorkingDirectory = $PSScriptRoot
    $start.UseShellExecute = $false
    if ($test.GameDlls) { $start.EnvironmentVariables['PATH'] = "$gameBin;$env:PATH" }
    $process = [Diagnostics.Process]::Start($start)
    if (-not $process.WaitForExit($timeLimitMinutes * 60000)) {
        $null = taskkill /t /f /pid $process.Id
        return [pscustomobject]@{ Result = 'FAIL'; Note = "still running after $timeLimitMinutes minutes, stopped"; Log = $log }
    }

    $lines = @(Get-Content -LiteralPath $log)
    if ($process.ExitCode -ne 0) {
        $first = $lines | Where-Object { $_ -cmatch 'FAIL|MISMATCH' } | Select-Object -First 1
        # no check failed: the test's last line names what it left out
        if (-not $first -and $process.ExitCode -eq $leftOutExitCode) { $first = $lines | Where-Object { $_.Trim() } | Select-Object -Last 1 }
        return [pscustomobject]@{ Result = 'FAIL'; Note = "exit code $($process.ExitCode)  $("$first".Trim())"; Log = $log }
    }
    $skipped = @($lines | Where-Object { $_ -cmatch $skipLine -and $_ -cnotmatch $checkLine })
    $main = @($skipped | Where-Object { $_ -cnotmatch $smallSkip })
    if ($main) { return [pscustomobject]@{ Result = 'SKIPPED'; Note = $main[0].Trim(); Log = $log } }
    [pscustomobject]@{ Result = 'PASS'; Note = "$($skipped | Select-Object -First 1)".Trim(); Log = $log }
}

$count = @{ PASS = 0; FAIL = 0; SKIPPED = 0 }
$failures = foreach ($test in $tests) {
    $begun = Get-Date
    $outcome = Invoke-Test $test
    $count[$outcome.Result]++
    Write-Host ('{0,-8}{1,-72}{2,6:0.0} s  {3}' -f $outcome.Result, $test.Title, ((Get-Date) - $begun).TotalSeconds, $outcome.Note).TrimEnd()
    if ($outcome.Result -eq 'FAIL' -and $outcome.Log) { [pscustomobject]@{ Title = $test.Title; Log = $outcome.Log } }
}
foreach ($failure in $failures) {
    Write-Host "`n--- $($failure.Title): the end of $($failure.Log)"
    Get-Content -LiteralPath $failure.Log -Tail $linesOfFailure | Write-Host
}
Write-Host "`n$($count.PASS) passed, $($count.FAIL) failed, $($count.SKIPPED) skipped"
if ($count.FAIL) { exit 1 }

if ($fullRun) {
    & .\check-build.ps1 -Record
    if ($LASTEXITCODE -ne 0) { exit 1 }
}
exit 0
