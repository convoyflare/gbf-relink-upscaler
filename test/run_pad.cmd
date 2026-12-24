@echo off
rem The menu with a controller: the rules (pad_test.cpp), then the stand-in game with a pretend controller (run_pad.py). Needs build.cmd run
rem first and Python with NumPy. usage: run_pad.cmd [case ...]
setlocal
cd /d "%~dp0.."
call "%ProgramFiles%\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
if not exist testrun_pad mkdir testrun_pad
set CLF=/nologo /std:c++17 /O2 /MT /W3 /EHsc /Isrc /Fotestrun_pad\
cl %CLF% /Fe:testrun_pad\pad_test.exe test\pad_test.cpp >testrun_pad\cl.txt || (type testrun_pad\cl.txt & exit /b 1)
cl %CLF% /LD /Fe:testrun_pad\xinput9_1_0.dll test\fake_xinput.cpp >testrun_pad\cl.txt || (type testrun_pad\cl.txt & exit /b 1)
cl %CLF% /Fe:testrun_pad\fake_game.exe test\fake_game.cpp /link bin\dev\dinput8.lib d3d11.lib >testrun_pad\cl.txt || (type testrun_pad\cl.txt & exit /b 1)
testrun_pad\pad_test.exe || exit /b 1
python -I -X utf8 test\run_pad.py . %*
