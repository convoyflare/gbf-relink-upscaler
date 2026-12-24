@echo off
rem Frame generation (src\framegen.cpp) in the fake game: the three generators in a window over the game's, and what happens when each step
rem fails. Needs build.cmd run first. Developer build, then the release build: on, off, its two DLLs missing or not Intel's.
rem The windows of the cases must stay visible: a covered window is not presented at the full rate.
rem   set RELINK_TEST_ONLY=fail      first: only the cases whose name matches
setlocal
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0.."
if not exist obj mkdir obj
for %%b in (dev rel none onlyfg onlyll bad) do if not exist testrun_framegen\%%b mkdir testrun_framegen\%%b
for %%f in (dinput8.dll nvngx_dlss.dll amd_fidelityfx_loader_dx12.dll amd_fidelityfx_upscaler_dx12.dll libxess.dll libxess_fg.dll libxell.dll nvngx_dlssg.dll amd_fidelityfx_framegeneration_dx12.dll) do (
  copy /y bin\dev\%%f testrun_framegen\dev\ >nul || exit /b 1
  copy /y bin\dev\%%f testrun_framegen\rel\ >nul || exit /b 1
)
copy /y bin\dinput8.dll testrun_framegen\rel\ >nul || exit /b 1
rem the release build without both, one or the other of the two DLLs, and with a libxell.dll that is not Intel's
for %%b in (none onlyfg onlyll bad) do (
  for %%f in (dinput8.dll nvngx_dlss.dll amd_fidelityfx_loader_dx12.dll amd_fidelityfx_upscaler_dx12.dll libxess.dll) do copy /y testrun_framegen\rel\%%f testrun_framegen\%%b\ >nul || exit /b 1
  del /q testrun_framegen\%%b\libxess_fg.dll testrun_framegen\%%b\libxell.dll 2>nul
)
copy /y bin\libxess_fg.dll testrun_framegen\onlyfg\ >nul
copy /y bin\libxell.dll testrun_framegen\onlyll\ >nul
copy /y bin\libxess_fg.dll testrun_framegen\bad\ >nul
copy /y bin\dinput8.dll testrun_framegen\bad\libxell.dll >nul
cl /nologo /std:c++17 /O2 /MT /EHsc /Foobj\fake_game_framegen.obj test\fake_game.cpp /link /OUT:testrun_framegen\dev\fake_game.exe bin\dev\dinput8.lib d3d11.lib >nul || exit /b 1
for %%b in (rel none onlyfg onlyll bad) do copy /y testrun_framegen\dev\fake_game.exe testrun_framegen\%%b\ >nul
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0run_framegen.ps1" -Dir "%CD%\testrun_framegen" -Only "%RELINK_TEST_ONLY%"
exit /b %errorlevel%
