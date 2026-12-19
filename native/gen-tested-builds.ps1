# Writes obj\tested_builds.inc (tested_builds.h): the SHA-256 of the game files the replacement DLLs were built and
# tested against, as C string lines. The file is rewritten only when its text changes, so a rebuild with the same game
# build leaves it alone. A missing game file is an error: a list without it would refuse every redirect.
param([Parameter(Mandatory)][string]$GameDir, [Parameter(Mandatory)][string]$Out)
$ErrorActionPreference = 'Stop'
$files = 'bin\win64\engine.dll', 'garrysmod\bin\win64\client.dll', 'bin\win64\filesystem_stdio.dll',
         'bin\win64\materialsystem.dll', 'bin\win64\shaderapidx9.dll', 'bin\win64\studiorender.dll', 'bin\win64\datacache.dll'
$lines = foreach ($rel in $files) {
    $sha = (Get-FileHash -Algorithm SHA256 -LiteralPath (Join-Path $GameDir $rel)).Hash.ToLowerInvariant()
    '    "{0} {1}\n"' -f $sha, $rel.Replace('\', '\\')
}
$text = ($lines -join "`r`n") + "`r`n"
if (-not (Test-Path -LiteralPath $Out) -or [IO.File]::ReadAllText($Out) -ne $text) { [IO.File]::WriteAllText($Out, $text) }
