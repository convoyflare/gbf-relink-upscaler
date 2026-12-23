@echo off
rem Ghosting measurement (fake game "jit" mode with a moving square that has no motion vectors, NVIDIA GPU).
rem Needs build.cmd run first. Builds fake_game.exe into testrun_ghost\ next to the developer build (bin\dev) and
rem runs test\run_ghost.ps1, which prints how much trail each upscaler / "Reduce ghosting" setting leaves.
rem It takes ten minutes; RELINK_TEST_ONLY=<regex> runs just the upscalers whose name matches.
setlocal
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0.."
set B=bin\dev
if /i "%1"=="rel" set B=bin
if not exist testrun_ghost mkdir testrun_ghost
if not exist obj mkdir obj
for %%f in (dinput8.dll nvngx_dlss.dll amd_fidelityfx_loader_dx12.dll amd_fidelityfx_upscaler_dx12.dll libxess.dll) do (
  if exist %B%\%%f (copy /y %B%\%%f testrun_ghost\ >nul) else (copy /y bin\%%f testrun_ghost\ >nul)
)
cl /nologo /std:c++17 /O2 /MT /EHsc /Foobj\fake_game_ghost.obj test\fake_game.cpp /link /OUT:testrun_ghost\fake_game.exe %B%\dinput8.lib d3d11.lib >nul || exit /b 1
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0run_ghost.ps1" -Dir "%CD%\testrun_ghost"
exit /b %errorlevel%
