@echo off
rem Automatic resolution and benchmark tests (fake game "jit" mode, NVIDIA GPU). Needs build.cmd run first.
rem Builds fake_game.exe into testrun_autores\ next to the developer build (bin\dev) and runs the cases in
rem test\run_autores.ps1, which checks relink_hook.log for each case.
setlocal
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0.."
set B=bin\dev
if /i "%1"=="rel" set B=bin
if not exist testrun_autores mkdir testrun_autores
if not exist obj mkdir obj
for %%f in (dinput8.dll nvngx_dlss.dll amd_fidelityfx_loader_dx12.dll amd_fidelityfx_upscaler_dx12.dll libxess.dll) do (
  if exist %B%\%%f (copy /y %B%\%%f testrun_autores\ >nul) else (copy /y bin\%%f testrun_autores\ >nul)
)
cl /nologo /std:c++17 /O2 /MT /EHsc /Foobj\fake_game_autores.obj test\fake_game.cpp /link /OUT:testrun_autores\fake_game.exe %B%\dinput8.lib d3d11.lib >nul || exit /b 1
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0run_autores.ps1" -Dir "%CD%\testrun_autores"
exit /b %errorlevel%
