@echo off
rem Menu language tests (no game needed): test\lang_test.cpp (parser, printf check, status lines, shipped files), the
rem check of src\lang\*.po against the sources (Python 3; skipped without it), then the menu itself on the fake game
rem with the developer build: cases in test\run_lang.ps1. Needs build.cmd run first.
setlocal
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0.."
if not exist testrun_lang mkdir testrun_lang
if not exist obj\lang mkdir obj\lang
cl /nologo /std:c++17 /EHsc /MTd /RTC1 /Zi /I src /Foobj\lang\ /Fdobj\lang\ test\lang_test.cpp /link /OUT:obj\lang\lang_test.exe >nul || (echo lang_test build failed & exit /b 1)
obj\lang\lang_test.exe src\lang || exit /b 1
where python >nul 2>nul
if errorlevel 1 (echo LANG CHECK: SKIPPED, no Python: the .po files were not compared with the sources) else (python -I tools\lang_tool.py --check || exit /b 1)
cl /nologo /std:c++17 /O2 /MT /EHsc /Foobj\lang\ test\fake_game.cpp /link /OUT:testrun_lang\fake_game.exe bin\dev\dinput8.lib d3d11.lib >nul || (echo fake_game build failed & exit /b 1)
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0run_lang.ps1" -Dir "%CD%\testrun_lang" -Bin "%CD%\bin"
exit /b %errorlevel%
