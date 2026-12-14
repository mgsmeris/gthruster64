@echo off
rem Builds obj\vmdiff.exe: the new VM (obj\luajit\src\lua51.lib, from build-luajit.cmd)
rem tested against GMod's stock lua_shared.dll.
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist obj\luajit\src\lua51.lib (echo run build-luajit.cmd first & exit /b 1)
cl /nologo /O2 /EHsc /std:c++20 /MT /Foobj\ vmdiff.cpp obj\luajit\src\lua51.lib /Feobj\vmdiff.exe || exit /b 1
echo built obj\vmdiff.exe
