@echo off
rem Builds g64render.dll (obj\g64render.dll and its import library obj\g64render.lib): the one D3D12 renderer of gThruster64. It holds the shader
rem API (sa12), the texture library, the material system and the code behind it, and it is the only module that makes a D3D12 device.
rem The thin fronts (materialsystem.dll, shaderapidx9.dll, studiorender.dll) and the in-game module load it by its full path (render\render_link.cpp).
rem It uses the shared core (gthruster64_core.dll, built by build-stream.cmd) and the SDK code of build-gamesdk.cmd. Needs sdk2013 beside the repository.
rem Called by build.cmd, build-matsystem.cmd and build-tests.cmd; it sets no local environment, so GAMESDK_OBJECTS stays set for the caller.
call "%~dp0vcenv.cmd" || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
if not exist obj\render mkdir obj\render
if not exist obj\render\tex mkdir obj\render\tex
set RENDER_SDK=..\sdk2013\mp\src
set RENDER_SDKINC=/Isa12\gmod /Isdkfix /I%RENDER_SDK%\utils\lzma\C /I%RENDER_SDK%\public /I%RENDER_SDK%\public\tier0 /I%RENDER_SDK%\public\tier1 /I%RENDER_SDK%\common /I%RENDER_SDK%\materialsystem
set RENDER_DEFS=/DNDEBUG /DNOMINMAX /DWIN32 /D_WIN32 /DPLATFORM_64BITS /DCOMPILER_MSVC /DCOMPILER_MSVC64 /D_WINDOWS /D_CRT_SECURE_NO_WARNINGS
if not exist obj\LzmaDec.obj cl /nologo /c /O2 /MT /D_7ZIP_ST /Foobj\LzmaDec.obj %RENDER_SDK%\utils\lzma\C\LzmaDec.c >nul || exit /b 1
call "%~dp0build-stream.cmd" dll || exit /b 1
if not defined GAMESDK_OBJECTS call "%~dp0build-gamesdk.cmd" || exit /b 1
call "%~dp0uptodate.cmd" obj\g64render.dll && (echo g64render.dll is up to date& exit /b 0)
rem sa12 is C++17.
cl /nologo /c /O2 /EHsc /std:c++17 /W3 /wd4267 /MT %RENDER_DEFS% %RENDER_SDKINC% /Zi /Fdobj\render\sa12.pdb /Foobj\render\shaderapi12.obj sa12\shaderapi12.cpp || exit /b 1
set RENDER_TEX=render\textures\image_format.cpp render\textures\vtf_file.cpp render\textures\pixel_convert.cpp render\textures\gpu_texture.cpp render\textures\gpu_upload.cpp render\textures\texture.cpp render\textures\texture_special.cpp render\textures\scratch_vtf.cpp render\textures\gmod_texture.cpp matsys\texture_services.cpp matsys\texture_stack.cpp matsys\game_files.cpp render\core_link.cpp
cl /nologo /c /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /DNOMINMAX /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS /I. /Imatsys /Ifs /Icore /Foobj\render\tex\ %RENDER_TEX% || exit /b 1
set RENDER_MS=matsys\names.cpp matsys\vmt_parse.cpp matsys\vmt_patch.cpp matsys\diag.cpp matsys\material_var.cpp matsys\material.cpp matsys\material_dict.cpp matsys\material_loader.cpp matsys\material_proxies.cpp matsys\shader_dll.cpp matsys\shader_system.cpp matsys\immediate_context.cpp matsys\lightmaps.cpp matsys\lightmap_convert.cpp matsys\shader_util.cpp matsys\render_context.cpp matsys\morph_renderer.cpp matsys\var_block.cpp matsys\clear_buffer_quad.cpp matsys\frame_buffer.cpp matsys\render_queue.cpp matsys\queued_mesh.cpp matsys\queued_dynamic_buffers.cpp matsys\queued_context.cpp matsys\lightmap_layout.cpp matsys\lightmap_system.cpp matsys\parallel_draws.cpp
set RENDER_P7=gamesdk\convar.cpp matsys\console.cpp matsys\color_correction.cpp matsys\color_correction_host.cpp matsys\morph.cpp matsys\system_tail.cpp
set RENDER_FS=fs\io.cpp fs\report.cpp fs\vpk.cpp fs\pack.cpp fs\path.cpp fs\search_paths.cpp fs\gma.cpp fs\whitelist.cpp fs\bsp_pack.cpp
set RENDER_FRONT=matsys\game_layout.cpp matsys\studio_services.cpp matsys\occluded_props.cpp matsys\software_occlusion.cpp matsys\far_impostors.cpp sr\context_stream.cpp matsys\prefetch_service.cpp matsys\system_config.cpp matsys\key_values_bridge.cpp matsys\material_system.cpp matsys\material_system_resources.cpp matsys\render_backend.cpp matsys\stub_system.cpp render\render_main.cpp render\render_options.cpp
cl /nologo /O2 /EHsc /std:c++20 /W3 /wd4267 /wd4244 /MT %RENDER_DEFS% %RENDER_SDKINC% /I. /Imatsys /Ifs /Zi /Fdobj\render\g64render_c.pdb /Foobj\render\ /LD %RENDER_FRONT% %RENDER_MS% %RENDER_P7% %RENDER_FS% obj\render\shaderapi12.obj obj\LzmaDec.obj obj\render\tex\*.obj %GAMESDK_OBJECTS% /Feobj\g64render.dll /link /DEBUG /OPT:REF /OPT:ICF /PDB:obj\g64render.pdb /DEF:render\g64render.def /LIBPATH:obj\gamesdk tier0.lib vstdlib.lib user32.lib advapi32.lib synchronization.lib d3d12.lib dxgi.lib || exit /b 1
echo built obj\g64render.dll
