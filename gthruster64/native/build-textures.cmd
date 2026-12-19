@echo off
rem Builds the texture library's test (obj\texturetest.exe) from render\textures, the filesystem's pack reader (fs\) and the core's job scheduler (core\).
rem Run it with "obj\texturetest.exe" afterwards; pass --asan to this script to build with AddressSanitizer into obj\texturetest-asan.exe.
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
call "%~dp0build-stream.cmd" dll || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
if not exist obj\tex mkdir obj\tex
set TEX_SOURCES=render\textures\image_format.cpp render\textures\vtf_file.cpp render\textures\pixel_convert.cpp render\textures\gpu_texture.cpp render\textures\gpu_upload.cpp render\textures\texture.cpp render\textures\texture_special.cpp render\textures\scratch_vtf.cpp render\textures\gmod_texture.cpp
set FS_SOURCES=fs\io.cpp fs\vpk.cpp fs\pack.cpp fs\path.cpp fs\file.cpp fs\file_system.cpp fs\file_ops.cpp fs\memory_files.cpp fs\search_paths.cpp fs\gma.cpp fs\whitelist.cpp fs\bsp_pack.cpp fs\report.cpp fs\async.cpp
set LZMA=..\..\sdk2013\mp\src\utils\lzma\C
if not exist obj\LzmaDec.obj cl /nologo /c /O2 /MT /D_7ZIP_ST /Foobj\LzmaDec.obj %LZMA%\LzmaDec.c >nul || exit /b 1
set FLAGS=/nologo /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /DNOMINMAX /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS
set OUT=obj\texturetest.exe
set EXTRA=
if "%1"=="--asan" (
    set EXTRA=/fsanitize=address /Zi
    set OUT=obj\texturetest-asan.exe
)
cl %FLAGS% %EXTRA% /Ifs /Icore /I%LZMA% /Foobj\tex\ %TEX_SOURCES% %FS_SOURCES% core\g64core.cpp render\textures\texturetest.cpp obj\LzmaDec.obj /Fe%OUT% /link d3d12.lib dxgi.lib d3dcompiler.lib synchronization.lib user32.lib || exit /b 1
echo built %OUT%
