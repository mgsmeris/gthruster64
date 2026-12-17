@echo off
rem Builds our filesystem_stdio.dll (obj\fs\filesystem_stdio.dll) and its test (obj\fstest.exe), then runs the test.
rem The conformance part of the test replays calls recorded on the stock DLL; it needs the conformance objects
rem from build-conform.cmd and the game's bin\win64 folder (see GMOD_BIN below).
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
if not exist obj\fs mkdir obj\fs
if not exist obj\conform_thunks.obj call "%~dp0build-conform.cmd" || exit /b 1
set LZMA=..\..\sdk2013\mp\src\utils\lzma\C
set FS_SOURCES=fs\async.cpp fs\bsp_pack.cpp fs\exports.cpp fs\file.cpp fs\file_ops.cpp fs\file_system.cpp fs\game_memory.cpp fs\gma.cpp fs\io.cpp fs\memory_files.cpp fs\name_table.cpp fs\pack.cpp fs\path.cpp fs\report.cpp fs\search_paths.cpp fs\slots.cpp fs\stdio_layer.cpp fs\vpk.cpp
set FS_FLAGS=/nologo /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /I%LZMA%
rem The LZMA decoder (public domain, from the SDK tree) decodes the compressed entries of a map pack.
cl /nologo /O2 /MT /DNDEBUG /c /Foobj\fs\ %LZMA%\LzmaDec.c || exit /b 1
cl %FS_FLAGS% /LD /Zi /Fdobj\fs\filesystem_stdio.pdb /Foobj\fs\ %FS_SOURCES% obj\fs\LzmaDec.obj /Feobj\fs\filesystem_stdio.dll /link /DEBUG /OPT:REF /OPT:ICF synchronization.lib shell32.lib || exit /b 1
rem The encoder is used by the tests only, to generate compressed map pack entries.
cl /nologo /O2 /MT /DNDEBUG /D_7ZIP_ST /c /Foobj\fs\ %LZMA%\LzmaEnc.c %LZMA%\LzFind.c || exit /b 1
cl %FS_FLAGS% /Iconform /Ifs /Foobj\fs\ fs\fstest.cpp obj\conform_thunks.obj obj\fs\LzmaDec.obj obj\fs\LzmaEnc.obj obj\fs\LzFind.obj /Feobj\fstest.exe || exit /b 1
echo built fs
obj\fstest.exe %*
