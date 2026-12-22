@echo off
rem Reading the game's camera window: first what it costs on this PC (test\bench_camread.cpp), then the fake game "jit"
rem mode with 420 window binds per frame like the game, on every GPU, checked by test\run_camread.ps1: time per frame, and
rem that no window was skipped whose content had changed (RELINK_TEST_VIEWCHECK=1). Needs build.cmd run first.
setlocal
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0.."
if not exist testrun_camread mkdir testrun_camread
if not exist obj mkdir obj
cl /nologo /std:c++17 /O2 /MT /EHsc /Foobj\bench_camread.obj test\bench_camread.cpp /link /OUT:testrun_camread\bench_camread.exe d3d11.lib dxgi.lib >nul || (echo bench_camread build failed & exit /b 1)
testrun_camread\bench_camread.exe || exit /b 1
for %%f in (dinput8.dll nvngx_dlss.dll amd_fidelityfx_loader_dx12.dll amd_fidelityfx_upscaler_dx12.dll libxess.dll) do copy /y bin\dev\%%f testrun_camread\ >nul
cl /nologo /std:c++17 /O2 /MT /EHsc /Foobj\fake_game_camread.obj test\fake_game.cpp /link /OUT:testrun_camread\fake_game.exe bin\dev\dinput8.lib d3d11.lib >nul || (echo fake_game build failed & exit /b 1)
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0run_camread.ps1" -Dir "%CD%\testrun_camread"
exit /b %errorlevel%
