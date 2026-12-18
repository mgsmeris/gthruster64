@echo off
rem Builds obj\g64shaders.dll: lists the shader combos, compiles them with DXC into a pack, embeds the pack as a resource.
rem Builds obj\g64shaderstest.exe when called with "test".
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
set DXC=C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64\dxc.exe
if not exist obj mkdir obj
set SRC=g64shaders.cpp shader_catalog.cpp shader_sprite.cpp shader_decal_modulate.cpp shader_sky.cpp shader_spritecard.cpp shader_world_two_texture.cpp shader_water.cpp shader_refract.cpp shader_eyes.cpp shader_eye_refract.cpp shader_lightmapped.cpp shader_generic.cpp shader_generic_bump.cpp shader_generic_skin.cpp
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ tools\listcombos.cpp shader_catalog.cpp shader_sprite.cpp shader_decal_modulate.cpp shader_sky.cpp shader_spritecard.cpp shader_world_two_texture.cpp shader_water.cpp shader_refract.cpp shader_eyes.cpp shader_eye_refract.cpp shader_lightmapped.cpp shader_generic.cpp shader_generic_bump.cpp shader_generic_skin.cpp /Feobj\listcombos.exe || exit /b 1
obj\listcombos.exe > obj\combos.txt || exit /b 1
python -I tools\buildshaders.py "%DXC%" obj\combos.txt "%~dp0." obj\g64shaders.pack || exit /b 1
echo G64PACK RCDATA "obj\\g64shaders.pack"> obj\g64shaders.rc
rc /nologo /fo obj\g64shaders.res obj\g64shaders.rc || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /LD /Foobj\ %SRC% obj\g64shaders.res /Feobj\g64shaders.dll /link /NOLOGO || exit /b 1
if /i "%1"=="test" cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ test\g64shaderstest.cpp /Feobj\g64shaderstest.exe d3d12.lib dxgi.lib d3dcompiler.lib || exit /b 1
echo built g64shaders
