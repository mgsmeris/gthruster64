@echo off
rem Builds and runs the phase 4 offline test: real materials from the game's VPKs drawn through the shader binding,
rem the stock stdshader_dx9.dll and sa12 to a D3D12 render target (obj\drawtest.exe). Needs sdk2013 beside the repository.
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
if not exist obj\draw mkdir obj\draw
set SDK=..\..\sdk2013\mp\src
set SDKINC=/Isa12\gmod /Isdkfix /I%SDK%\public /I%SDK%\public\tier0 /I%SDK%\public\tier1 /I%SDK%\common /I%SDK%\materialsystem
set DEFS=/DNDEBUG /DWIN32 /D_WIN32 /DPLATFORM_64BITS /DCOMPILER_MSVC /DCOMPILER_MSVC64 /D_WINDOWS /D_CRT_SECURE_NO_WARNINGS
if not exist obj\LzmaDec.obj cl /nologo /c /O2 /MT /D_7ZIP_ST /Foobj\LzmaDec.obj %SDK%\utils\lzma\C\LzmaDec.c >nul || exit /b 1
rem sa12 is C++17 and is built once per run of this script.
cl /nologo /c /O2 /EHsc /std:c++17 /W3 /wd4267 /MT %DEFS% %SDKINC% /I%SDK%\utils\lzma\C /Foobj\draw\shaderapi12.obj sa12\shaderapi12.cpp || exit /b 1
set MS=matsys\names.cpp matsys\vmt_parse.cpp matsys\vmt_patch.cpp matsys\diag.cpp matsys\material_var.cpp matsys\material.cpp matsys\material_dict.cpp matsys\shader_dll.cpp matsys\shader_system.cpp matsys\immediate_context.cpp
set FS=fs\io.cpp fs\vpk.cpp fs\path.cpp
cl /nologo /O2 /EHsc /std:c++20 /W3 /wd4267 /wd4244 /MT %DEFS% %SDKINC% /Imatsys /Ifs /Foobj\draw\ matsys\drawtest.cpp %MS% %FS% obj\draw\shaderapi12.obj obj\LzmaDec.obj /Feobj\drawtest.exe /link user32.lib synchronization.lib || exit /b 1
echo built drawtest
obj\drawtest.exe %*
