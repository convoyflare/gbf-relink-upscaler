@echo off
rem Finder test (src\gamefind.cpp): does the mod find its places in the game's exe, and never a wrong one? No window, the game is not started.
rem   run_find.cmd                         the installed game (Steam's folder is looked up), then with damaged fingerprints, then other programs
rem   run_find.cmd <image.npy> <truth.json> ...   simulated game updates (made with a tool that is not in this repository: it needs an analysis of the game's exe)
setlocal
if not defined VSCMD_VER (call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1)
cd /d "%~dp0.."
if not exist testrun_find mkdir testrun_find
if not exist obj mkdir obj
cl /nologo /std:c++17 /O2 /MT /W4 /EHsc /sdl /Foobj\find_test.obj test\find_test.cpp /link /OUT:testrun_find\find_test.exe >obj\find_test.txt || (type obj\find_test.txt & exit /b 1)
python -I "%~dp0run_find.py" testrun_find\find_test.exe %*
exit /b %errorlevel%
