# Writes launcher\dependencies.txt: the files of AMD and NVIDIA that the launcher offers to download, described from the copies
# in ..\third_party. For a new SDK version put its files there, change the tag below and run this again.
# Each file must be the one GitHub has at that tag (compared by git blob id, nothing is downloaded) and carry its maker's
# signature. The addresses name the tag's commit, which cannot be moved to other files as a tag can. Needs git in PATH.
#   -Check   no network and nothing written: stops when a file in ..\third_party is not the one the list names (package.cmd)
param([switch]$Check)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$list = Join-Path $root 'launcher\dependencies.txt'

$sdks = @(
    @{
        Maker = 'AMD'; Signer = 'Advanced Micro Devices'; Repository = 'GPUOpen-LibrariesAndSDKs/FidelityFX-SDK'; Tag = 'v2.4.0'
        Folder = 'Kits/FidelityFX/signedbin'; License = 'Kits/FidelityFX/docs/license.md'; Local = '..\third_party\amd-fsr\signedbin'
        Files = @(
            @{ Name = 'amd_fidelityfx_loader_dx12.dll'; NeededBy = 'g64fsr.dll'; Feature = 'FSR' }
            @{ Name = 'amd_fidelityfx_upscaler_dx12.dll'; NeededBy = 'g64fsr.dll'; Feature = 'FSR' }
            @{ Name = 'amd_fidelityfx_framegeneration_dx12.dll'; NeededBy = 'g64framegen.dll'; Feature = 'frame generation' }
        )
    }
    @{
        Maker = 'NVIDIA'; Signer = 'NVIDIA Corporation'; Repository = 'NVIDIA/DLSS'; Tag = 'v310.9.16'; Gpu = 'nvidia'
        Folder = 'lib/Windows_x86_64/rel'; License = 'LICENSE.txt'; Local = '..\third_party\nvidia-dlss\lib\Windows_x86_64\rel'
        Files = @( @{ Name = 'nvngx_dlss.dll'; NeededBy = 'g64dlaa.dll'; Feature = 'DLAA' } )
    }
)

# The lines that describe the file itself.
function Get-FileFields([string]$Path, [string]$Signer) {
    $signature = Get-AuthenticodeSignature -LiteralPath $Path
    if ($signature.Status -ne 'Valid') { throw "$Path has no valid signature ($($signature.Status))" }
    if ($signature.SignerCertificate.Subject -notmatch "(^|, )O=`"?$([regex]::Escape($Signer))`"?(,|$)") {
        throw "$Path is signed by $($signature.SignerCertificate.Subject), not by $Signer"
    }
    $file = Get-Item -LiteralPath $Path
    "size $($file.Length)"
    "sha256 $((Get-FileHash -Algorithm SHA256 -LiteralPath $Path).Hash.ToLowerInvariant())"
    "version $($file.VersionInfo.FileVersionRaw)"
    "signer $Signer"
}

if ($Check) {
    $entries = [IO.File]::ReadAllText($list) -replace "`r", '' -split '(?m)^(?=file )'
    foreach ($sdk in $sdks) {
        foreach ($file in $sdk.Files) {
            $entry = $entries | Where-Object { $_.StartsWith("file $($file.Name)`n") }
            if (-not $entry) { Write-Host "launcher\dependencies.txt does not name $($file.Name): run gen-dependencies.ps1"; exit 1 }
            $path = Join-Path (Join-Path $root $sdk.Local) $file.Name
            if (-not (Test-Path -LiteralPath $path)) { continue }     # the GitHub build has only the headers
            $missing = Get-FileFields $path $sdk.Signer | Where-Object { ($entry -split "`n") -notcontains $_ }
            if ($missing) { Write-Host "launcher\dependencies.txt names another $($file.Name) than third_party has: run gen-dependencies.ps1"; exit 1 }
        }
    }
    exit 0
}

[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$text = @(
    '# The files of AMD and NVIDIA that the launcher offers to download into bin\win64, each from its maker''s GitHub repository.'
    '# Made by native\gen-dependencies.ps1. A file that is not exactly the one listed here is not used.'
)
foreach ($sdk in $sdks) {
    $api = "https://api.github.com/repos/$($sdk.Repository)"
    $commit = (Invoke-RestMethod "$api/commits/$($sdk.Tag)").sha
    $listing = Invoke-RestMethod "$api/contents/$($sdk.Folder)?ref=$commit"
    $text += '', "# $($sdk.Repository) $($sdk.Tag)"
    foreach ($file in $sdk.Files) {
        $path = Join-Path (Join-Path $root $sdk.Local) $file.Name
        $blob = git hash-object --no-filters $path
        $there = $listing | Where-Object { $_.name -eq $file.Name }
        if (-not $there -or $there.sha -ne $blob) { throw "$($file.Name) in third_party is not the file of $($sdk.Repository) $($sdk.Tag)" }
        $text += "file $($file.Name)"
        $text += Get-FileFields $path $sdk.Signer
        $text += "maker $($sdk.Maker)"
        $text += "url https://raw.githubusercontent.com/$($sdk.Repository)/$commit/$($sdk.Folder)/$($file.Name)"
        $text += "license https://github.com/$($sdk.Repository)/blob/$commit/$($sdk.License)"
        $text += "needed-by $($file.NeededBy)"
        $text += "feature $($file.Feature)"
        if ($sdk.Gpu) { $text += "gpu $($sdk.Gpu)" }
    }
}
[IO.File]::WriteAllText($list, ($text -join "`n") + "`n")
Write-Host "wrote $list"
