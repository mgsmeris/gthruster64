@echo off
rem Runs the offline tests that build-tests.cmd built, one line each: PASS, FAIL or SKIPPED (run-tests.ps1). The outputs are in obj\test-logs.
rem Errorlevel 0 only when no test failed and none is missing.
rem   run-tests.cmd                      all tests, next to an installed Garry's Mod; package.cmd asks for this pass
rem   run-tests.cmd nogame               the tests that need neither the game nor a graphics card (the GitHub build)
rem   run-tests.cmd <test> [<test> ...]  only these, for example "run-tests.cmd selftest moduletest"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0run-tests.ps1" %*
exit /b %errorlevel%
