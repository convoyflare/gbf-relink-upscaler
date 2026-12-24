@echo off
rem Endurance test: does the mod leak memory, handles or threads when settings change again and again? See test\soak.py.
rem   test\run_soak.cmd                       all cases, 60 s each, three at a time
rem   test\run_soak.cmd fg_dlssg --seconds 170   only this one, longer
setlocal
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0.."
if not exist bin\dev\dinput8.lib (echo no developer build: run build.cmd dev first & exit /b 1)
if not exist obj mkdir obj
cl /nologo /std:c++17 /O2 /MT /EHsc /Foobj\fake_game_soak.obj test\fake_game.cpp /link /OUT:test\fake_game.exe bin\dev\dinput8.lib d3d11.lib >nul || (echo fake_game build failed & exit /b 1)
python -X utf8 test\soak.py %*
exit /b %errorlevel%
