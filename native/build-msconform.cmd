@echo off
rem Builds the material system recording shim and its self test into obj\ms, then runs the self test.
rem With the argument "testexe" only builds (build-tests.cmd).
rem   obj\ms\materialsystem.dll  the shim (loads materialsystem_stock.dll or G64_MS_STOCK)
rem   obj\ms\fakems.dll          a fake material system DLL for the test
rem   obj\ms\msconform.exe       the self test and the trace dump
setlocal
call "%~dp0vcenv.cmd" || exit /b 1
cd /d "%~dp0"
if not exist obj\ms\shim mkdir obj\ms\shim
if not exist obj\ms\conf mkdir obj\ms\conf
set CL_FLAGS=/nologo /O2 /EHsc /std:c++20 /W4 /MT /D_CRT_SECURE_NO_WARNINGS /Imshim /Iconform
ml64 /nologo /c /Foobj\ms\msthunks.obj mshim\msthunks.asm || exit /b 1
cl %CL_FLAGS% /LD /Foobj\ms\fake_ mshim\fakems.cpp /Feobj\ms\fakems.dll || exit /b 1
cl %CL_FLAGS% /LD /Foobj\ms\shim\ mshim\shim_dll.cpp mshim\msproxy.cpp obj\ms\msthunks.obj /Feobj\ms\materialsystem.dll || exit /b 1
cl %CL_FLAGS% /Foobj\ms\conf\ mshim\msconform.cpp mshim\msproxy.cpp obj\ms\msthunks.obj /Feobj\ms\msconform.exe psapi.lib || exit /b 1
echo built ms
if /i "%1"=="testexe" exit /b 0
obj\ms\msconform.exe || exit /b 1
