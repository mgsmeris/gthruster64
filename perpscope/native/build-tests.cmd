@echo off
rem Builds the offline tests: obj\selftest.exe and obj\allocbench.exe.
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
cl /nologo /O2 /EHsc /std:c++20 /MT /Foobj\ selftest.cpp /Feobj\selftest.exe >nul || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /MT /Foobj\ allocbench.cpp /Feobj\allocbench.exe >nul || exit /b 1
echo built tests
