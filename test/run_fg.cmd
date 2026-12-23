@echo off
rem Frame generation: the test that judges it (needs Python with NumPy; run build.cmd first).
rem Builds fg_scene.exe into testrun_fg\ next to the developer build (bin\dev) and runs test\fg_check.py.
rem   test\run_fg.cmd              the test proves itself, generation off: all measurements run, a plain blend is
rem                                refused, a perfect in-between picture is accepted
rem   test\run_fg.cmd on           judge the mod's frame generation: off against on, picture quality, resize and so on,
rem                                and the release build: on, off, its DLLs missing
rem   test\run_fg.cmd on time      only one part (time, heavy = only what an added picture costs, quality, panel = a blurred scene behind
rem                                the quest text, freeze = the game repeats its last frame, life, break, switch, cost, release)
rem   set RELINK_FG_INI=section:key=value[;section:key=value]   the ini switch that turns generation on
rem   set RELINK_FG_ONLY=held           break and switch: only the cases whose name matches
rem   set RELINK_FG_ENV=RELINK_TEST_FG_BEHIND=0;RELINK_TEST_FG_STILL=0   developer switches for every case (these two: without the
rem                                 fixes for blurred panels and for a frozen picture, "panel" and "freeze" must then fail)
rem   set RELINK_FG_SIZE=3840x2160    output size (default: 3840x2160 for time, 2560x1440 for the pictures)
rem   set RELINK_FG_FULL=1            borderless over the main screen like the game (hides the desktop meanwhile)
rem   set RELINK_FG_EXCLUSIVE=1       break part: also exclusive full screen (takes the whole screen for some seconds)
rem   set RELINK_FG_KEEP=1            keep the saved pictures (about 1 GB per quality case)
rem   set RELINK_FG_WAIT=240          seconds it may wait for other programs to leave the PC alone (timing needs that)
rem Exit code: 0 passed, 1 failed, 2 generation never ran, 3 timing uncertain because the PC was busy.
setlocal
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0.."
if not exist bin\dev\dinput8.dll (echo bin\dev\dinput8.dll not found: run build.cmd first & exit /b 1)
if not exist testrun_fg mkdir testrun_fg
if not exist obj mkdir obj
cl /nologo /std:c++17 /O2 /MT /W3 /EHsc /DUNICODE /D_UNICODE /Foobj\fg_scene.obj test\fg_scene.cpp /link /OUT:testrun_fg\fg_scene.exe bin\dev\dinput8.lib || exit /b 1
python -I "%~dp0fg_check.py" "%CD%" %* <nul
exit /b %errorlevel%
