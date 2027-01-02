# Stops (exit code 1 and one line) when a file that a release ships from obj is missing or was not built from the
# sources as they are, for example because the last build.cmd failed half way. Used by run-tests.cmd and package.cmd.
#   -Record   also notes the files' hashes in obj\tests-passed.txt: every test passed with these files
#   -Tested   also stops when the files are not the ones noted there
[CmdletBinding(PositionalBinding = $false)]
param([switch]$Record, [switch]$Tested)
$ErrorActionPreference = 'Stop'
$env:G64_REBUILD = $null     # it orders a build; here nothing is built
$root = $PSScriptRoot
$passedFile = Join-Path $root 'obj\tests-passed.txt'

$built = 'obj\gthruster64-launcher.exe', 'obj\gthruster64-ingame.dll', 'obj\gthruster64_core.dll', 'obj\g64stream.dll', 'obj\g64render.dll',
         'obj\sa12\shaderapidx9.dll', 'obj\fs\filesystem_stdio.dll', 'obj\dc\datacache.dll', 'obj\sr\studiorender.dll', 'obj\matsystem\materialsystem.dll'
# built only where the SDK is (build-dlaa.cmd, build-fsr.cmd)
if (Test-Path -LiteralPath (Join-Path $root '..\third_party\nvidia-dlss\include\nvsdk_ngx.h')) { $built += 'obj\g64dlaa.dll' }
if (Test-Path -LiteralPath (Join-Path $root '..\third_party\amd-fsr\upscalers\include\ffx_upscale.h')) { $built += 'obj\g64fsr.dll' }
if (Test-Path -LiteralPath (Join-Path $root '..\third_party\amd-fsr\framegeneration\include\ffx_framegeneration.h')) { $built += 'obj\g64framegen.dll' }

$bad = foreach ($file in $built) {
    & (Join-Path $root 'uptodate.ps1') -BuildStart "$file.stamp" $file
    if ($LASTEXITCODE -ne 0) { $file }
}
if ($bad) {
    Write-Host "missing or not built from the present sources: $($bad -join ', '). Run build.cmd first, to its end"
    exit 1
}

if ($Record -or $Tested) {
    $hashes = foreach ($file in $built) { (Get-FileHash -Algorithm SHA256 -LiteralPath (Join-Path $root $file)).Hash + ' ' + $file }
}
if ($Record) { [IO.File]::WriteAllLines($passedFile, [string[]]$hashes) }
if ($Tested) {
    $passed = if (Test-Path -LiteralPath $passedFile) { Get-Content -LiteralPath $passedFile }
    $bad = $hashes | Where-Object { $passed -notcontains $_ } | ForEach-Object { $_.Substring($_.IndexOf(' ') + 1) }
    if ($bad) {
        Write-Host "the tests have not passed with these builds of $($bad -join ', '). Run build-tests.cmd and run-tests.cmd first"
        exit 1
    }
}
exit 0
