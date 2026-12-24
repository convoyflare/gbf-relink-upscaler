@echo off
rem XeSS on the test program: every quality level, and a render size it does not support (cases in test\run_xess.py).
rem Needs Python 3, build.cmd and test\run_lang.cmd (its test program) run first.
setlocal
cd /d "%~dp0.."
python -I -X utf8 test\run_xess.py .
exit /b %errorlevel%
