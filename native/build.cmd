@echo off
rem Builds gthruster64-ingame.dll (x64, release) next to gthruster64.exe in ..\dist and ..\bin.
setlocal
call "%~dp0vcenv.cmd" || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
rem the build lock of every replacement DLL (tested_builds.h): this computer's game files. An input of every DLL, so it comes first.
call "%~dp0gen-tested-builds.cmd" || exit /b 1
ml64 /nologo /c /Foobj\thunk.obj thunk.asm >nul || exit /b 1
ml64 /nologo /c /Foobj\ticksite.obj engine\ticksite.asm >nul || exit /b 1
rem the new VM (lua_vm=1): LuaJIT 2.1 from build-luajit.cmd, linked in
call "%~dp0build-luajit.cmd" || exit /b 1
rem g64render.dll: the one D3D12 renderer (sa12, the texture library, the material system), loaded by the front DLLs and by the module below
set SDK=..\sdk2013\mp\src
call "%~dp0build-render.cmd" || (echo build-render.cmd failed & exit /b 1)
rem the drop-in shaderapidx9.dll for the redirect loader (docs/shaderapi-d3d12.md): a front over g64render.dll; it ships in gthruster64\bin\win64
if not exist obj\sa12 mkdir obj\sa12
call "%~dp0uptodate.cmd" obj\sa12\shaderapidx9.dll && goto sa12_built
cl /nologo /LD /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /Zi /Fdobj\sa12\shaderapidx9_c.pdb /Foobj\sa12\ sa12\shaderapidx9_dll.cpp render\render_link.cpp /Feobj\sa12\shaderapidx9.dll /link /DEBUG /OPT:REF /OPT:ICF /PDB:obj\sa12\shaderapidx9.pdb obj\g64render.lib delayimp.lib /DELAYLOAD:g64render.dll user32.lib advapi32.lib >nul || (echo shaderapidx9_dll.cpp failed & exit /b 1)
:sa12_built
if exist ..\dist (if not exist ..\dist\bin\win64 mkdir ..\dist\bin\win64)
if exist ..\dist copy /y obj\sa12\shaderapidx9.dll ..\dist\bin\win64\ >nul
if exist ..\dist copy /y obj\sa12\shaderapidx9.pdb ..\dist\bin\win64\ >nul
if exist ..\dist copy /y obj\g64render.dll ..\dist\bin\win64\ >nul
if exist ..\dist copy /y obj\g64render.pdb ..\dist\bin\win64\ >nul
if exist ..\dist copy /y obj\g64stream.dll ..\dist\bin\win64\ >nul
if exist ..\dist copy /y obj\g64stream.pdb ..\dist\bin\win64\ >nul
rem g64dlaa.dll (DLAA) beside the renderer, with NVIDIA's nvngx_dlss.dll: only where NVIDIA's DLSS SDK is in third_party
call "%~dp0build-dlaa.cmd" || (echo build-dlaa.cmd failed & exit /b 1)
if exist ..\dist if exist obj\g64dlaa.dll for %%f in (obj\g64dlaa.dll obj\g64dlaa.pdb obj\nvngx_dlss.dll) do copy /y %%f ..\dist\bin\win64\ >nul
rem g64fsr.dll (FSR) beside the renderer, with AMD's two DLLs: only where AMD's FSR SDK is in third_party
call "%~dp0build-fsr.cmd" || (echo build-fsr.cmd failed & exit /b 1)
if exist ..\dist if exist obj\g64fsr.dll for %%f in (obj\g64fsr.dll obj\g64fsr.pdb obj\amd_fidelityfx_loader_dx12.dll obj\amd_fidelityfx_upscaler_dx12.dll) do copy /y %%f ..\dist\bin\win64\ >nul
rem g64framegen.dll (generated frames) likewise, with AMD's loader and frame generation DLLs
call "%~dp0build-framegen.cmd" || (echo build-framegen.cmd failed & exit /b 1)
if exist ..\dist if exist obj\g64framegen.dll for %%f in (obj\g64framegen.dll obj\g64framegen.pdb obj\amd_fidelityfx_loader_dx12.dll obj\amd_fidelityfx_framegeneration_dx12.dll) do copy /y %%f ..\dist\bin\win64\ >nul
rem a running game keeps the core loaded (it is pinned): rename it aside, as the module below
if exist ..\dist\gthruster64_core.dll (copy /y obj\gthruster64_core.dll ..\dist\ >nul 2>&1 || move /y ..\dist\gthruster64_core.dll ..\dist\gthruster64_core-locked.dll >nul)
if exist ..\dist copy /y obj\gthruster64_core.dll ..\dist\ >nul
if exist ..\bin\Release\net10.0-windows copy /y obj\gthruster64_core.dll ..\bin\Release\net10.0-windows\ >nul
rem symbols (gthruster64-ingame.pdb) so CPU captures name the module's functions; the code is unchanged (/OPT:REF,ICF as without /DEBUG)
call "%~dp0uptodate.cmd" obj\gthruster64-ingame.dll && goto module_built
cl /nologo /LD /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /Zi /Fdobj\gthruster64_c.pdb /I%SDK%\utils\lzma\C /Foobj\ gthruster64_dll.cpp newvm.cpp luacost.cpp engine\load.cpp engine\prefetch.cpp engine\frame.cpp engine\renderwait.cpp engine\passjobs.cpp session\recorder.cpp render\render_link.cpp obj\thunk.obj obj\ticksite.obj obj\LzmaDec.obj obj\luajit\src\lua51.lib /Feobj\gthruster64-ingame.dll /link /DEBUG /OPT:REF /OPT:ICF /PDB:obj\gthruster64-ingame.pdb obj\g64render.lib delayimp.lib /DELAYLOAD:g64render.dll advapi32.lib user32.lib synchronization.lib || exit /b 1
:module_built
rem a game that loaded the module directly keeps it locked: rename it aside (allowed while loaded)
if exist ..\dist\gthruster64-ingame.dll (copy /y obj\gthruster64-ingame.dll ..\dist\ >nul 2>&1 || move /y ..\dist\gthruster64-ingame.dll ..\dist\gthruster64-ingame-locked.dll >nul)
if exist ..\dist copy /y obj\gthruster64-ingame.dll ..\dist\ >nul
if exist ..\dist copy /y obj\gthruster64-ingame.pdb ..\dist\ >nul
if exist ..\bin\Release\net10.0-windows (copy /y obj\gthruster64-ingame.dll ..\bin\Release\net10.0-windows\ >nul & copy /y obj\gthruster64-ingame.pdb ..\bin\Release\net10.0-windows\ >nul)
rem the launcher Steam starts through Garry's Mod's launch option (docs/distribution.md)
call "%~dp0uptodate.cmd" obj\gthruster64-launcher.exe || cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DUNICODE /D_UNICODE /Foobj\ launcher\launcher.cpp /Feobj\gthruster64-launcher.exe /link /SUBSYSTEM:WINDOWS >nul || (echo launcher.cpp failed & exit /b 1)
if exist ..\dist copy /y obj\gthruster64-launcher.exe ..\dist\ >nul
rem the other replacement DLLs (redirect.h): filesystem_stdio, datacache, studiorender and the materialsystem front
call "%~dp0build-fs.cmd" dll || (echo build-fs.cmd failed & exit /b 1)
call "%~dp0build-dc.cmd" dll || (echo build-dc.cmd failed & exit /b 1)
call "%~dp0build-sr.cmd" dll || (echo build-sr.cmd failed & exit /b 1)
set G64_RENDER_BUILT=1
call "%~dp0build-matsystem.cmd" || (echo build-matsystem.cmd failed & exit /b 1)
if exist ..\dist for %%f in (obj\fs\filesystem_stdio obj\dc\datacache obj\sr\studiorender) do (copy /y %%f.dll ..\dist\bin\win64\ >nul & copy /y %%f.pdb ..\dist\bin\win64\ >nul)
if exist ..\dist copy /y obj\matsystem\materialsystem.dll ..\dist\bin\win64\ >nul
echo built obj\gthruster64-ingame.dll
exit /b 0
