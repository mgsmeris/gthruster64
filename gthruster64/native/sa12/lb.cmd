@echo off
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
cd /d %~dp0
cl /nologo /EHsc /std:c++17 /MT /c /Igmod /I..\..\..\sdk2013/public /I..\..\..\sdk2013/public/tier0 /I..\..\..\sdk2013/public/tier1 /I..\..\..\sdk2013/common /I..\..\..\sdk2013/materialsystem /DWIN32 /D_WIN32 /DPLATFORM_64BITS /DCOMPILER_MSVC /DCOMPILER_MSVC64 /D_WINDOWS /DNDEBUG /d1reportAllClassLayout /Fo%TEMP%\layout.obj layout.cpp 2>&1
