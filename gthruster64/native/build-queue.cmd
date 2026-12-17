@echo off
rem Builds and runs the frame buffer and render queue test (obj\queuetest.exe). No GPU and no game files needed.
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
if not exist obj\queue mkdir obj\queue
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /Imatsys /Foobj\queue\ matsys\queuetest.cpp matsys\frame_buffer.cpp matsys\render_queue.cpp matsys\lightmap_layout.cpp /Feobj\queuetest.exe || exit /b 1
echo built queuetest
obj\queuetest.exe %*
