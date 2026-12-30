@echo off
rem uptodate.cmd <output> [<output> ...]: errorlevel 0 when the outputs were built from the sources as they are (uptodate.ps1).
rem Otherwise the caller must build them. G64_REBUILD=1 forces a full build.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0uptodate.ps1" %*
exit /b %errorlevel%
