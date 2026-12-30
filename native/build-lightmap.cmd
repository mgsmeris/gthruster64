@echo off
rem Builds and runs the lightmap conversion test against the stock materialsystem.dll (obj\lightmaptest.exe). No GPU needed.
rem With the argument "testexe" only builds (build-tests.cmd).
setlocal
call "%~dp0vcenv.cmd" || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
if not exist obj\lightmap mkdir obj\lightmap
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /Imatsys /Foobj\lightmap\ matsys\lightmaptest.cpp matsys\lightmap_convert.cpp matsys\lightmap_layout.cpp /Feobj\lightmaptest.exe || exit /b 1
echo built lightmaptest
if /i "%1"=="testexe" exit /b 0
obj\lightmaptest.exe %*
