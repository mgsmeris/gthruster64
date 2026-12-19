@echo off
rem Builds the material system's name table, .vmt parser, material and material-var code and runs their tests
rem (obj\matsystest.exe). The corpus part of the test reads .vmt files from the game's VPKs; it never writes.
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
call "%~dp0build-stream.cmd" dll || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
if not exist obj\matsys mkdir obj\matsys
set MS_SOURCES=matsys\names.cpp matsys\vmt_parse.cpp matsys\vmt_patch.cpp matsys\diag.cpp matsys\material_var.cpp matsys\material.cpp matsys\material_dict.cpp matsys\material_loader.cpp matsys\material_proxies.cpp matsys\var_block.cpp
set FS_SOURCES=fs\io.cpp fs\report.cpp fs\vpk.cpp fs\pack.cpp fs\path.cpp
set MS_FLAGS=/nologo /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /D_CRT_SECURE_NO_WARNINGS
cl %MS_FLAGS% /Imatsys /Ifs /Foobj\matsys\ matsys\matsystest.cpp %MS_SOURCES% %FS_SOURCES% /Feobj\matsystest.exe /link synchronization.lib || exit /b 1
echo built matsys
obj\matsystest.exe %*
