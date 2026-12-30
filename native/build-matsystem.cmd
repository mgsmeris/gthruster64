@echo off
rem Builds materialsystem.dll (obj\matsystem\materialsystem.dll): the thin front with the stock name and exports, which forwards to g64render.dll
rem (build-render.cmd, built first). Needs sdk2013 beside the repository. With "test" it also builds and runs obj\matsystemtest.exe in the three render
rem modes; "testexe" only builds it and the programs beside it. The test loads the front, which loads obj\g64render.dll from its parent folder.
setlocal
call "%~dp0vcenv.cmd" || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
if not exist obj\matsystem mkdir obj\matsystem
if not exist obj\matsystem\test mkdir obj\matsystem\test
rem build.cmd has just built g64render.dll and sets G64_RENDER_BUILT.
if not defined G64_RENDER_BUILT call "%~dp0build-render.cmd" || exit /b 1
set SDK=..\sdk2013\mp\src
set SDKINC=/Isa12\gmod /Isdkfix /I%SDK%\utils\lzma\C /I%SDK%\public /I%SDK%\public\tier0 /I%SDK%\public\tier1 /I%SDK%\common /I%SDK%\materialsystem
set DEFS=/DNDEBUG /DNOMINMAX /DWIN32 /D_WIN32 /DPLATFORM_64BITS /DCOMPILER_MSVC /DCOMPILER_MSVC64 /D_WINDOWS /D_CRT_SECURE_NO_WARNINGS
call "%~dp0gen-tested-builds.cmd" || exit /b 1
call "%~dp0uptodate.cmd" obj\matsystem\materialsystem.dll && goto front_built
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /Foobj\matsystem\ /LD matsys\front_main.cpp render\render_link.cpp /Feobj\matsystem\materialsystem.dll /link /OPT:REF /OPT:ICF obj\g64render.lib delayimp.lib /DELAYLOAD:g64render.dll || exit /b 1
echo built materialsystem.dll
:front_built
if /i "%1"=="test" set BUILDTEST=1
if /i "%1"=="testexe" set BUILDTEST=1
if defined BUILDTEST if not defined GAMESDK_OBJECTS call "%~dp0build-gamesdk.cmd" || exit /b 1
if defined BUILDTEST cl /nologo /O2 /EHsc /std:c++20 /W3 /wd4267 /wd4244 /MT %DEFS% %SDKINC% /I. /Imatsys /Ifs /Foobj\matsystem\test\ matsys\matsystemtest.cpp gamesdk\convar.cpp fs\io.cpp fs\report.cpp fs\vpk.cpp fs\pack.cpp fs\path.cpp %GAMESDK_OBJECTS% /Feobj\matsystemtest.exe /link /LIBPATH:obj\gamesdk tier0.lib vstdlib.lib user32.lib || exit /b 1
if defined BUILDTEST cl /nologo /O2 /EHsc /std:c++20 /W3 /wd4267 /wd4244 /MT %DEFS% %SDKINC% /I. /Imatsys /Isr /Ifs /Foobj\matsystem\test\ matsys\studiotest.cpp sr\context_stream.cpp sr\stock_services.cpp sr\vertex_format.cpp sr\flex.cpp fs\io.cpp fs\report.cpp fs\vpk.cpp fs\pack.cpp fs\path.cpp %GAMESDK_OBJECTS% /Feobj\studiotest.exe /link /LIBPATH:obj\gamesdk tier0.lib vstdlib.lib user32.lib || exit /b 1
if defined BUILDTEST cl /nologo /O2 /EHsc /std:c++20 /W3 /wd4267 /wd4244 /MT %DEFS% %SDKINC% /I. /Imatsys /Isr /Ifs /Foobj\matsystem\test\ matsys\moduletest.cpp gamesdk\convar.cpp sr\corpus.cpp sr\mdl_view.cpp fs\io.cpp fs\report.cpp fs\vpk.cpp fs\pack.cpp fs\path.cpp %GAMESDK_OBJECTS% /Feobj\moduletest.exe /link /LIBPATH:obj\gamesdk tier0.lib vstdlib.lib user32.lib || exit /b 1
if defined BUILDTEST cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\matsystem\test\ matsys\layouttest.cpp matsys\game_layout.cpp /Feobj\layouttest.exe || exit /b 1
if defined BUILDTEST cl /nologo /O2 /EHsc /std:c++17 /W4 /MT /Foobj\matsystem\test\ render\occluder_pyramid_test.cpp /Feobj\occluderpyramidtest.exe || exit /b 1
if defined BUILDTEST cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\matsystem\test\ render\software_occluders_test.cpp /Feobj\softwareoccludertest.exe || exit /b 1
rem The test exe imports tier0 and vstdlib like the DLLs do; they are the game's.
if not defined GMOD_BIN set GMOD_BIN=C:\Program Files (x86)\Steam\steamapps\common\GarrysMod\bin\win64
set PATH=%GMOD_BIN%;%PATH%
if /i "%1"=="test" (
  obj\layouttest.exe || exit /b 1
  obj\occluderpyramidtest.exe || exit /b 1
  obj\softwareoccludertest.exe || exit /b 1
  obj\matsystemtest.exe 0 || exit /b 1
  obj\matsystemtest.exe 1 || exit /b 1
  obj\matsystemtest.exe 2 || exit /b 1
  obj\studiotest.exe 1 || exit /b 1
  obj\studiotest.exe 2 || exit /b 1
  obj\moduletest.exe 0 || exit /b 1
  obj\moduletest.exe 1 || exit /b 1
  obj\moduletest.exe 2 || exit /b 1
  rem our studiorender.dll and filesystem_stdio.dll, which other scripts build
  if not exist obj\sr\studiorender.dll (call "%~dp0build-sr.cmd" dll || exit /b 1)
  if not exist obj\fs\filesystem_stdio.dll (call "%~dp0build-fs.cmd" dll || exit /b 1)
  obj\moduletest.exe 1 studio=ours decals=1 || exit /b 1
  obj\moduletest.exe 2 studio=ours decals=1 || exit /b 1
  if exist obj\sa12\shaderapidx9.dll (obj\moduletest.exe 2 system=game studio=ours files=game decals=1 || exit /b 1)
  obj\moduletest.exe 1 studio=ours files=game shadows=1 || exit /b 1
  obj\moduletest.exe 2 studio=ours files=game shadows=1 quality=soft,reversed map=2048 || exit /b 1
  obj\moduletest.exe 1 studio=ours || exit /b 1
  obj\moduletest.exe 2 studio=ours files=ours || exit /b 1
  obj\moduletest.exe 2 studio=ours files=game || exit /b 1
  obj\moduletest.exe 2 studio=game files=ours || exit /b 1
  if exist obj\sa12\shaderapidx9.dll (obj\moduletest.exe 2 system=game files=ours || exit /b 1)
)
