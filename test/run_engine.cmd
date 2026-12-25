@echo off
rem The mod in an updated game, played by the test program (test\fake_engine.h): 73 cases, about 10 minutes on a busy PC, no window is shown.
rem Needs build.cmd dev. run_engine.cmd [<regex for case names>]
setlocal
if not defined VSCMD_VER (call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1)
cd /d "%~dp0.."
if not exist testrun_engine mkdir testrun_engine
if not exist obj mkdir obj
for %%f in (dinput8.dll nvngx_dlss.dll amd_fidelityfx_loader_dx12.dll amd_fidelityfx_upscaler_dx12.dll libxess.dll) do copy /y bin\dev\%%f testrun_engine\ >nul || exit /b 1
cl /nologo /std:c++17 /O2 /MT /EHsc /Foobj\fake_game_engine.obj test\fake_game.cpp /link /OUT:testrun_engine\fake_game.exe bin\dev\dinput8.lib d3d11.lib >obj\fake_game_engine.txt || (type obj\fake_game_engine.txt & exit /b 1)
python -I "%~dp0run_engine.py" testrun_engine %*
exit /b %errorlevel%
