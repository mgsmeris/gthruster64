@echo off
rem Builds obj\vmdiff.exe: the new VM (obj\luajit\src\lua51.lib, from build-luajit.cmd)
rem tested against GMod's stock lua_shared.dll, and obj\gcsteptest.exe (how long a collector step takes).
setlocal
call "%~dp0vcenv.cmd" || exit /b 1
cd /d "%~dp0"
call "%~dp0build-luajit.cmd" || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /MT /Foobj\ vmdiff.cpp obj\luajit\src\lua51.lib /Feobj\vmdiff.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ gcsteptest.cpp obj\luajit\src\lua51.lib /Feobj\gcsteptest.exe psapi.lib || exit /b 1
echo built obj\vmdiff.exe and obj\gcsteptest.exe
