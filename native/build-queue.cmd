@echo off
rem Builds and runs the frame buffer and render queue test (obj\queuetest.exe). No GPU and no game files needed.
rem With the argument "testexe" only builds (build-tests.cmd).
setlocal
call "%~dp0vcenv.cmd" || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
if not exist obj\queue mkdir obj\queue
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /I. /Imatsys /Isa12\gmod /Isdkfix /I..\sdk2013\mp\src\public /I..\sdk2013\mp\src\public\tier0 /I..\sdk2013\mp\src\public\tier1 /I..\sdk2013\mp\src\common /DNOMINMAX /DWIN32 /DPLATFORM_64BITS /DCOMPILER_MSVC /DCOMPILER_MSVC64 /Foobj\queue\ matsys\queuetest.cpp matsys\queued_dynamic_buffers.cpp matsys\frame_buffer.cpp matsys\render_queue.cpp matsys\lightmap_layout.cpp /Feobj\queuetest.exe || exit /b 1
echo built queuetest
if /i "%1"=="testexe" exit /b 0
obj\queuetest.exe %*
