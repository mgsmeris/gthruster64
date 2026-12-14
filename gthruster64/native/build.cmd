@echo off
rem Builds gthruster64-ingame.dll (x64, release) next to gthruster64.exe in ..\dist and ..\bin.
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist obj mkdir obj
ml64 /nologo /c /Foobj\thunk.obj thunk.asm >nul || exit /b 1
rem the new VM (lua_vm=1): LuaJIT 2.1 from build-luajit.cmd, linked in
if not exist obj\luajit\src\lua51.lib (echo run build-luajit.cmd first & exit /b 1)
cl /nologo /LD /O2 /EHsc /std:c++20 /W4 /MT /DNDEBUG /Foobj\ gthruster64_dll.cpp newvm.cpp obj\thunk.obj obj\luajit\src\lua51.lib /Feobj\gthruster64-ingame.dll /link advapi32.lib || exit /b 1
rem a game that loaded the module directly keeps it locked: rename it aside (allowed while loaded)
if exist ..\dist\gthruster64-ingame.dll (copy /y obj\gthruster64-ingame.dll ..\dist\ >nul 2>&1 || move /y ..\dist\gthruster64-ingame.dll ..\dist\gthruster64-ingame-locked.dll >nul)
if exist ..\dist copy /y obj\gthruster64-ingame.dll ..\dist\ >nul
if exist ..\bin\Release\net10.0-windows copy /y obj\gthruster64-ingame.dll ..\bin\Release\net10.0-windows\ >nul
echo built obj\gthruster64-ingame.dll
