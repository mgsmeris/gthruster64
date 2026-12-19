@echo off
rem The SDK code shared by our replacement DLLs (filesystem_stdio, materialsystem): the SDK's KeyValues class and the tier1 helpers
rem it needs (SDK license, headers kept in the sources), the game-heap allocation functions and the tier0/vstdlib import libraries.
rem Called by build-fs.cmd and build-matsystem.cmd (vcvars already set); objects in obj\gamesdk, listed in GAMESDK_OBJECTS.
rem Skipped when the objects are newer than the native tree (uptodate.cmd).
rem The SDK's C allocation calls are renamed to game_heap.cpp's so that every block comes from the game's allocator.
cd /d "%~dp0"
if not exist obj\gamesdk mkdir obj\gamesdk
set SDK=..\..\sdk2013\mp\src
set GAMESDK_OBJECTS=obj\gamesdk\KeyValues.obj obj\gamesdk\utlbuffer.obj obj\gamesdk\strtools.obj obj\gamesdk\strtools_unicode.obj obj\gamesdk\characterset.obj obj\gamesdk\generichash.obj obj\gamesdk\sdk_support.obj obj\gamesdk\game_heap.obj obj\gamesdk\game_memory.obj
call "%~dp0uptodate.cmd" %GAMESDK_OBJECTS% obj\gamesdk\tier0.lib obj\gamesdk\vstdlib.lib && exit /b 0
lib /nologo /machine:x64 /def:gamesdk\tier0.def /out:obj\gamesdk\tier0.lib || exit /b 1
lib /nologo /machine:x64 /def:gamesdk\vstdlib.def /out:obj\gamesdk\vstdlib.lib || exit /b 1
set GAMESDK_FLAGS=/nologo /O2 /EHsc /std:c++20 /W0 /MT /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /I%SDK%\public /I%SDK%\public\tier0 /I%SDK%\public\tier1 /I%SDK%\common
cl %GAMESDK_FLAGS% /Dmalloc=g64sdk_malloc /Dfree=g64sdk_free /Drealloc=g64sdk_realloc /c /Foobj\gamesdk\ %SDK%\tier1\KeyValues.cpp %SDK%\tier1\utlbuffer.cpp %SDK%\tier1\strtools.cpp %SDK%\tier1\strtools_unicode.cpp %SDK%\tier1\characterset.cpp %SDK%\tier1\generichash.cpp || exit /b 1
cl %GAMESDK_FLAGS% /c /Foobj\gamesdk\ gamesdk\sdk_support.cpp gamesdk\game_heap.cpp gamesdk\game_memory.cpp || exit /b 1
