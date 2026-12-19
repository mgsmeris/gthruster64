@echo off
rem uptodate.cmd <output> [<output> ...]: errorlevel 0 when the outputs are newer than the native tree (uptodate.ps1).
rem G64_REBUILD=1 forces a full build.
if defined G64_REBUILD exit /b 1
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0uptodate.ps1" %*
exit /b %errorlevel%
