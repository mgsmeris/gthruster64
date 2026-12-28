@echo off
rem Builds the offline tests: obj\selftest.exe, obj\d3dtest.exe, obj\shadertest.exe, obj\shadereq.exe, obj\d12test.exe, obj\sa12test.exe, obj\sa12dlltest.exe (needs build.cmd's obj\sa12\shaderapidx9.dll), obj\vcstest.exe, obj\launchertest.exe, obj\telemetrytest.exe, obj\profilertest.exe, obj\allocbench.exe, obj\coretest.exe, obj\engineframetest.exe, obj\posebufferstest.exe, obj\packetstest.exe, obj\lightmarkstest.exe, obj\weaponfieldstest.exe, obj\entitywalktest.exe, obj\farviewtest.exe, obj\videooptionstest.exe, obj\loadtest.exe, obj\redirecttest.exe, obj\propambienttest.exe, obj\memstattest.exe, obj\spawnmenutest.exe, obj\steamprogresstest.exe, obj\fontcachetest.exe, obj\propdrawtest.exe, obj\proprelighttest.exe and obj\luaccalltest.exe.
setlocal
call "%~dp0vcenv.cmd" || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
cl /nologo /O2 /EHsc /std:c++20 /MT /Foobj\ selftest.cpp /Feobj\selftest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ d3dtest.cpp /Feobj\d3dtest.exe user32.lib || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ shadertest.cpp /Feobj\shadertest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ shadereq.cpp /Feobj\shadereq.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ d12test.cpp /Feobj\d12test.exe || exit /b 1
set SDK=..\sdk2013\mp\src
set SA=/nologo /O2 /EHsc /std:c++17 /W3 /wd4267 /MT /DNDEBUG /DWIN32 /D_WIN32 /DPLATFORM_64BITS /DCOMPILER_MSVC /DCOMPILER_MSVC64 /D_WINDOWS /Isa12\gmod /Isdkfix /I%SDK%\public /I%SDK%\public\tier0 /I%SDK%\public\tier1 /I%SDK%\common /I%SDK%\materialsystem
cl /nologo /c /O2 /MT /D_7ZIP_ST /Foobj\LzmaDec.obj %SDK%\utils\lzma\C\LzmaDec.c >nul || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /I%SDK%\utils\lzma\C /Foobj\ sa12\vcstest.cpp obj\LzmaDec.obj /Feobj\vcstest.exe || exit /b 1
cl %SA% /I%SDK%\utils\lzma\C /Foobj\ sa12\sa12test.cpp sa12\shaderapi12.cpp obj\LzmaDec.obj /Feobj\sa12test.exe user32.lib || exit /b 1
cl /nologo /c /O2 /MT /D_7ZIP_ST /Foobj\ %SDK%\utils\lzma\C\LzmaEnc.c %SDK%\utils\lzma\C\LzFind.c %SDK%\utils\lzma\C\Alloc.c %SDK%\utils\lzma\C\LzmaLib.c >nul || exit /b 1
ml64 /nologo /c /Foobj\ticksite.obj engine\ticksite.asm >nul || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /I%SDK%\utils\lzma\C /Foobj\ engine\loadtest.cpp engine\load.cpp engine\prefetch.cpp obj\ticksite.obj obj\LzmaDec.obj obj\LzmaEnc.obj obj\LzFind.obj obj\Alloc.obj obj\LzmaLib.obj /Feobj\loadtest.exe user32.lib || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /MT /Foobj\ allocbench.cpp /Feobj\allocbench.exe || exit /b 1
cl %SA% /Foobj\ sa12\sa12dlltest.cpp /Feobj\sa12dlltest.exe user32.lib || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ launcher\launchertest.cpp /Feobj\launchertest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ telemetrytest.cpp /Feobj\telemetrytest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ profilertest.cpp /Feobj\profilertest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Icore /Foobj\ core\coretest.cpp /Feobj\coretest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ farviewtest.cpp sr\lod.cpp /Feobj\farviewtest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ propdrawtest.cpp /Feobj\propdrawtest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ videooptionstest.cpp /Feobj\videooptionstest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ voxelbitstest.cpp /Feobj\voxelbitstest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ engine\frametest.cpp engine\frame.cpp engine\renderwait.cpp engine\passjobs.cpp /Feobj\engineframetest.exe synchronization.lib || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ engine\posebufferstest.cpp /Feobj\posebufferstest.exe || exit /b 1
cl /nologo /LD /MT /DFAKE_WHICH=1 /Foobj\redirectfake1.obj redirectfake.cpp /Feobj\redirectfake-stock.dll >nul || exit /b 1
cl /nologo /LD /MT /DFAKE_WHICH=2 /Foobj\redirectfake2.obj redirectfake.cpp /Feobj\redirectfake-ours.dll >nul || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ redirecttest.cpp /Feobj\redirecttest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ engine\packetstest.cpp /Feobj\packetstest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ engine\entitywalktest.cpp /Feobj\entitywalktest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ engine\lightmarkstest.cpp /Feobj\lightmarkstest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ memstattest.cpp /Feobj\memstattest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ propambienttest.cpp /Feobj\propambienttest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ spawnmenutest.cpp /Feobj\spawnmenutest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ steamprogresstest.cpp /Feobj\steamprogresstest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ fontcachetest.cpp /Feobj\fontcachetest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ proprelighttest.cpp /Feobj\proprelighttest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ session\sessiontest.cpp session\recorder.cpp /Feobj\sessiontest.exe advapi32.lib user32.lib || exit /b 1
rem luaccalltest and weaponfieldstest run on GMod's Lua VM and, with "newvm", on ours
call "%~dp0build-luajit.cmd" || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ luaccalltest.cpp obj\luajit\src\lua51.lib /Feobj\luaccalltest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ engine\weaponfieldstest.cpp obj\luajit\src\lua51.lib /Feobj\weaponfieldstest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ session\luasessiontest.cpp session\recorder.cpp luacost.cpp obj\luajit\src\lua51.lib /Feobj\luasessiontest.exe advapi32.lib || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ session\costtest.cpp session\recorder.cpp luacost.cpp obj\luajit\src\lua51.lib /Feobj\costtest.exe advapi32.lib || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ session\sessionexample.cpp session\recorder.cpp /Feobj\sessionexample.exe advapi32.lib || exit /b 1
echo built tests
