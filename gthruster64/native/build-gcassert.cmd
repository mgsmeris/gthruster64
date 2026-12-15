@echo off
rem Builds obj\gcassert.exe: the collector stress tests on a VM with LuaJIT's assertions on
rem (obj\luajit-assert\src\lua51.lib). Slow; not part of the module.
setlocal
set NoDefaultCurrentDirectoryInExePath=
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if exist obj\luajit-assert rmdir /s /q obj\luajit-assert
xcopy /e /i /q ..\third_party\luajit obj\luajit-assert >nul || exit /b 1
copy /y luajit-msvcbuild.bat obj\luajit-assert\src\msvcbuild.bat >nul || exit /b 1
cd obj\luajit-assert\src
set CL=/DLUA_USE_ASSERT /DLUA_USE_APICHECK
call .\msvcbuild.bat static || exit /b 1
set CL=
cd ..\..\..
cl /nologo /O2 /EHsc /std:c++20 /MT /Foobj\ gcassert.cpp obj\luajit-assert\src\lua51.lib /Feobj\gcassert.exe || exit /b 1
echo built obj\gcassert.exe
