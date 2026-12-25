@echo off
rem Builds fake_game.exe next to the developer build (bin\dev\dinput8.dll: test switches on) and runs it with auto-dump enabled.
rem RELINK_TEST_BUILD=rel uses the release build (bin\dinput8.dll) instead.
setlocal
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0.."
set B=bin\dev
if /i "%RELINK_TEST_BUILD%"=="rel" set B=bin
if not exist testrun mkdir testrun
copy /y %B%\dinput8.dll testrun\ >nul
for %%f in (nvngx_dlss.dll amd_fidelityfx_loader_dx12.dll amd_fidelityfx_upscaler_dx12.dll) do copy /y %B%\%%f testrun\ >nul
cl /nologo /std:c++17 /O2 /MT /EHsc /Foobj\fake_game_test.obj test\fake_game.cpp /link /OUT:testrun\fake_game.exe %B%\dinput8.lib d3d11.lib || exit /b 1
del /q testrun\relink_hook.log 2>nul
rmdir /s /q testrun\relink_dumps 2>nul
set RELINK_HOOK_AUTODUMP=1
set RELINK_HOOK_AUTOTRACE=1
testrun\fake_game.exe %1
set RC=%errorlevel%
echo ===== relink_hook.log =====
type testrun\relink_hook.log
echo ===== dumps =====
dir /b testrun\relink_dumps
rem the usual call saves pictures; the other modes and the release build may not
if errorlevel 1 if "%~1%RELINK_TEST_BUILD%"=="" set RC=1
findstr /l /c:"[game exited normally]" testrun\relink_hook.log >nul
if errorlevel 1 set RC=1
if not "%RC%"=="0" (echo RUN TEST: FAILED & exit /b 1)
echo RUN TEST: ALL PASSED
exit /b 0
