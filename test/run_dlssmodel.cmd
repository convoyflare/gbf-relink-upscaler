@echo off
rem DLSS model behind the menu's Automatic: test\gpuname_test.cpp (which card names count as RTX 20 / 30), then the fake
rem game with the developer build and a made-up card name (RELINK_TEST_ADAPTER); needs an NVIDIA RTX GPU. Cases in
rem test\run_dlssmodel.ps1. Needs build.cmd run first.
setlocal
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0.."
if not exist testrun_dlssmodel mkdir testrun_dlssmodel
if not exist obj\dlssmodel mkdir obj\dlssmodel
cl /nologo /std:c++17 /W4 /EHsc /MTd /RTC1 /I src /Foobj\dlssmodel\ test\gpuname_test.cpp /link /OUT:obj\dlssmodel\gpuname_test.exe >nul || (echo gpuname_test build failed & exit /b 1)
obj\dlssmodel\gpuname_test.exe || exit /b 1
copy /y bin\dev\dinput8.dll testrun_dlssmodel\ >nul || exit /b 1
copy /y bin\nvngx_dlss.dll testrun_dlssmodel\ >nul || exit /b 1
cl /nologo /std:c++17 /O2 /MT /EHsc /Foobj\dlssmodel\ test\fake_game.cpp /link /OUT:testrun_dlssmodel\fake_game.exe bin\dev\dinput8.lib d3d11.lib >nul || (echo fake_game build failed & exit /b 1)
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0run_dlssmodel.ps1" -Dir "%CD%\testrun_dlssmodel"
exit /b %errorlevel%
