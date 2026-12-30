@echo off
rem Builds and runs the phase 4 offline test: real materials from the game's VPKs drawn through the shader binding,
rem the stock stdshader_dx9.dll and sa12 to a D3D12 render target (obj\drawtest.exe). Needs sdk2013 beside the repository.
rem With the argument "testexe" only builds (build-tests.cmd).
setlocal
call "%~dp0vcenv.cmd" || exit /b 1
call "%~dp0build-stream.cmd" dll || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
if not exist obj\draw mkdir obj\draw
set SDK=..\sdk2013\mp\src
set SDKINC=/Isa12\gmod /Isdkfix /I%SDK%\utils\lzma\C /I%SDK%\public /I%SDK%\public\tier0 /I%SDK%\public\tier1 /I%SDK%\common /I%SDK%\materialsystem
set DEFS=/DNDEBUG /DWIN32 /D_WIN32 /DPLATFORM_64BITS /DCOMPILER_MSVC /DCOMPILER_MSVC64 /D_WINDOWS /D_CRT_SECURE_NO_WARNINGS
if not exist obj\LzmaDec.obj cl /nologo /c /O2 /MT /D_7ZIP_ST /Foobj\LzmaDec.obj %SDK%\utils\lzma\C\LzmaDec.c >nul || exit /b 1
rem sa12 is C++17 and is built once per run of this script.
cl /nologo /c /O2 /EHsc /std:c++17 /W3 /wd4267 /MT %DEFS% %SDKINC% /I%SDK%\utils\lzma\C /Foobj\draw\shaderapi12.obj sa12\shaderapi12.cpp || exit /b 1
set MS=matsys\names.cpp matsys\vmt_parse.cpp matsys\vmt_patch.cpp matsys\diag.cpp matsys\material_var.cpp matsys\material.cpp matsys\material_dict.cpp matsys\material_loader.cpp matsys\material_proxies.cpp matsys\shader_dll.cpp matsys\shader_system.cpp matsys\immediate_context.cpp matsys\lightmaps.cpp matsys\lightmap_convert.cpp matsys\shader_util.cpp matsys\render_context.cpp matsys\morph.cpp matsys\morph_renderer.cpp matsys\var_block.cpp matsys\clear_buffer_quad.cpp matsys\frame_buffer.cpp matsys\render_queue.cpp matsys\queued_mesh.cpp matsys\queued_dynamic_buffers.cpp matsys\queued_context.cpp matsys\lightmap_layout.cpp matsys\lightmap_system.cpp matsys\parallel_draws.cpp matsys\occluded_props.cpp matsys\software_occlusion.cpp matsys\far_impostors.cpp
set FS=fs\io.cpp fs\vpk.cpp fs\pack.cpp fs\path.cpp fs\file.cpp fs\file_system.cpp fs\file_ops.cpp fs\held_files.cpp fs\memory_files.cpp fs\dir_cache.cpp fs\search_paths.cpp fs\gma.cpp fs\whitelist.cpp fs\bsp_pack.cpp fs\report.cpp fs\async.cpp
rem The texture library and the code that wires it in do not use the SDK headers; they are built with the library's own flags.
if not exist obj\drawtex mkdir obj\drawtex
set TEX=render\textures\image_format.cpp render\textures\vtf_file.cpp render\textures\pixel_convert.cpp render\textures\gpu_texture.cpp render\textures\gpu_upload.cpp render\textures\texture.cpp render\textures\texture_special.cpp render\textures\scratch_vtf.cpp render\textures\gmod_texture.cpp matsys\texture_services.cpp matsys\texture_stack.cpp
cl /nologo /c /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /DNOMINMAX /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS /I. /Imatsys /Ifs /Icore /Foobj\drawtex\ %TEX% core\g64core.cpp || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W3 /wd4267 /wd4244 /MT %DEFS% %SDKINC% /I. /Imatsys /Ifs /Foobj\draw\ matsys\drawtest.cpp %MS% %FS% obj\draw\shaderapi12.obj obj\LzmaDec.obj obj\drawtex\*.obj /Feobj\drawtest.exe /link /MAP:obj\drawtest.map user32.lib synchronization.lib d3d12.lib dxgi.lib || exit /b 1
echo built drawtest
if /i "%1"=="testexe" exit /b 0
obj\drawtest.exe %* || exit /b 1
obj\drawtest.exe --bare
