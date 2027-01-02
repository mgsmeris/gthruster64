@echo off
rem Builds g64framegen.dll (obj\g64framegen.dll): AMD FSR frame generation for the renderer (framegen\g64framegen.cpp behind
rem sa12\frame_generation_api.h), and puts AMD's loader and frame generation DLLs beside it (the offline tests in obj load them from
rem there). Needs AMD's FSR SDK in ..\third_party\amd-fsr as build-fsr.cmd does, with its framegeneration folder: without it nothing
rem is built, and the renderer generates no frames. Called by build.cmd.
setlocal
call "%~dp0vcenv.cmd" || exit /b 1
cd /d "%~dp0"
set FSR_SDK=..\third_party\amd-fsr
if not exist %FSR_SDK%\framegeneration\include\ffx_framegeneration.h exit /b 0
if not exist obj\framegen mkdir obj\framegen
rem the GitHub build has the headers only: its tests do not generate frames
if exist %FSR_SDK%\signedbin for %%f in (loader framegeneration) do copy /y %FSR_SDK%\signedbin\amd_fidelityfx_%%f_dx12.dll obj\ >nul || exit /b 1
call "%~dp0uptodate.cmd" obj\g64framegen.dll && (echo g64framegen.dll is up to date& exit /b 0)
rem _WINDOWS: ffx_api_loader.h asks for it
cl /nologo /LD /O2 /EHsc /std:c++20 /W4 /external:W0 /MT /DNDEBUG /DNOMINMAX /DWIN32_LEAN_AND_MEAN /D_WINDOWS /external:I%FSR_SDK%\api\include /external:I%FSR_SDK%\framegeneration\include /Zi /Fdobj\framegen\g64framegen_c.pdb /Foobj\framegen\ framegen\g64framegen.cpp /Feobj\g64framegen.dll /link /DEBUG /OPT:REF /OPT:ICF /PDB:obj\g64framegen.pdb || exit /b 1
echo built obj\g64framegen.dll
