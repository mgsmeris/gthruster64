@echo off
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist obj\chk mkdir obj\chk
set SDK=..\..\sdk2013\mp\src
set SDKINC=/Isa12\gmod /Isdkfix /I%SDK%\public /I%SDK%\public\tier0 /I%SDK%\public\tier1 /I%SDK%\common /I%SDK%\materialsystem
set DEFS=/DNDEBUG /DWIN32 /D_WIN32 /DPLATFORM_64BITS /DCOMPILER_MSVC /DCOMPILER_MSVC64 /D_WINDOWS /D_CRT_SECURE_NO_WARNINGS
cl /nologo /c /O1 /EHsc /std:c++20 /W3 /wd4267 /wd4244 /MT %DEFS% %SDKINC% /I. /Imatsys /Ifs /Foobj\chk\ %*
