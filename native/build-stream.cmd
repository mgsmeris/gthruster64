@echo off
rem Builds g64stream.dll (obj\g64stream.dll), the job core it hands decode stages to (obj\gthruster64_core.dll) and the
rem test (obj\streamtest.exe), then runs the test. Called by build-fs.cmd and build-dc.cmd with the argument "dll" to build
rem the two DLLs only (vcvars already set). Needs no game files: the test reads files it writes into TMP.
setlocal
call "%~dp0vcenv.cmd" || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
if not exist obj\stream mkdir obj\stream
if /i "%1"=="dll" call "%~dp0uptodate.cmd" obj\gthruster64_core.dll obj\g64stream.dll && exit /b 0
cl /nologo /LD /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /Zi /Fdobj\g64core_c.pdb /Foobj\ core\g64core.cpp /Feobj\gthruster64_core.dll /link /DEBUG /OPT:REF /OPT:ICF /PDB:obj\gthruster64_core.pdb synchronization.lib >nul || (echo g64core.cpp failed & exit /b 1)
cl /nologo /LD /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /Zi /Fdobj\stream\g64stream.pdb /Foobj\stream\ stream\stream.cpp stream\engine.cpp stream\ring.cpp /Feobj\g64stream.dll /link /DEBUG /OPT:REF /OPT:ICF synchronization.lib || exit /b 1
if /i "%1"=="dll" exit /b 0
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /Foobj\stream\ stream\streamtest.cpp /Feobj\streamtest.exe /link synchronization.lib || exit /b 1
echo built stream
obj\streamtest.exe %*
if errorlevel 1 exit /b 1
set G64_STREAM_BACKEND=ioring
echo --- IoRing backend ---
obj\streamtest.exe %*
