@echo off
rem Builds the conformance harness: obj\conformtest.exe (replay against a DLL) and obj\conformselftest.exe (harness self test), then runs the self test.
rem With the argument "testexe" only builds (build-tests.cmd).
setlocal
call "%~dp0vcenv.cmd" || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
ml64 /nologo /c /Foobj\conform_thunks.obj conform\thunks.asm || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /D_CRT_SECURE_NO_WARNINGS /Iconform /Foobj\ conform\fsreplay.cpp obj\conform_thunks.obj /Feobj\conformtest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /D_CRT_SECURE_NO_WARNINGS /Iconform /Foobj\ conform\conformselftest.cpp obj\conform_thunks.obj /Feobj\conformselftest.exe || exit /b 1
echo built conform
if /i "%1"=="testexe" exit /b 0
obj\conformselftest.exe || exit /b 1
