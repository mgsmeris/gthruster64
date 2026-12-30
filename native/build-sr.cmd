@echo off
rem Builds the studiorender tests (srtest, modeltest, asynctest, srdrawtest, fronttest, triangletest, vertextest, eyeglinttest) and runs them.
rem It also builds our studiorender.dll (obj\sr\studiorender.dll); with the argument "dll" only that (build.cmd);
rem "testexe" builds everything and runs nothing (build-tests.cmd).
rem Other arguments are passed to the test (--game <folder>, --no-corpus, --models <n>).
setlocal
call "%~dp0vcenv.cmd" || exit /b 1
call "%~dp0build-stream.cmd" dll || exit /b 1
if not defined GAMESDK_OBJECTS call "%~dp0build-gamesdk.cmd" || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
if not exist obj\sr mkdir obj\sr
set SR_GMOD=/Imatsys /Isa12\gmod /Isdkfix /I..\sdk2013\mp\src\public /I..\sdk2013\mp\src\public\tier0 /I..\sdk2013\mp\src\public\tier1 /I..\sdk2013\mp\src\common /DNOMINMAX /DPLATFORM_64BITS /DCOMPILER_MSVC /DCOMPILER_MSVC64
set SR_FLAGS=/nologo /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /I. /Isr /Ifs /Foobj\sr\
call "%~dp0gen-tested-builds.cmd" || exit /b 1
call "%~dp0uptodate.cmd" obj\sr\studiorender.dll && goto sr_dll_built
cl %SR_FLAGS% %SR_GMOD% /LD sr\sr_main.cpp sr\model_files.cpp sr\ext_interface.cpp sr\stock_services.cpp sr\context_stream.cpp render\core_link.cpp %GAMESDK_OBJECTS% sr\studio_front.cpp sr\studio_cvars.cpp gamesdk\convar.cpp sr\draw_request.cpp sr\lod.cpp sr\lighting.cpp sr\eyes.cpp sr\eye_glint.cpp sr\decals.cpp sr\debug_draw.cpp sr\triangles.cpp sr\mdl_view.cpp sr\vertex_format.cpp sr\model_prepare.cpp sr\model_restrip.cpp sr\model_pack.cpp sr\model_finish.cpp sr\model_build.cpp sr\flex.cpp /Zi /Fdobj\sr\studiorender_c.pdb /Feobj\sr\studiorender.dll /link /DEBUG /OPT:REF /OPT:ICF /PDB:obj\sr\studiorender.pdb /LIBPATH:obj\gamesdk synchronization.lib tier0.lib vstdlib.lib || exit /b 1
echo built studiorender.dll
:sr_dll_built
if /i "%1"=="dll" exit /b 0
cl %SR_FLAGS% sr\srtest.cpp sr\mdl_view.cpp sr\corpus.cpp fs\vpk.cpp fs\pack.cpp fs\io.cpp fs\report.cpp fs\path.cpp /Feobj\srtest.exe /link synchronization.lib || exit /b 1
echo built sr
cl %SR_FLAGS% sr\modeltest.cpp sr\mdl_view.cpp sr\corpus.cpp sr\vertex_format.cpp sr\model_prepare.cpp sr\model_restrip.cpp sr\model_pack.cpp sr\model_finish.cpp sr\flex.cpp fs\vpk.cpp fs\pack.cpp fs\io.cpp fs\report.cpp fs\path.cpp /Feobj\modeltest.exe /link synchronization.lib || exit /b 1
echo built modeltest
cl %SR_FLAGS% sr\asynctest.cpp sr\ext_interface.cpp sr\mdl_view.cpp sr\corpus.cpp sr\vertex_format.cpp sr\model_prepare.cpp sr\model_restrip.cpp sr\model_pack.cpp sr\model_finish.cpp sr\model_build.cpp sr\flex.cpp fs\vpk.cpp fs\pack.cpp fs\io.cpp fs\report.cpp fs\path.cpp /Feobj\asynctest.exe /link synchronization.lib || exit /b 1
echo built asynctest
cl %SR_FLAGS% sr\drawtest.cpp sr\mdl_view.cpp sr\corpus.cpp sr\vertex_format.cpp sr\model_prepare.cpp sr\model_restrip.cpp sr\model_pack.cpp sr\model_finish.cpp sr\model_build.cpp sr\flex.cpp sr\lod.cpp sr\draw_request.cpp sr\eyes.cpp sr\eye_glint.cpp sr\lighting.cpp sr\decals.cpp fs\vpk.cpp fs\pack.cpp fs\io.cpp fs\report.cpp fs\path.cpp /Feobj\srdrawtest.exe /link synchronization.lib || exit /b 1
echo built srdrawtest
cl %SR_FLAGS% sr\fronttest.cpp sr\ext_interface.cpp sr\studio_front.cpp sr\studio_cvars.cpp gamesdk\convar.cpp sr\draw_request.cpp sr\lod.cpp sr\lighting.cpp sr\eyes.cpp sr\eye_glint.cpp sr\decals.cpp sr\debug_draw.cpp sr\triangles.cpp sr\mdl_view.cpp sr\corpus.cpp sr\vertex_format.cpp sr\model_prepare.cpp sr\model_restrip.cpp sr\model_pack.cpp sr\model_finish.cpp sr\model_build.cpp sr\flex.cpp fs\vpk.cpp fs\pack.cpp fs\io.cpp fs\report.cpp fs\path.cpp /Feobj\fronttest.exe /link synchronization.lib || exit /b 1
echo built fronttest
cl %SR_FLAGS% sr\triangletest.cpp sr\triangles.cpp sr\mdl_view.cpp sr\corpus.cpp sr\vertex_format.cpp sr\model_prepare.cpp sr\model_restrip.cpp sr\model_pack.cpp sr\model_finish.cpp sr\flex.cpp fs\vpk.cpp fs\pack.cpp fs\io.cpp fs\report.cpp fs\path.cpp /Feobj\triangletest.exe /link synchronization.lib || exit /b 1
echo built triangletest
cl %SR_FLAGS% sr\eyeglinttest.cpp sr\eye_glint.cpp sr\eyes.cpp sr\lighting.cpp /Feobj\eyeglinttest.exe /link synchronization.lib || exit /b 1
echo built eyeglinttest
cl %SR_FLAGS% sr\vertextest.cpp sr\vertex_format.cpp sr\mdl_view.cpp sr\corpus.cpp fs\vpk.cpp fs\pack.cpp fs\io.cpp fs\report.cpp fs\path.cpp /Feobj\vertextest.exe /link synchronization.lib || exit /b 1
echo built vertextest
if /i "%1"=="testexe" exit /b 0
obj\srtest.exe %*
if errorlevel 1 exit /b 1
obj\modeltest.exe
if errorlevel 1 exit /b 1
obj\asynctest.exe
if errorlevel 1 exit /b 1
obj\srdrawtest.exe
if errorlevel 1 exit /b 1
obj\fronttest.exe
if errorlevel 1 exit /b 1
obj\triangletest.exe
if errorlevel 1 exit /b 1
obj\vertextest.exe
if errorlevel 1 exit /b 1
obj\eyeglinttest.exe
