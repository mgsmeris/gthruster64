@echo off
rem Builds LuaJIT 2.1 (third_party\luajit, pinned in third_party\luajit.commit) as a static
rem x64 GC64 library in obj\luajit, from a copy, with FFI off (luajit-msvcbuild.bat).
rem Called by every build that links the library: it rebuilds only when the sources differ from
rem those of the last build. A test linked against a library from older sources tests the old VM.
setlocal
rem msvcbuild runs its helper tools from the current folder
set NoDefaultCurrentDirectoryInExePath=
cd /d "%~dp0"
if not exist obj mkdir obj
rem the sources: a SHA-256 and the path of every file of third_party\luajit, of our msvcbuild.bat and of this file (its build arguments)
powershell -NoProfile -Command "$root = (Resolve-Path ..\third_party\luajit).Path; $list = foreach ($f in Get-ChildItem $root -Recurse -File | Sort-Object FullName) { (Get-FileHash -Algorithm SHA256 $f.FullName).Hash + ' ' + $f.FullName.Substring($root.Length) }; $list += (Get-FileHash -Algorithm SHA256 luajit-msvcbuild.bat).Hash + ' luajit-msvcbuild.bat'; $list += (Get-FileHash -Algorithm SHA256 build-luajit.cmd).Hash + ' build-luajit.cmd'; [IO.File]::WriteAllLines('obj\luajit-sources.txt', $list)" || exit /b 1
if exist obj\luajit\src\lua51.lib fc obj\luajit-sources.txt obj\luajit\sources.txt >nul 2>&1 && (
    del obj\luajit-sources.txt
    echo obj\luajit\src\lua51.lib is up to date
    exit /b 0
)
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if exist obj\luajit rmdir /s /q obj\luajit
xcopy /e /i /q ..\third_party\luajit obj\luajit >nul || exit /b 1
copy /y luajit-msvcbuild.bat obj\luajit\src\msvcbuild.bat >nul || exit /b 1
pushd obj\luajit\src
call .\msvcbuild.bat static || (popd & exit /b 1)
popd
move /y obj\luajit-sources.txt obj\luajit\sources.txt >nul || exit /b 1
echo built obj\luajit\src\lua51.lib
