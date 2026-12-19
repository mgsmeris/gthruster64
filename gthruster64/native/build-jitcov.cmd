@echo off
rem Builds obj\jitcov.exe: JIT coverage of GMod-style Lua on the new VM
rem (obj\luajit\src\lua51.lib, from build-luajit.cmd).
setlocal
call "%~dp0vcenv.cmd" || exit /b 1
cd /d "%~dp0"
call "%~dp0build-luajit.cmd" || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /MT /Foobj\ jitcov.cpp obj\luajit\src\lua51.lib /Feobj\jitcov.exe || exit /b 1
echo built obj\jitcov.exe
