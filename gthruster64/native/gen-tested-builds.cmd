@echo off
rem Writes obj\tested_builds.inc (tested_builds.h) from the Garry's Mod folder GMOD_DIR (default: Steam's standard
rem library) with gen-tested-builds.ps1. Called by every build script that links a replacement DLL.
setlocal
cd /d "%~dp0"
if not exist obj mkdir obj
if not defined GMOD_DIR set "GMOD_DIR=C:\Program Files (x86)\Steam\steamapps\common\GarrysMod"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0gen-tested-builds.ps1" -GameDir "%GMOD_DIR%" -Out "%~dp0obj\tested_builds.inc"
if errorlevel 1 (
  echo gen-tested-builds.cmd: could not hash the game files
  exit /b 1
)
exit /b 0
