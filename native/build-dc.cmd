@echo off
rem Builds our datacache.dll (obj\dc\datacache.dll), the job core it loads (obj\gthruster64_core.dll) and the test
rem (obj\dctest.exe), then runs the test. The test loads the game's datacache.dll (read only) and our filesystem_stdio.dll, which
rem serves both caches and reads through g64stream.dll. With the argument "dll" only the DLL is built (build.cmd); "testexe" builds the test too and does not run it (build-tests.cmd).
setlocal
call "%~dp0vcenv.cmd" || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
if not exist obj\dc mkdir obj\dc
set DC_SOURCES=dc\dc_main.cpp dc\mdl_cache.cpp dc\loaders.cpp dc\collision.cpp dc\scaled_collide.cpp dc\material_names.cpp dc\budget.cpp dc\ext_interface.cpp dc\data_cache.cpp dc\cvars.cpp gamesdk\convar.cpp dc\virtual_model.cpp dc\name_ids.cpp dc\lzma.cpp dc\studio_convert.cpp dc\vvd_fixup.cpp fs\report.cpp
set DC_FLAGS=/nologo /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /D_CRT_SECURE_NO_WARNINGS
call "%~dp0build-stream.cmd" dll || exit /b 1
call "%~dp0build-fs.cmd" dll || exit /b 1
call "%~dp0gen-tested-builds.cmd" || exit /b 1
call "%~dp0uptodate.cmd" obj\dc\datacache.dll && goto dc_dll_built
cl %DC_FLAGS% /LD /Zi /Fdobj\dc\datacache.pdb /Foobj\dc\ %DC_SOURCES% /Feobj\dc\datacache.dll /link /DEBUG /OPT:REF /OPT:ICF || exit /b 1
:dc_dll_built
if /i "%1"=="dll" exit /b 0
cl %DC_FLAGS% /Iconform /Idc /Ifs /Foobj\dc\ dc\dctest.cpp dc\slots.cpp dc\studio_convert.cpp dc\vvd_fixup.cpp dc\lzma.cpp dc\virtual_model.cpp dc\name_ids.cpp dc\material_names.cpp fs\report.cpp /Feobj\dctest.exe || exit /b 1
echo built dc
if /i "%1"=="testexe" exit /b 0
obj\dctest.exe %*
