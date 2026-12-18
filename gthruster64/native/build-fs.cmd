@echo off
rem Builds our filesystem_stdio.dll (obj\fs\filesystem_stdio.dll) and its test (obj\fstest.exe), then runs the test.
rem The conformance part of the test replays calls recorded on the stock DLL; it needs the conformance objects
rem from build-conform.cmd and the game's bin\win64 folder (see GMOD_BIN below).
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
if not exist obj\fs mkdir obj\fs
if not exist obj\conform_thunks.obj call "%~dp0build-conform.cmd" || exit /b 1
set LZMA=..\..\sdk2013\mp\src\utils\lzma\C
set FS_SOURCES=fs\async.cpp fs\bsp_pack.cpp fs\build_search_paths.cpp fs\exports.cpp fs\file.cpp fs\file_ops.cpp fs\file_system.cpp fs\game_heap.cpp fs\game_memory.cpp fs\gma.cpp fs\io.cpp fs\memory_files.cpp fs\name_table.cpp fs\pack.cpp fs\path.cpp fs\report.cpp fs\search_paths.cpp fs\slots.cpp fs\stdio_layer.cpp fs\addon.cpp fs\game_depot.cpp fs\game_depot_table.cpp fs\steam.cpp fs\gamemode.cpp fs\language.cpp fs\legacy_addons.cpp fs\subsystems.cpp fs\vpk.cpp fs\console.cpp fs\game_interface.cpp fs\steam_ugc.cpp fs\addon_workshop.cpp fs\addon_subscriptions.cpp fs\addon_download.cpp fs\addon_details.cpp fs\addon_mount.cpp fs\whitelist.cpp matsys\convar.cpp
set FS_FLAGS=/nologo /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /I%LZMA% /Imatsys
rem The SDK's KeyValues class and the tier1 helpers it needs (SDK license, headers kept in the sources). Their C allocation calls are
rem renamed to game_heap.cpp's, so that every block comes from the game's allocator, and the tier0 and vstdlib imports come from the .def files.
set SDK=..\..\sdk2013\mp\src
set SDK_INCLUDES=/I%SDK%\public /I%SDK%\public\tier0 /I%SDK%\public\tier1 /I%SDK%\common
if not exist obj\fs\sdk mkdir obj\fs\sdk
lib /nologo /machine:x64 /def:fs\tier0.def /out:obj\fs\tier0.lib || exit /b 1
lib /nologo /machine:x64 /def:fs\vstdlib.def /out:obj\fs\vstdlib.lib || exit /b 1
set SDK_FLAGS=/nologo /O2 /EHsc /std:c++20 /W0 /MT /DNDEBUG /D_CRT_SECURE_NO_WARNINGS %SDK_INCLUDES%
for %%f in (KeyValues utlbuffer strtools strtools_unicode characterset generichash) do cl %SDK_FLAGS% /Dmalloc=g64fs_malloc /Dfree=g64fs_free /Drealloc=g64fs_realloc /c /Foobj\fs\sdk\ %SDK%\tier1\%%f.cpp || exit /b 1
cl %SDK_FLAGS% /c /Foobj\fs\sdk\ fs\key_values.cpp fs\sdk_support.cpp fs\gamemode_file.cpp || exit /b 1
set SDK_OBJECTS=obj\fs\sdk\KeyValues.obj obj\fs\sdk\utlbuffer.obj obj\fs\sdk\strtools.obj obj\fs\sdk\strtools_unicode.obj obj\fs\sdk\characterset.obj obj\fs\sdk\generichash.obj obj\fs\sdk\key_values.obj obj\fs\sdk\sdk_support.obj obj\fs\sdk\gamemode_file.obj
rem The LZMA decoder (public domain, from the SDK tree) decodes the compressed entries of a map pack.
cl /nologo /O2 /MT /DNDEBUG /c /Foobj\fs\ %LZMA%\LzmaDec.c || exit /b 1
cl %FS_FLAGS% /LD /Zi /Fdobj\fs\filesystem_stdio.pdb /Foobj\fs\ %FS_SOURCES% obj\fs\LzmaDec.obj %SDK_OBJECTS% /Feobj\fs\filesystem_stdio.dll /link /DEBUG /OPT:REF /OPT:ICF /LIBPATH:obj\fs tier0.lib vstdlib.lib synchronization.lib shell32.lib || exit /b 1
rem The encoder is used by the tests only, to generate compressed map pack entries.
cl /nologo /O2 /MT /DNDEBUG /D_7ZIP_ST /c /Foobj\fs\ %LZMA%\LzmaEnc.c %LZMA%\LzFind.c || exit /b 1
cl %FS_FLAGS% /Iconform /Ifs /Foobj\fs\ fs\fstest.cpp fs\game_memory.cpp obj\conform_thunks.obj obj\fs\LzmaDec.obj obj\fs\LzmaEnc.obj obj\fs\LzFind.obj /Feobj\fstest.exe || exit /b 1
echo built fs
obj\fstest.exe %*
