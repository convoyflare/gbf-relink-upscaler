@echo off
rem Builds fake_game.exe next to bin\dinput8.dll and runs it with auto-dump switched off: no pictures may be saved.
setlocal
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0.."
if not exist testrun mkdir testrun
copy /y bin\dinput8.dll testrun\ >nul
cl /nologo /std:c++17 /O2 /MT /EHsc /Foobj\fake_game_nodump.obj test\fake_game.cpp /link /OUT:testrun\fake_game.exe bin\dinput8.lib d3d11.lib || exit /b 1
del /q testrun\relink_hook.log 2>nul
rmdir /s /q testrun\relink_dumps 2>nul
set RELINK_HOOK_AUTODUMP=0
testrun\fake_game.exe
set RC=%errorlevel%
echo ===== relink_hook.log =====
type testrun\relink_hook.log
if exist testrun\relink_dumps set RC=1
findstr /l /c:"[game exited normally]" testrun\relink_hook.log >nul
if errorlevel 1 set RC=1
if not "%RC%"=="0" (echo NODUMP TEST: FAILED & exit /b 1)
echo NODUMP TEST: ALL PASSED
exit /b 0
