@echo off
rem Builds the offline tests into obj; run-tests.cmd runs them. Run build.cmd first: the tests load its DLLs.
rem   build-tests.cmd          all of them, those of the DLLs' own build scripts included
rem   build-tests.cmd nogame   without the scripts whose tests need the game (the GitHub build)
if not "%~1"=="" if /i not "%~1"=="nogame" (echo usage: build-tests.cmd [nogame]& exit /b 1)
setlocal
call "%~dp0vcenv.cmd" || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
call "%~dp0build-luajit.cmd" || exit /b 1
call "%~dp0gen-tested-builds.cmd" || exit /b 1
rem run-tests.cmd compares the programs and the sources with the time of this file: a build that stopped half way does not count
>obj\tests.stamp echo build-tests.cmd || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /MT /Foobj\ selftest.cpp /Feobj\selftest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ shadertest.cpp /Feobj\shadertest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ shadereq.cpp /Feobj\shadereq.exe || exit /b 1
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
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ matsys\generated_frame_limit_test.cpp /Feobj\generatedframelimittest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ render\frame_generation_policy_test.cpp /Feobj\framegenpolicytest.exe || exit /b 1
if exist ..\third_party\amd-fsr\framegeneration\include\ffx_framegeneration.h (cl /nologo /O2 /EHsc /std:c++20 /W4 /external:W0 /MT /DNDEBUG /DNOMINMAX /DWIN32_LEAN_AND_MEAN /D_WINDOWS /external:I..\third_party\amd-fsr\api\include /external:I..\third_party\amd-fsr\framegeneration\include /Foobj\ framegen\framegenmoduletest.cpp /Feobj\framegenmoduletest.exe || exit /b 1)
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ voxelbitstest.cpp /Feobj\voxelbitstest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ engine\frametest.cpp engine\frame.cpp engine\renderwait.cpp engine\passjobs.cpp /Feobj\engineframetest.exe synchronization.lib || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ engine\posebufferstest.cpp /Feobj\posebufferstest.exe || exit /b 1
cl /nologo /LD /MT /DFAKE_WHICH=1 /Foobj\redirectfake1.obj redirectfake.cpp /Feobj\redirectfake-stock.dll >nul || exit /b 1
cl /nologo /LD /MT /DFAKE_WHICH=2 /Foobj\redirectfake2.obj redirectfake.cpp /Feobj\redirectfake-ours.dll >nul || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ redirecttest.cpp /Feobj\redirecttest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ engine\packetstest.cpp /Feobj\packetstest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ engine\packetreadertest.cpp /Feobj\packetreadertest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ engine\sqlfilestest.cpp /Feobj\sqlfilestest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ engine\entitywalktest.cpp /Feobj\entitywalktest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ engine\predictioncopytest.cpp /Feobj\predictioncopytest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ engine\sequencetest.cpp /Feobj\sequencetest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ engine\lightmarkstest.cpp /Feobj\lightmarkstest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ engine\lightblockstest.cpp /Feobj\lightblockstest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ engine\lightmapteamtest.cpp /Feobj\lightmapteamtest.exe /link synchronization.lib || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ engine\lightcachetest.cpp /Feobj\lightcachetest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ engine\depthfilltest.cpp /Feobj\depthfilltest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ engine\treewalkstest.cpp /Feobj\treewalkstest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ engine\leafsystemtest.cpp /Feobj\leafsystemtest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ engine\shadowcuttest.cpp /Feobj\shadowcuttest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ memstattest.cpp /Feobj\memstattest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ propambienttest.cpp /Feobj\propambienttest.exe /link synchronization.lib || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ spawnmenutest.cpp /Feobj\spawnmenutest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ steamprogresstest.cpp /Feobj\steamprogresstest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ modelrefreshtest.cpp /Feobj\modelrefreshtest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ fontcachetest.cpp /Feobj\fontcachetest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ textdrawtest.cpp /Feobj\textdrawtest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ picturestest.cpp /Feobj\picturestest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ proprelighttest.cpp /Feobj\proprelighttest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ session\sessiontest.cpp session\recorder.cpp /Feobj\sessiontest.exe advapi32.lib user32.lib || exit /b 1
rem luaccalltest, entsfindtest and weaponfieldstest run on GMod's Lua VM and, with "newvm", on ours
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ luaccalltest.cpp obj\luajit\src\lua51.lib /Feobj\luaccalltest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ entsfindtest.cpp obj\luajit\src\lua51.lib /Feobj\entsfindtest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNOMINMAX /Foobj\ engine\weaponfieldstest.cpp obj\luajit\src\lua51.lib /Feobj\weaponfieldstest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ session\luasessiontest.cpp session\recorder.cpp luacost.cpp obj\luajit\src\lua51.lib /Feobj\luasessiontest.exe advapi32.lib || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ session\costtest.cpp session\recorder.cpp luacost.cpp obj\luajit\src\lua51.lib /Feobj\costtest.exe advapi32.lib || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ session\sessionexample.cpp session\recorder.cpp /Feobj\sessionexample.exe advapi32.lib || exit /b 1
rem the tests with a build script of their own
for %%s in (conform msconform stream queue) do call "%~dp0build-%%s.cmd" testexe || (echo build-%%s.cmd failed & exit /b 1)
if /i "%~1"=="nogame" goto tests_built
for %%s in (fs dc sr draw matsystem matsys matsys-p7 lightmap matstream) do call "%~dp0build-%%s.cmd" testexe || (echo build-%%s.cmd failed & exit /b 1)
for %%s in (textures vmdiff gcassert jitcov luacost) do call "%~dp0build-%%s.cmd" || (echo build-%%s.cmd failed & exit /b 1)
:tests_built
echo built tests
exit /b 0
