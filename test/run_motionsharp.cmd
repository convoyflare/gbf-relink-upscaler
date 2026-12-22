@echo off
rem "Sharpening while moving" test (fake game "jit" mode, NVIDIA GPU, Python with NumPy). Needs build.cmd run first.
rem Builds fake_game.exe into testrun_msharp\ next to the developer build (bin\dev; the tests use switches the release build does not have) and runs
rem test\run_motionsharp.ps1: every upscaler, still and moving picture, compared with a reference of the filter.
setlocal
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0.."
set B=bin\dev
if not exist testrun_msharp mkdir testrun_msharp
if not exist obj mkdir obj
for %%f in (dinput8.dll nvngx_dlss.dll amd_fidelityfx_loader_dx12.dll amd_fidelityfx_upscaler_dx12.dll libxess.dll) do (
  if exist %B%\%%f (copy /y %B%\%%f testrun_msharp\ >nul) else (copy /y bin\%%f testrun_msharp\ >nul)
)
cl /nologo /std:c++17 /O2 /MT /EHsc /Foobj\fake_game_motionsharp.obj test\fake_game.cpp /link /OUT:testrun_msharp\fake_game.exe %B%\dinput8.lib d3d11.lib >nul || exit /b 1
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0run_motionsharp.ps1" -Dir "%CD%\testrun_msharp"
exit /b %errorlevel%
