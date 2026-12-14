@echo off
rem Builds the offline tests: obj\selftest.exe, obj\d3dtest.exe, obj\shadertest.exe, obj\shadereq.exe, obj\d12test.exe and obj\allocbench.exe.
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
cl /nologo /O2 /EHsc /std:c++20 /MT /Foobj\ selftest.cpp /Feobj\selftest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ d3dtest.cpp /Feobj\d3dtest.exe user32.lib || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ shadertest.cpp /Feobj\shadertest.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ shadereq.cpp /Feobj\shadereq.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Foobj\ d12test.cpp /Feobj\d12test.exe || exit /b 1
cl /nologo /O2 /EHsc /std:c++20 /MT /Foobj\ allocbench.cpp /Feobj\allocbench.exe || exit /b 1
echo built tests
