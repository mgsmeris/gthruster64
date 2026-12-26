@echo off
rem Builds the release: ..\release\gthruster64\ (the files the installer copies) and
rem ..\release\gthruster64-<version>.zip. Run build.cmd first. The tested game build recorded
rem is this computer's Garry's Mod: record it only after the tests passed on it.
rem dotnet publish needs the win-x64 runtime packs (NuGet downloads them on first use).
rem The version is in ..\release-version.txt, the same for local and GitHub builds. A package made here raises its last
rem number by one, so no two packages carry the same version; the file is written when the package is complete.
rem   package.cmd            the symbols (.pdb) go in, for crash reports and CPU captures on this computer
rem   package.cmd release    no symbols or other debug files, the version as it is: the release published on GitHub
setlocal
set G64_PDB=1
if /i "%~1"=="release" set G64_PDB=0
if not "%~1"=="" if /i not "%~1"=="release" (echo usage: package.cmd [release] & exit /b 1)
set VERSION=
set /p VERSION=<"%~dp0..\release-version.txt"
for /f "tokens=* delims= " %%v in ("%VERSION%") do set VERSION=%%v
echo %VERSION%| findstr /r "^[0-9][0-9]*\.[0-9][0-9]*\.[0-9][0-9]*$" >nul || (echo release-version.txt must hold a version like 0.2.79 & exit /b 1)
if %G64_PDB%==1 for /f "tokens=1-3 delims=." %%a in ("%VERSION%") do (
  set /a G64_PATCH=%%c+1 >nul
  call set VERSION=%%a.%%b.%%G64_PATCH%%
)
call "%~dp0vcenv.cmd" || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DUNICODE /D_UNICODE /Foobj\ launcher\launcher.cpp /Feobj\gthruster64-launcher.exe /link /SUBSYSTEM:WINDOWS >nul || (echo launcher.cpp failed & exit /b 1)
if not exist obj\gthruster64-ingame.dll (echo run build.cmd first & exit /b 1)
if not exist obj\sa12\shaderapidx9.dll (echo run build.cmd first & exit /b 1)
if not exist obj\g64render.dll (echo run build.cmd first & exit /b 1)
if not exist obj\g64stream.dll (echo run build.cmd first & exit /b 1)
for %%f in (obj\fs\filesystem_stdio.dll obj\dc\datacache.dll obj\sr\studiorender.dll obj\matsystem\materialsystem.dll) do if not exist %%f (echo run build.cmd first & exit /b 1)
rem the overlay and benchmark tool as one self-contained exe (players need no .NET install)
if exist obj\publish rmdir /s /q obj\publish
dotnet publish ..\gthruster64.csproj -c Release -r win-x64 -o obj\publish --nologo -v q || (echo dotnet publish of gthruster64.exe failed & exit /b 1)
set OUT=..\release\gthruster64
if exist ..\release rmdir /s /q ..\release
mkdir %OUT% || exit /b 1
copy /y obj\gthruster64-launcher.exe %OUT%\ >nul || exit /b 1
copy /y obj\gthruster64-ingame.dll %OUT%\ >nul || exit /b 1
rem the module's symbols: CPU captures name its functions from them
if %G64_PDB%==1 copy /y obj\gthruster64-ingame.pdb %OUT%\ >nul || exit /b 1
copy /y obj\gthruster64_core.dll %OUT%\ >nul || exit /b 1
if %G64_PDB%==1 copy /y obj\gthruster64_core.pdb %OUT%\ >nul || exit /b 1
rem the drop-in shader API: the redirect loader takes it from gthruster64\bin\win64 (mod_shaderapi; docs/shaderapi-d3d12.md). g64render.dll
rem (the renderer behind it and behind the in-game module) and g64stream.dll (asset streaming) sit beside it: the fronts load them by full path
mkdir %OUT%\bin\win64 || exit /b 1
copy /y obj\sa12\shaderapidx9.dll %OUT%\bin\win64\ >nul || exit /b 1
if %G64_PDB%==1 copy /y obj\sa12\shaderapidx9.pdb %OUT%\bin\win64\ >nul || exit /b 1
copy /y obj\g64render.dll %OUT%\bin\win64\ >nul || exit /b 1
if %G64_PDB%==1 copy /y obj\g64render.pdb %OUT%\bin\win64\ >nul || exit /b 1
copy /y obj\g64stream.dll %OUT%\bin\win64\ >nul || exit /b 1
if %G64_PDB%==1 copy /y obj\g64stream.pdb %OUT%\bin\win64\ >nul || exit /b 1
rem the other replacement DLLs, each served only with its mod_* switch on and this computer's game build (tested_builds.h)
for %%f in (obj\fs\filesystem_stdio obj\dc\datacache obj\sr\studiorender) do (
  copy /y %%f.dll %OUT%\bin\win64\ >nul || exit /b 1
  if %G64_PDB%==1 copy /y %%f.pdb %OUT%\bin\win64\ >nul || exit /b 1
)
copy /y obj\matsystem\materialsystem.dll %OUT%\bin\win64\ >nul || exit /b 1
rem DLAA: g64dlaa.dll with NVIDIA's nvngx_dlss.dll and NVIDIA's DLSS license beside them, when the build had NVIDIA's DLSS SDK
rem (build-dlaa.cmd; the GitHub build has not, and its release offers no DLAA)
set G64_DLAA=0
if exist obj\g64dlaa.dll if exist ..\third_party\nvidia-dlss\LICENSE.txt set G64_DLAA=1
if %G64_DLAA%==1 (
  copy /y obj\g64dlaa.dll %OUT%\bin\win64\ >nul || exit /b 1
  if %G64_PDB%==1 copy /y obj\g64dlaa.pdb %OUT%\bin\win64\ >nul || exit /b 1
  copy /y obj\nvngx_dlss.dll %OUT%\bin\win64\ >nul || exit /b 1
  copy /y ..\third_party\nvidia-dlss\LICENSE.txt %OUT%\bin\win64\nvngx_dlss-license.txt >nul || exit /b 1
)
rem FSR: g64fsr.dll with AMD's loader, upscaler and license beside it, when the build had AMD's FSR SDK (build-fsr.cmd)
set G64_FSR=0
if exist obj\g64fsr.dll if exist ..\third_party\amd-fsr\docs\license.md set G64_FSR=1
if %G64_FSR%==1 (
  copy /y obj\g64fsr.dll %OUT%\bin\win64\ >nul || exit /b 1
  if %G64_PDB%==1 copy /y obj\g64fsr.pdb %OUT%\bin\win64\ >nul || exit /b 1
  for %%f in (loader upscaler) do copy /y obj\amd_fidelityfx_%%f_dx12.dll %OUT%\bin\win64\ >nul || exit /b 1
  copy /y ..\third_party\amd-fsr\docs\license.md %OUT%\bin\win64\amd_fidelityfx-license.txt >nul || exit /b 1
)
copy /y obj\publish\gthruster64.exe %OUT%\ >nul || exit /b 1
copy /y launcher\uninstall.cmd %OUT%\ >nul || exit /b 1
copy /y launcher\gthruster-options.txt %OUT%\ >nul || exit /b 1
copy /y launcher\launcher.cfg %OUT%\ >nul || exit /b 1
> %OUT%\version.txt echo %VERSION%
rem the game build this release was tested with: this computer's, kept in tested-builds\tested-builds.txt (tracked) for a
rem computer without the game, such as the GitHub build, which ships the list of the last package made next to the game
if not defined GMOD_DIR set "GMOD_DIR=C:\Program Files (x86)\Steam\steamapps\common\GarrysMod"
if exist "%GMOD_DIR%\bin\win64\engine.dll" (
  %OUT%\gthruster64-launcher.exe --record-build %VERSION% "%GMOD_DIR%" || (echo could not hash the game binaries & exit /b 1)
  copy /y %OUT%\tested-builds.txt tested-builds\tested-builds.txt >nul || exit /b 1
) else (
  copy /y tested-builds\tested-builds.txt %OUT%\ >nul || (echo no game folder and no tested-builds\tested-builds.txt & exit /b 1)
  rem the DLLs were built against tested-builds\tested_builds.inc: the launcher's list must name the same game build
  powershell -NoProfile -Command "$inc = Get-Content tested-builds\tested_builds.inc -Raw; $txt = Get-Content tested-builds\tested-builds.txt; $bad = foreach ($f in 'bin\win64\engine.dll','garrysmod\bin\win64\client.dll') { $h = ($txt | Where-Object { $_ -match ('^[0-9a-f]{64} ' + [regex]::Escape($f) + '$') } | Select-Object -Last 1) -replace ' .*$',''; if (-not $h -or -not $inc.Contains($h)) { $f } }; if ($bad) { Write-Host ('tested-builds.txt and tested_builds.inc name different game builds (' + ($bad -join ', ') + '): package once next to the game and commit both'); exit 1 }" || exit /b 1
)
del %OUT%\gamehash-cache.txt 2>nul
del %OUT%\launcher.log 2>nul
rem manifest: the shipped files the launcher checks and repairs (options and launcher.cfg are the user's)
powershell -NoProfile -Command "$o='%OUT%'; $l=@('# gThruster64 shipped files: sha256 size path'); $files=@('gthruster64-launcher.exe','gthruster64-ingame.dll','gthruster64-ingame.pdb','gthruster64_core.dll','gthruster64_core.pdb','gthruster64.exe','uninstall.cmd','bin\win64\shaderapidx9.dll','bin\win64\shaderapidx9.pdb','bin\win64\g64render.dll','bin\win64\g64render.pdb','bin\win64\g64stream.dll','bin\win64\g64stream.pdb','bin\win64\filesystem_stdio.dll','bin\win64\filesystem_stdio.pdb','bin\win64\datacache.dll','bin\win64\datacache.pdb','bin\win64\studiorender.dll','bin\win64\studiorender.pdb','bin\win64\materialsystem.dll'); if ('%G64_DLAA%' -eq '1') { $files+=@('bin\win64\g64dlaa.dll','bin\win64\g64dlaa.pdb','bin\win64\nvngx_dlss.dll','bin\win64\nvngx_dlss-license.txt') }; if ('%G64_FSR%' -eq '1') { $files+=@('bin\win64\g64fsr.dll','bin\win64\g64fsr.pdb','bin\win64\amd_fidelityfx_loader_dx12.dll','bin\win64\amd_fidelityfx_upscaler_dx12.dll','bin\win64\amd_fidelityfx-license.txt') }; if ('%G64_PDB%' -ne '1') { $files=$files | Where-Object { $_ -notlike '*.pdb' } }; foreach($f in $files){ $p=Join-Path $o $f; $l+=('{0} {1} {2}' -f (Get-FileHash -Algorithm SHA256 $p).Hash.ToLower(),(Get-Item $p).Length,$f) }; [IO.File]::WriteAllText((Join-Path $o 'manifest.txt'), ($l -join \"`n\") + \"`n\")" || exit /b 1
pushd ..\release
tar -a -cf gthruster64-%VERSION%.zip gthruster64 || (popd & exit /b 1)
popd
if %G64_PDB%==1 (>"%~dp0..\release-version.txt" echo %VERSION%) || exit /b 1
echo packaged ..\release\gthruster64-%VERSION%.zip
