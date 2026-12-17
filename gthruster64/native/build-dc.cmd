@echo off
rem Builds our datacache.dll (obj\dc\datacache.dll) and its test (obj\dctest.exe), then runs the test.
rem The test loads the game's datacache.dll and filesystem_stdio.dll from its bin\win64 folder (read only).
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
if not exist obj\dc mkdir obj\dc
set DC_SOURCES=dc\dc_main.cpp dc\slots.cpp fs\report.cpp
set DC_FLAGS=/nologo /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /D_CRT_SECURE_NO_WARNINGS
cl %DC_FLAGS% /LD /Zi /Fdobj\dc\datacache.pdb /Foobj\dc\ %DC_SOURCES% /Feobj\dc\datacache.dll /link /DEBUG /OPT:REF /OPT:ICF || exit /b 1
cl %DC_FLAGS% /Iconform /Idc /Ifs /Foobj\dc\ dc\dctest.cpp dc\slots.cpp dc\studio_convert.cpp dc\vvd_fixup.cpp fs\report.cpp /Feobj\dctest.exe || exit /b 1
echo built dc
obj\dctest.exe %*
