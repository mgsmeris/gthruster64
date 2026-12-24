@echo off
rem Builds g64dlaa.dll (obj\g64dlaa.dll): NVIDIA DLAA for the renderer (dlaa\g64dlaa.cpp behind sa12\aa_module.h), linked with
rem NVIDIA's NGX SDK, and puts NVIDIA's nvngx_dlss.dll beside it (the offline tests in obj load both from there).
rem Needs NVIDIA's DLSS SDK (github.com/NVIDIA/DLSS) in ..\third_party\nvidia-dlss, which is not in the repository:
rem without it nothing is built, and the renderer offers no DLAA. Called by build.cmd.
setlocal
call "%~dp0vcenv.cmd" || exit /b 1
cd /d "%~dp0"
set DLSS_SDK=..\third_party\nvidia-dlss
if not exist %DLSS_SDK%\include\nvsdk_ngx.h exit /b 0
if not exist obj\dlaa mkdir obj\dlaa
copy /y %DLSS_SDK%\lib\Windows_x86_64\rel\nvngx_dlss.dll obj\ >nul || exit /b 1
call "%~dp0uptodate.cmd" obj\g64dlaa.dll && (echo g64dlaa.dll is up to date& exit /b 0)
rem nvsdk_ngx_s.lib: NGX for the static C runtime (/MT), as every module here
cl /nologo /LD /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /DNOMINMAX /DWIN32_LEAN_AND_MEAN /I%DLSS_SDK%\include /Zi /Fdobj\dlaa\g64dlaa_c.pdb /Foobj\dlaa\ dlaa\g64dlaa.cpp /Feobj\g64dlaa.dll /link /DEBUG /OPT:REF /OPT:ICF /PDB:obj\g64dlaa.pdb /LIBPATH:%DLSS_SDK%\lib\Windows_x86_64\x64 nvsdk_ngx_s.lib advapi32.lib user32.lib || exit /b 1
echo built obj\g64dlaa.dll
