@echo off
rem Builds LuaJIT 2.1 (third_party\luajit, pinned in third_party\luajit.commit) as a static
rem x64 GC64 library in obj\luajit, from a copy, with FFI off (luajit-msvcbuild.bat).
setlocal
rem msvcbuild runs its helper tools from the current folder
set NoDefaultCurrentDirectoryInExePath=
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if exist obj\luajit rmdir /s /q obj\luajit
xcopy /e /i /q ..\third_party\luajit obj\luajit >nul || exit /b 1
copy /y luajit-msvcbuild.bat obj\luajit\src\msvcbuild.bat >nul || exit /b 1
cd obj\luajit\src
call .\msvcbuild.bat static || exit /b 1
echo built obj\luajit\src\lua51.lib
