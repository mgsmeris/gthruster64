@echo off
rem Builds obj\jitcov.exe: JIT coverage of GMod-style Lua on the new VM
rem (obj\luajit\src\lua51.lib, from build-luajit.cmd).
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist obj\luajit\src\lua51.lib (echo run build-luajit.cmd first & exit /b 1)
cl /nologo /O2 /EHsc /std:c++20 /MT /Foobj\ jitcov.cpp obj\luajit\src\lua51.lib /Feobj\jitcov.exe || exit /b 1
echo built obj\jitcov.exe
