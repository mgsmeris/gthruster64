@echo off
rem Builds the release: ..\release\gthruster64\ (the files the installer copies) and ..\release\gthruster64-<version>.zip.
rem The zips of earlier versions stay: their symbols name the functions in older crash reports.
rem Run build.cmd, build-tests.cmd and run-tests.cmd first; this script builds only gthruster64.exe and stops when the DLLs in obj
rem do not belong to the sources or the tests did not pass with them.
rem dotnet publish needs the win-x64 runtime packs (NuGet downloads them on first use).
rem A package made here gets a new version, one above every version used so far (next-version.ps1), and writes it to
rem ..\release-version.txt when it is complete.
rem   package.cmd            the symbols (.pdb) go in, for crash reports and CPU captures on this computer
rem   package.cmd newgame    the same after Garry's Mod was updated: users are told this game build is tested
rem   package.cmd untested   the same without a complete test pass
rem   package.cmd release    no symbols or other debug files, the version as it is: the release published on GitHub, whose job runs the tests
setlocal
set G64_PDB=1
set G64_CHECK=-Tested
set G64_NEWGAME=
if "%~1"=="" goto arguments_read
if not "%~2"=="" goto usage
if /i "%~1"=="newgame" (set G64_NEWGAME=-NewGame& goto arguments_read)
if /i "%~1"=="untested" (set G64_CHECK=& goto arguments_read)
if /i "%~1"=="release" (set G64_PDB=0& set G64_CHECK=& goto arguments_read)
:usage
echo usage: package.cmd [newgame ^| untested ^| release]
exit /b 1
:arguments_read
cd /d "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -File check-build.ps1 %G64_CHECK% || exit /b 1
rem the files of AMD and NVIDIA that the launcher downloads are those of the SDKs in third_party that this build was made and tested with
powershell -NoProfile -ExecutionPolicy Bypass -File gen-dependencies.ps1 -Check || exit /b 1
set G64_CURRENT=
if %G64_PDB%==0 set G64_CURRENT=-Current
powershell -NoProfile -ExecutionPolicy Bypass -File next-version.ps1 %G64_CURRENT% >obj\next-version.txt || exit /b 1
set VERSION=
set /p VERSION=<obj\next-version.txt
if not defined VERSION (echo next-version.ps1 gave no version & exit /b 1)
set ZIP=gthruster64-%VERSION%.zip
if exist ..\release\%ZIP% (echo ..\release\%ZIP% exists: two builds must not carry the same version & exit /b 1)
rem the package is put together here and takes the place of the last one when it is complete
set OUT=..\release\gthruster64.new
if exist %OUT% rmdir /s /q %OUT%
if exist %OUT% (echo %OUT% is in use: close the program that has it open & exit /b 1)
mkdir %OUT%\bin\win64 || exit /b 1
copy /y obj\gthruster64-launcher.exe %OUT%\ >nul || exit /b 1
rem the game build this release was tested with: this computer's, kept in tested-builds\tested-builds.txt (tracked) for a
rem computer without the game, such as the GitHub build, which ships the list of the last package made next to the game
if not defined GMOD_DIR set "GMOD_DIR=C:\Program Files (x86)\Steam\steamapps\common\GarrysMod"
if exist "%GMOD_DIR%\bin\win64\engine.dll" (
  %OUT%\gthruster64-launcher.exe --record-build %VERSION% "%GMOD_DIR%" || (echo could not hash the game binaries & exit /b 1)
) else (
  copy /y tested-builds\tested-builds.txt %OUT%\ >nul || (echo no game folder and no tested-builds\tested-builds.txt & exit /b 1)
)
powershell -NoProfile -ExecutionPolicy Bypass -File check-game.ps1 %OUT%\tested-builds.txt %G64_NEWGAME% || exit /b 1
rem what the launcher left beside itself
if exist %OUT%\gamehash-cache.txt del %OUT%\gamehash-cache.txt
if exist %OUT%\launcher.log del %OUT%\launcher.log
rem the overlay and benchmark tool as one self-contained exe (players need no .NET install)
if exist obj\publish rmdir /s /q obj\publish
dotnet publish ..\gthruster64.csproj -c Release -r win-x64 -o obj\publish --nologo -v q || (echo dotnet publish of gthruster64.exe failed & exit /b 1)
copy /y obj\publish\gthruster64.exe %OUT%\ >nul || exit /b 1
rem the module and the core; the module's symbols: CPU captures name its functions from them
for %%f in (gthruster64-ingame gthruster64_core) do (
  copy /y obj\%%f.dll %OUT%\ >nul || exit /b 1
  if %G64_PDB%==1 copy /y obj\%%f.pdb %OUT%\ >nul || exit /b 1
)
rem the replacement DLLs, each served only with its mod_* switch on and this computer's game build (tested_builds.h): the redirect loader
rem takes them from gthruster64\bin\win64. g64render.dll (the renderer behind them and behind the in-game module) and g64stream.dll (asset
rem streaming) sit beside them: the fronts load them by full path
for %%f in (sa12\shaderapidx9 g64render g64stream fs\filesystem_stdio dc\datacache sr\studiorender) do (
  copy /y obj\%%f.dll %OUT%\bin\win64\ >nul || exit /b 1
  if %G64_PDB%==1 copy /y obj\%%f.pdb %OUT%\bin\win64\ >nul || exit /b 1
)
copy /y obj\matsystem\materialsystem.dll %OUT%\bin\win64\ >nul || exit /b 1
rem DLAA: g64dlaa.dll, which contains a part of NVIDIA's SDK, with NVIDIA's license, when the build had NVIDIA's DLSS SDK
rem (build-dlaa.cmd; the GitHub build has not, and its release offers no DLAA). NVIDIA's nvngx_dlss.dll is not in the package: the
rem launcher downloads it (launcher\dependencies.txt)
if exist ..\third_party\nvidia-dlss\include\nvsdk_ngx.h (
  copy /y obj\g64dlaa.dll %OUT%\bin\win64\ >nul || exit /b 1
  if %G64_PDB%==1 copy /y obj\g64dlaa.pdb %OUT%\bin\win64\ >nul || exit /b 1
  copy /y ..\third_party\nvidia-dlss\LICENSE.txt %OUT%\bin\win64\nvngx_dlss-license.txt >nul || exit /b 1
)
rem FSR: g64fsr.dll with AMD's license, when the build had AMD's FSR SDK (build-fsr.cmd). The launcher downloads AMD's DLLs as well
if exist ..\third_party\amd-fsr\upscalers\include\ffx_upscale.h (
  copy /y obj\g64fsr.dll %OUT%\bin\win64\ >nul || exit /b 1
  if %G64_PDB%==1 copy /y obj\g64fsr.pdb %OUT%\bin\win64\ >nul || exit /b 1
  copy /y ..\third_party\amd-fsr\docs\license.md %OUT%\bin\win64\amd_fidelityfx-license.txt >nul || exit /b 1
)
rem generated frames: g64framegen.dll, when that SDK's frame generation headers were there as well (build-framegen.cmd)
if exist ..\third_party\amd-fsr\framegeneration\include\ffx_framegeneration.h (
  copy /y obj\g64framegen.dll %OUT%\bin\win64\ >nul || exit /b 1
  if %G64_PDB%==1 copy /y obj\g64framegen.pdb %OUT%\bin\win64\ >nul || exit /b 1
)
for %%f in (uninstall.cmd gthruster-options.txt launcher.cfg dependencies.txt) do copy /y launcher\%%f %OUT%\ >nul || exit /b 1
rem version.txt: the version, which is all the launcher and the module read, and below it where the build comes from. GitHub builds the
rem version of a local package again with another compiler, so the number alone does not name one build
set G64_ORIGIN=local build
if %G64_PDB%==0 set G64_ORIGIN=release build %GITHUB_SHA%
(echo %VERSION%& echo %G64_ORIGIN%) >%OUT%\version.txt || exit /b 1
rem manifest: the shipped files the launcher checks and repairs, which are all but the user's own (options and launcher.cfg)
powershell -NoProfile -Command "$ErrorActionPreference='Stop'; $o=(Resolve-Path '%OUT%').Path; $l=@('# gThruster64 shipped files: sha256 size path'); $l+=Get-ChildItem $o -Recurse -File | Where-Object { 'gthruster-options.txt','launcher.cfg' -notcontains $_.Name } | Sort-Object FullName | ForEach-Object { '{0} {1} {2}' -f (Get-FileHash -Algorithm SHA256 $_.FullName).Hash.ToLower(),$_.Length,$_.FullName.Substring($o.Length+1) }; [IO.File]::WriteAllText((Join-Path $o 'manifest.txt'), ($l -join \"`n\") + \"`n\")" || exit /b 1
if exist ..\release\gthruster64 rmdir /s /q ..\release\gthruster64
if exist ..\release\gthruster64 (echo ..\release\gthruster64 is in use: close the program that has it open & exit /b 1)
move %OUT% ..\release\gthruster64 >nul || (echo could not rename %OUT% & exit /b 1)
rem Windows' own tar writes zips; another tar in PATH may not
"%SystemRoot%\System32\tar.exe" -a -cf ..\release\%ZIP% -C ..\release gthruster64 || (echo could not write ..\release\%ZIP%& del ..\release\%ZIP% 2>nul & exit /b 1)
if %G64_PDB%==0 goto packaged
powershell -NoProfile -ExecutionPolicy Bypass -File next-version.ps1 -Record %VERSION% || (echo could not note version %VERSION%& del ..\release\%ZIP% & exit /b 1)
copy /y ..\release\gthruster64\tested-builds.txt tested-builds\tested-builds.txt >nul || exit /b 1
:packaged
echo packaged ..\release\%ZIP%
exit /b 0
