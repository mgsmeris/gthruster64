@echo off
rem The compiler environment of every build script: vcvars64 once per build (a nested script finds it set), and
rem CL=/MP, which cl reads from the environment, so every cl call compiles its source files on all cores.
rem No setlocal: the caller keeps what this sets.
if defined VCINSTALLDIR goto vc_ready
set "G64_VCVARS=C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
rem another edition or version, as on a GitHub runner: the newest Visual Studio with the C++ tools
if not exist "%G64_VCVARS%" for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find VC\Auxiliary\Build\vcvars64.bat`) do set "G64_VCVARS=%%i"
call "%G64_VCVARS%" >nul || exit /b 1
:vc_ready
if not defined CL set CL=/MP
exit /b 0
