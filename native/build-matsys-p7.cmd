@echo off
rem Builds the material system's console, colour correction, morph, proxy, config and system-tail code and runs
rem their tests (obj\p7test.exe). Pass the census file as the first argument to override its default location.
rem With the argument "testexe" only builds (build-tests.cmd).
setlocal
call "%~dp0vcenv.cmd" || exit /b 1
call "%~dp0build-stream.cmd" dll || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
if not exist obj\matsys-p7 mkdir obj\matsys-p7
set MS_SOURCES=matsys\names.cpp matsys\vmt_parse.cpp matsys\vmt_patch.cpp matsys\diag.cpp matsys\material_var.cpp matsys\material.cpp matsys\material_dict.cpp matsys\material_loader.cpp matsys\material_proxies.cpp matsys\var_block.cpp
set P7_SOURCES=gamesdk\convar.cpp matsys\console.cpp matsys\color_correction.cpp matsys\morph.cpp matsys\system_tail.cpp
set FS_SOURCES=fs\io.cpp fs\report.cpp fs\vpk.cpp fs\pack.cpp fs\path.cpp
set MS_FLAGS=/nologo /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS
cl %MS_FLAGS% /I. /Imatsys /Ifs /Foobj\matsys-p7\ matsys\p7test.cpp %MS_SOURCES% %P7_SOURCES% %FS_SOURCES% /Feobj\p7test.exe /link synchronization.lib || exit /b 1
echo built matsys p7
if /i "%1"=="testexe" exit /b 0
obj\p7test.exe %*
