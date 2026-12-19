@echo off
rem The compiler environment of every build script: vcvars64 once per build (a nested script finds it set), and
rem CL=/MP, which cl reads from the environment, so every cl call compiles its source files on all cores.
rem No setlocal: the caller keeps what this sets.
if not defined VCINSTALLDIR call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not defined CL set CL=/MP
exit /b 0
