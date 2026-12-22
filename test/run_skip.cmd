@echo off
rem skip_game_passes (fake game, NVIDIA GPU): the game's TAA and TUP draws left out while an upscaler runs.
rem Needs build.cmd run first. Builds fake_game.exe into testrun_skip\ next to the developer build (bin\dev) and runs
rem test\run_skip.ps1. RELINK_TEST_ONLY=<regex> runs just the cases whose name matches.
setlocal
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0.."
if not exist testrun_skip mkdir testrun_skip
if not exist obj mkdir obj
for %%f in (dinput8.dll nvngx_dlss.dll amd_fidelityfx_loader_dx12.dll amd_fidelityfx_upscaler_dx12.dll libxess.dll) do copy /y bin\dev\%%f testrun_skip\ >nul
cl /nologo /std:c++17 /O2 /MT /EHsc /Foobj\fake_game_skip.obj test\fake_game.cpp /link /OUT:testrun_skip\fake_game.exe bin\dev\dinput8.lib d3d11.lib >nul || exit /b 1
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0run_skip.ps1" -Dir "%CD%\testrun_skip" -Only "%RELINK_TEST_ONLY%"
exit /b %errorlevel%
