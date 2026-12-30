@echo off
rem Writes obj\tested_builds.inc (tested_builds.h) from the Garry's Mod folder GMOD_DIR (default: Steam's standard
rem library) with gen-tested-builds.ps1. Called by every build script that links a replacement DLL.
rem A copy is kept in tested-builds\tested_builds.inc (tracked): a computer without the game, such as the GitHub
rem build, uses the list of the last build made next to the game.
setlocal
cd /d "%~dp0"
if not exist obj mkdir obj
if not defined GMOD_DIR set "GMOD_DIR=C:\Program Files (x86)\Steam\steamapps\common\GarrysMod"
if not exist "%GMOD_DIR%\bin\win64\engine.dll" (
  if not exist tested-builds\tested_builds.inc (echo gen-tested-builds.cmd: no game folder and no tested-builds\tested_builds.inc & exit /b 1)
  fc /b tested-builds\tested_builds.inc obj\tested_builds.inc >nul 2>&1 || copy /y tested-builds\tested_builds.inc obj\tested_builds.inc >nul
  exit /b 0
)
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0gen-tested-builds.ps1" -GameDir "%GMOD_DIR%" -Out "%~dp0obj\tested_builds.inc"
if errorlevel 1 (
  echo gen-tested-builds.cmd: could not hash the game files
  exit /b 1
)
fc /b obj\tested_builds.inc tested-builds\tested_builds.inc >nul 2>&1 && exit /b 0
echo gen-tested-builds.cmd: another build of the game than last time: tested-builds\tested_builds.inc changed
copy /y obj\tested_builds.inc tested-builds\tested_builds.inc >nul || exit /b 1
exit /b 0
