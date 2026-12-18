@echo off
rem Builds gthruster64-ingame.dll (x64, release) next to gthruster64.exe in ..\dist and ..\bin.
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
ml64 /nologo /c /Foobj\thunk.obj thunk.asm >nul || exit /b 1
ml64 /nologo /c /Foobj\ticksite.obj engine\ticksite.asm >nul || exit /b 1
rem the new VM (lua_vm=1): LuaJIT 2.1 from build-luajit.cmd, linked in
if not exist obj\luajit\src\lua51.lib (echo run build-luajit.cmd first & exit /b 1)
rem the native D3D12 shader API (sa12): its own unit, compiled against the reference interface headers
set SDK=..\..\sdk2013\mp\src
set SAINC=/Isa12\gmod /Isdkfix /I%SDK%\utils\lzma\C /I%SDK%\public /I%SDK%\public\tier0 /I%SDK%\public\tier1 /I%SDK%\common /I%SDK%\materialsystem
cl /nologo /c /O2 /EHsc /std:c++17 /W3 /wd4267 /MT /DNDEBUG /DWIN32 /D_WIN32 /DPLATFORM_64BITS /DCOMPILER_MSVC /DCOMPILER_MSVC64 /D_WINDOWS /Zi /Fdobj\shaderapi12.pdb %SAINC% /Foobj\shaderapi12.obj sa12\shaderapi12.cpp >nul || (echo shaderapi12.cpp failed & exit /b 1)
cl /nologo /c /O2 /MT /D_7ZIP_ST /Foobj\LzmaDec.obj %SDK%\utils\lzma\C\LzmaDec.c >nul || exit /b 1
rem the same sa12 code as a drop-in shaderapidx9.dll for the redirect loader (docs/shaderapi-d3d12.md); it ships in gthruster64\bin\win64
if not exist obj\sa12 mkdir obj\sa12
cl /nologo /LD /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /Zi /Fdobj\sa12\shaderapidx9_c.pdb /Foobj\sa12\ sa12\shaderapidx9_dll.cpp obj\shaderapi12.obj obj\LzmaDec.obj /Feobj\sa12\shaderapidx9.dll /link /DEBUG /OPT:REF /OPT:ICF /PDB:obj\sa12\shaderapidx9.pdb user32.lib advapi32.lib >nul || (echo shaderapidx9_dll.cpp failed & exit /b 1)
if exist ..\dist (if not exist ..\dist\bin\win64 mkdir ..\dist\bin\win64)
if exist ..\dist copy /y obj\sa12\shaderapidx9.dll ..\dist\bin\win64\ >nul
if exist ..\dist copy /y obj\sa12\shaderapidx9.pdb ..\dist\bin\win64\ >nul
rem the shared core (log, jobs, frame profiler): one DLL every part of gThruster64 in the game loads
cl /nologo /LD /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /Zi /Fdobj\g64core_c.pdb /Foobj\ core\g64core.cpp /Feobj\gthruster64_core.dll /link /DEBUG /OPT:REF /OPT:ICF /PDB:obj\gthruster64_core.pdb synchronization.lib >nul || (echo g64core.cpp failed & exit /b 1)
rem a running game keeps the core loaded (it is pinned): rename it aside, as the module below
if exist ..\dist\gthruster64_core.dll (copy /y obj\gthruster64_core.dll ..\dist\ >nul 2>&1 || move /y ..\dist\gthruster64_core.dll ..\dist\gthruster64_core-locked.dll >nul)
if exist ..\dist copy /y obj\gthruster64_core.dll ..\dist\ >nul
if exist ..\bin\Release\net10.0-windows copy /y obj\gthruster64_core.dll ..\bin\Release\net10.0-windows\ >nul
rem symbols (gthruster64-ingame.pdb) so CPU captures name the module's functions; the code is unchanged (/OPT:REF,ICF as without /DEBUG)
cl /nologo /LD /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /Zi /Fdobj\gthruster64_c.pdb /I%SDK%\utils\lzma\C /Foobj\ gthruster64_dll.cpp newvm.cpp engine\load.cpp engine\prefetch.cpp engine\frame.cpp engine\renderwait.cpp engine\passjobs.cpp obj\thunk.obj obj\ticksite.obj obj\shaderapi12.obj obj\LzmaDec.obj obj\luajit\src\lua51.lib /Feobj\gthruster64-ingame.dll /link /DEBUG /OPT:REF /OPT:ICF /PDB:obj\gthruster64-ingame.pdb advapi32.lib user32.lib synchronization.lib || exit /b 1
rem a game that loaded the module directly keeps it locked: rename it aside (allowed while loaded)
if exist ..\dist\gthruster64-ingame.dll (copy /y obj\gthruster64-ingame.dll ..\dist\ >nul 2>&1 || move /y ..\dist\gthruster64-ingame.dll ..\dist\gthruster64-ingame-locked.dll >nul)
if exist ..\dist copy /y obj\gthruster64-ingame.dll ..\dist\ >nul
if exist ..\dist copy /y obj\gthruster64-ingame.pdb ..\dist\ >nul
if exist ..\bin\Release\net10.0-windows (copy /y obj\gthruster64-ingame.dll ..\bin\Release\net10.0-windows\ >nul & copy /y obj\gthruster64-ingame.pdb ..\bin\Release\net10.0-windows\ >nul)
rem the launcher Steam starts through Garry's Mod's launch option (docs/distribution.md)
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DUNICODE /D_UNICODE /Foobj\ launcher\launcher.cpp /Feobj\gthruster64-launcher.exe /link /SUBSYSTEM:WINDOWS >nul || (echo launcher.cpp failed & exit /b 1)
if exist ..\dist copy /y obj\gthruster64-launcher.exe ..\dist\ >nul
echo built obj\gthruster64-ingame.dll
