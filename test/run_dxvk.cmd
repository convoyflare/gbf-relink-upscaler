@echo off
rem The mod under DXVK (Direct3D 11 on Vulkan, as Proton / Steam Deck use it), on Windows, no game needed. Cases in test\run_dxvk.py.
rem Needs DXVK's d3d11.dll and dxgi.dll in testrun_dxvk\, Python 3, build.cmd and test\run_lang.cmd (its test program) run first.
rem   test\run_dxvk.cmd            all cases, two at a time
rem   test\run_dxvk.cmd framegen   only the cases with this in their name
cd /d "%~dp0.."
where python >nul 2>nul || (echo DXVK TESTS: SKIPPED, no Python & exit /b 0)
if not exist testrun_dxvk\d3d11.dll (echo DXVK TESTS: SKIPPED, no testrun_dxvk\d3d11.dll & exit /b 0)
python -I -X utf8 test\run_dxvk.py . testrun_dxvk %1
exit /b %errorlevel%
