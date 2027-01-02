@echo off
rem Builds g64fsr.dll (obj\g64fsr.dll): AMD FSR as an anti-aliasing method of the renderer (fsr\g64fsr.cpp behind
rem sa12\aa_module.h), and puts AMD's loader and upscaler DLLs beside it (the offline tests in obj load them from there).
rem Needs AMD's FSR SDK (github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK, the contents of Kits\FidelityFX) in
rem ..\third_party\amd-fsr, which is not in the repository: without it nothing is built, and the renderer offers no FSR.
rem Called by build.cmd.
setlocal
call "%~dp0vcenv.cmd" || exit /b 1
cd /d "%~dp0"
set FSR_SDK=..\third_party\amd-fsr
if not exist %FSR_SDK%\upscalers\include\ffx_upscale.h exit /b 0
if not exist obj\fsr mkdir obj\fsr
rem the GitHub build has the headers only: its tests do not run FSR
if exist %FSR_SDK%\signedbin for %%f in (loader upscaler) do copy /y %FSR_SDK%\signedbin\amd_fidelityfx_%%f_dx12.dll obj\ >nul || exit /b 1
call "%~dp0uptodate.cmd" obj\g64fsr.dll && (echo g64fsr.dll is up to date& exit /b 0)
rem _WINDOWS: ffx_api_loader.h asks for it
cl /nologo /LD /O2 /EHsc /std:c++20 /W4 /external:W0 /MT /DNDEBUG /DNOMINMAX /DWIN32_LEAN_AND_MEAN /D_WINDOWS /external:I%FSR_SDK%\api\include /external:I%FSR_SDK%\upscalers\include /Zi /Fdobj\fsr\g64fsr_c.pdb /Foobj\fsr\ fsr\g64fsr.cpp /Feobj\g64fsr.dll /link /DEBUG /OPT:REF /OPT:ICF /PDB:obj\g64fsr.pdb || exit /b 1
echo built obj\g64fsr.dll
