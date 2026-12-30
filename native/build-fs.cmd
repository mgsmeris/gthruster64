@echo off
rem Builds our filesystem_stdio.dll (obj\fs\filesystem_stdio.dll) and its test (obj\fstest.exe), then runs the test.
rem With the argument "dll" only the DLL is built (build-dc.cmd needs it). The conformance part of the test replays calls recorded on the stock DLL; it needs the conformance objects
rem from build-conform.cmd and the game's bin\win64 folder (see GMOD_BIN below). The argument "testexe" only builds (build-tests.cmd).
setlocal
call "%~dp0vcenv.cmd" || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
if not exist obj\fs mkdir obj\fs
if not exist obj\conform_thunks.obj call "%~dp0build-conform.cmd" testexe || exit /b 1
set LZMA=..\sdk2013\mp\src\utils\lzma\C
set FS_SOURCES=fs\async.cpp fs\bsp_pack.cpp fs\build_search_paths.cpp fs\dir_cache.cpp fs\exports.cpp fs\file.cpp fs\file_ops.cpp fs\held_files.cpp fs\file_system.cpp fs\gma.cpp fs\io.cpp fs\memory_files.cpp fs\name_table.cpp fs\pack.cpp fs\path.cpp fs\report.cpp fs\search_paths.cpp fs\slots.cpp fs\stdio_layer.cpp fs\addon.cpp fs\game_depot.cpp fs\game_depot_table.cpp fs\steam.cpp fs\gamemode.cpp fs\language.cpp fs\legacy_addons.cpp fs\subsystems.cpp fs\vpk.cpp fs\console.cpp fs\game_interface.cpp fs\steam_ugc.cpp fs\addon_workshop.cpp fs\addon_subscriptions.cpp fs\addon_download.cpp fs\addon_details.cpp fs\addon_mount.cpp fs\whitelist.cpp fs\queued_loader.cpp gamesdk\convar.cpp
set FS_FLAGS=/nologo /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /I%LZMA% /Imatsys
set SDK=..\sdk2013\mp\src
set SDK_INCLUDES=/I%SDK%\public /I%SDK%\public\tier0 /I%SDK%\public\tier1 /I%SDK%\common
if not defined GAMESDK_OBJECTS call "%~dp0build-gamesdk.cmd" || exit /b 1
rem The file system reads through g64stream.dll (and the job core it hands decode stages to), found at obj\.
call "%~dp0build-stream.cmd" dll || exit /b 1
set SDK_OBJECTS=%GAMESDK_OBJECTS% obj\fs\sdk\key_values.obj obj\fs\sdk\gamemode_file.obj
call "%~dp0gen-tested-builds.cmd" || exit /b 1
call "%~dp0uptodate.cmd" obj\fs\filesystem_stdio.dll && goto fs_dll_built
if not exist obj\fs\sdk mkdir obj\fs\sdk
cl /nologo /O2 /EHsc /std:c++20 /W0 /MT /DNDEBUG /D_CRT_SECURE_NO_WARNINGS %SDK_INCLUDES% /c /Foobj\fs\sdk\ fs\key_values.cpp fs\gamemode_file.cpp || exit /b 1
rem The LZMA decoder (public domain, from the SDK tree) decodes the compressed entries of a map pack.
cl /nologo /O2 /MT /DNDEBUG /c /Foobj\fs\ %LZMA%\LzmaDec.c || exit /b 1
cl %FS_FLAGS% /LD /Zi /Fdobj\fs\filesystem_stdio.pdb /Foobj\fs\ %FS_SOURCES% obj\fs\LzmaDec.obj %SDK_OBJECTS% /Feobj\fs\filesystem_stdio.dll /link /DEBUG /OPT:REF /OPT:ICF /LIBPATH:obj\gamesdk tier0.lib vstdlib.lib synchronization.lib shell32.lib || exit /b 1
:fs_dll_built
if /i "%1"=="dll" exit /b 0
rem The encoder is used by the tests only, to generate compressed map pack entries.
cl /nologo /O2 /MT /DNDEBUG /D_7ZIP_ST /c /Foobj\fs\ %LZMA%\LzmaEnc.c %LZMA%\LzFind.c || exit /b 1
cl %FS_FLAGS% /Iconform /Ifs /Foobj\fs\ fs\fstest.cpp gamesdk\game_memory.cpp obj\conform_thunks.obj obj\fs\LzmaDec.obj obj\fs\LzmaEnc.obj obj\fs\LzFind.obj /Feobj\fstest.exe || exit /b 1
echo built fs
if /i "%1"=="testexe" exit /b 0
obj\fstest.exe %*
