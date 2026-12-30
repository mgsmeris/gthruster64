@echo off
rem Prints the class layouts of the interfaces the shader API implements (layout.cpp): lb.cmd > layout.txt
setlocal
call "%~dp0..\vcenv.cmd" || exit /b 1
cd /d "%~dp0"
set SDK=..\..\sdk2013\mp\src
cl /nologo /EHsc /std:c++17 /MT /c /Igmod /I..\sdkfix /I%SDK%\public /I%SDK%\public\tier0 /I%SDK%\public\tier1 /I%SDK%\common /I%SDK%\materialsystem /DWIN32 /D_WIN32 /DPLATFORM_64BITS /DCOMPILER_MSVC /DCOMPILER_MSVC64 /D_WINDOWS /DNDEBUG /d1reportAllClassLayout /Fo%TEMP%\layout.obj layout.cpp 2>&1
