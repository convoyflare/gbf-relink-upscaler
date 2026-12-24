@echo off
rem The settings file (no game needed): saved in one go, kept as a link, write-protected, held open by another program, in folders
rem with unusual letters. Cases in test\run_settings.py. Needs Python 3, build.cmd and test\run_lang.cmd (its test program) run first.
cd /d "%~dp0.."
where python >nul 2>nul || (echo SETTINGS TESTS: SKIPPED, no Python & exit /b 0)
python -I -X utf8 test\run_settings.py .
exit /b %errorlevel%
