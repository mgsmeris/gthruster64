@echo off
rem Builds the conformance harness: obj\conformtest.exe (replay against a DLL) and obj\conformselftest.exe (harness self test), then runs the self test.
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
ml64 /nologo /c /Foobj\conform_thunks.obj conform\thunks.asm || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /D_CRT_SECURE_NO_WARNINGS /Iconform /Foobj\ conform\fsreplay.cpp obj\conform_thunks.obj /Feobj\conformtest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /D_CRT_SECURE_NO_WARNINGS /Iconform /Foobj\ conform\conformselftest.cpp obj\conform_thunks.obj /Feobj\conformselftest.exe || exit /b 1
echo built conform
obj\conformselftest.exe || exit /b 1
