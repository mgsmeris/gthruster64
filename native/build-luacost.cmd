@echo off
rem Builds obj\luacosttest.exe: the Lua cost recorder (luacost.h) on the new VM, without the game.
setlocal
call "%~dp0vcenv.cmd" || exit /b 1
cd /d "%~dp0"
call "%~dp0build-luajit.cmd" || exit /b 1
if not exist obj\luacost mkdir obj\luacost
cl /nologo /O2 /EHsc /std:c++20 /W4 /MT /Zi /Fdobj\luacost\luacosttest_c.pdb /Foobj\luacost\ luacosttest.cpp luacost.cpp obj\luajit\src\lua51.lib /Feobj\luacosttest.exe /link /DEBUG /INCREMENTAL:NO /PDB:obj\luacosttest.pdb || exit /b 1
echo built obj\luacosttest.exe
