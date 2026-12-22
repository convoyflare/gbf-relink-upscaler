@echo off
rem Frame rate limiter / NVIDIA Reflex / AMD Anti-Lag 2 / DLSS sharpening test (fake game "jit" mode, no game needed).
rem Builds fake_game.exe into testrun_latency\ next to the developer build (bin\dev) and runs the cases in
rem test\run_latency.ps1, which checks relink_hook.log for each case. Needs build.cmd run first.
rem   test\run_latency.cmd           all cases (AMD cases are skipped when no AMD GPU is present)
rem   set RELINK_TEST_ONLY=smooth    first: only the cases whose name matches (the image checks are skipped then)
rem   test\run_latency.cmd rel       the same with the release build (bin\dinput8.dll)
setlocal
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0.."
set B=bin\dev
if /i "%1"=="rel" set B=bin
if not exist testrun_latency mkdir testrun_latency
if not exist obj mkdir obj
for %%f in (dinput8.dll nvngx_dlss.dll amd_fidelityfx_loader_dx12.dll amd_fidelityfx_upscaler_dx12.dll libxess.dll) do (
  if exist %B%\%%f (copy /y %B%\%%f testrun_latency\ >nul) else (copy /y bin\%%f testrun_latency\ >nul)
)
cl /nologo /std:c++17 /O2 /MT /EHsc /Foobj\fake_game_latency.obj test\fake_game.cpp /link /OUT:testrun_latency\fake_game.exe %B%\dinput8.lib d3d11.lib >nul || exit /b 1
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0run_latency.ps1" -Dir "%CD%\testrun_latency" -Only "%RELINK_TEST_ONLY%" -Build "%B%"
exit /b %errorlevel%
