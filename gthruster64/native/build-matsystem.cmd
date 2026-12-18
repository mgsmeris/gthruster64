@echo off
rem Builds materialsystem.dll (obj\matsystem\materialsystem.dll): the material system front object over sa12, the texture library
rem and the stock shader DLLs. Needs sdk2013 beside the repository. With "test" it also builds and runs obj\matsystemtest.exe in the three render modes; "testexe" only builds it.
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
if not exist obj\matsystem mkdir obj\matsystem
set SDK=..\..\sdk2013\mp\src
set SDKINC=/Isa12\gmod /Isdkfix /I%SDK%\public /I%SDK%\public\tier0 /I%SDK%\public\tier1 /I%SDK%\common /I%SDK%\materialsystem
set DEFS=/DNDEBUG /DNOMINMAX /DWIN32 /D_WIN32 /DPLATFORM_64BITS /DCOMPILER_MSVC /DCOMPILER_MSVC64 /D_WINDOWS /D_CRT_SECURE_NO_WARNINGS
if not exist obj\LzmaDec.obj cl /nologo /c /O2 /MT /D_7ZIP_ST /Foobj\LzmaDec.obj %SDK%\utils\lzma\C\LzmaDec.c >nul || exit /b 1
cl /nologo /c /O2 /EHsc /std:c++17 /W3 /wd4267 /MT %DEFS% %SDKINC% /I%SDK%\utils\lzma\C /Foobj\matsystem\shaderapi12.obj sa12\shaderapi12.cpp || exit /b 1
if not exist obj\matsystem\tex mkdir obj\matsystem\tex
if not exist obj\matsystem\test mkdir obj\matsystem\test
set TEX=render\textures\image_format.cpp render\textures\vtf_file.cpp render\textures\pixel_convert.cpp render\textures\gpu_texture.cpp render\textures\gpu_upload.cpp render\textures\texture.cpp render\textures\texture_special.cpp render\textures\scratch_vtf.cpp render\textures\gmod_texture.cpp matsys\texture_services.cpp matsys\texture_stack.cpp matsys\game_files.cpp
cl /nologo /c /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /DNOMINMAX /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS /I. /Imatsys /Ifs /Icore /Foobj\matsystem\tex\ %TEX% core\g64core.cpp || exit /b 1
set MS=matsys\names.cpp matsys\vmt_parse.cpp matsys\vmt_patch.cpp matsys\diag.cpp matsys\material_var.cpp matsys\material.cpp matsys\material_dict.cpp matsys\material_proxies.cpp matsys\shader_dll.cpp matsys\shader_system.cpp matsys\immediate_context.cpp matsys\lightmaps.cpp matsys\lightmap_convert.cpp matsys\shader_util.cpp matsys\render_context.cpp matsys\morph_renderer.cpp matsys\var_block.cpp matsys\clear_buffer_quad.cpp matsys\frame_buffer.cpp matsys\render_queue.cpp matsys\queued_mesh.cpp matsys\queued_dynamic_buffers.cpp matsys\queued_context.cpp matsys\lightmap_layout.cpp matsys\lightmap_system.cpp
set P7=matsys\convar.cpp matsys\console.cpp matsys\color_correction.cpp matsys\color_correction_host.cpp matsys\morph.cpp matsys\system_tail.cpp
set FS=fs\io.cpp fs\vpk.cpp fs\path.cpp fs\search_paths.cpp fs\report.cpp
rem The SDK's KeyValues class and the tier1 helpers it needs (SDK license, headers kept in the sources): trees come in from and go out to the
rem game's own copy of the class. Their C allocation calls are renamed to game_heap.cpp's so that every block comes from the game's allocator;
rem the tier0 and vstdlib imports come from the .def files.
if not exist obj\matsystem\sdk mkdir obj\matsystem\sdk
lib /nologo /machine:x64 /def:matsys\tier0.def /out:obj\matsystem\tier0.lib || exit /b 1
lib /nologo /machine:x64 /def:matsys\vstdlib.def /out:obj\matsystem\vstdlib.lib || exit /b 1
set SDK_FLAGS=/nologo /O2 /EHsc /std:c++20 /W0 /MT /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /I%SDK%\public /I%SDK%\public\tier0 /I%SDK%\public\tier1 /I%SDK%\common
for %%f in (KeyValues utlbuffer strtools strtools_unicode characterset generichash) do cl %SDK_FLAGS% /Dmalloc=g64ms_malloc /Dfree=g64ms_free /Drealloc=g64ms_realloc /c /Foobj\matsystem\sdk\ %SDK%\tier1\%%f.cpp || exit /b 1
cl %SDK_FLAGS% /c /Foobj\matsystem\sdk\ matsys\sdk_support.cpp matsys\game_heap.cpp matsys\game_memory.cpp || exit /b 1
set SDK_OBJECTS=obj\matsystem\sdk\KeyValues.obj obj\matsystem\sdk\utlbuffer.obj obj\matsystem\sdk\strtools.obj obj\matsystem\sdk\strtools_unicode.obj obj\matsystem\sdk\characterset.obj obj\matsystem\sdk\generichash.obj obj\matsystem\sdk\sdk_support.obj obj\matsystem\sdk\game_heap.obj obj\matsystem\sdk\game_memory.obj
set FRONT=matsys\system_config.cpp matsys\key_values_bridge.cpp matsys\material_system.cpp matsys\material_system_resources.cpp matsys\render_backend.cpp matsys\stub_system.cpp matsys\dll_main.cpp
cl /nologo /O2 /EHsc /std:c++20 /W3 /wd4267 /wd4244 /MT %DEFS% %SDKINC% /I. /Imatsys /Ifs /Foobj\matsystem\ /LD %FRONT% %MS% %P7% %FS% obj\matsystem\shaderapi12.obj obj\LzmaDec.obj obj\matsystem\tex\*.obj %SDK_OBJECTS% /Feobj\matsystem\materialsystem.dll /link /LIBPATH:obj\matsystem tier0.lib vstdlib.lib user32.lib synchronization.lib d3d12.lib dxgi.lib || exit /b 1
echo built materialsystem.dll
if /i "%1"=="test" set BUILDTEST=1
if /i "%1"=="testexe" set BUILDTEST=1
if defined BUILDTEST cl /nologo /O2 /EHsc /std:c++20 /W3 /wd4267 /wd4244 /MT %DEFS% %SDKINC% /I. /Imatsys /Ifs /Foobj\matsystem\test\ matsys\matsystemtest.cpp fs\io.cpp fs\vpk.cpp fs\path.cpp %SDK_OBJECTS% /Feobj\matsystemtest.exe /link /LIBPATH:obj\matsystem tier0.lib vstdlib.lib user32.lib || exit /b 1
rem The test exe imports tier0 and vstdlib like the DLL does; they are the game's.
if not defined GMOD_BIN set GMOD_BIN=C:\Program Files (x86)\Steam\steamapps\common\GarrysMod\bin\win64
set PATH=%GMOD_BIN%;%PATH%
if /i "%1"=="test" (
  obj\matsystemtest.exe 0 || exit /b 1
  obj\matsystemtest.exe 1 || exit /b 1
  obj\matsystemtest.exe 2 || exit /b 1
)
