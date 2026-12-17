@echo off
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist obj\chk mkdir obj\chk
cl /nologo /c /O1 /EHsc /std:c++20 /W4 /MT /DNDEBUG /DNOMINMAX /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS /I. /Imatsys /Ifs /Icore /Foobj\chk\ matsys\texture_stack.cpp matsys\texture_services.cpp matsys\game_files.cpp

