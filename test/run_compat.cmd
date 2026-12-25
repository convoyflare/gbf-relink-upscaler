@echo off
rem Install / compatibility / safety cases, on the developer build (bin\dev, test switches on) unless noted:
rem   fresh_auto   fresh install: automatic upscaler picks DLSS
rem   no_dlss      DLSS unavailable: automatic falls back to FSR
rem   no_amd       DLSS and the AMD FSR runtime unavailable: automatic uses the built-in FSR
rem   neither      DLSS and both FSR backends unavailable: game TAA at native resolution
rem   mismatch     game build not recognised (as after a game update): no upscaler work at all, game TAA
rem   tampered     one byte of nvngx_dlss.dll changed (signature broken): refused, automatic falls back to FSR
rem   asi          loaded as relink_upscaler.asi by another loader, no dinput8.dll: plugin mode
rem   both         dinput8.dll and relink_upscaler.asi together: only one copy is active
rem   release      release build, run twice: short log, previous session kept as relink_hook.prev.log, clean-exit line
rem Needs build.cmd and test\run_test.cmd (testrun\fake_game.exe) run first.
setlocal
cd /d "%~dp0.."
set RELINK_TEST_FRAMES=60
set RELINK_TEST_DINPUT=1
set ROOT=testrun_compat
set B=bin\dev
set BAD=0

call :fresh fresh_auto proxy
call :run fresh_auto
call :fresh no_dlss proxy
set RELINK_TEST_FAIL_DLSS=1
call :run no_dlss
call :fresh no_amd proxy
set RELINK_TEST_FAIL_FSR=1
call :run no_amd
call :fresh neither proxy
set RELINK_TEST_FAIL_FSR11=1
call :run neither
set RELINK_TEST_FAIL_DLSS=
set RELINK_TEST_FAIL_FSR=
set RELINK_TEST_FAIL_FSR11=
call :fresh mismatch proxy
set RELINK_TEST_BUILD_MISMATCH=1
call :run mismatch
findstr /i /c:"status: Draw" /c:"DLSS:" /c:"captures" /c:"evaluat" %ROOT%\mismatch\relink_hook.log
set RELINK_TEST_BUILD_MISMATCH=
call :fresh tampered proxy
powershell -NoProfile -Command "$p='%ROOT%\tampered\nvngx_dlss.dll'; $b=[IO.File]::ReadAllBytes($p); $b[0x2000]=$b[0x2000] -bxor 1; [IO.File]::WriteAllBytes($p,$b)"
call :run tampered
call :fresh asi plugin
set RELINK_TEST_LOADASI=relink_upscaler.asi
call :run asi
call :fresh both proxy
copy /y %B%\dinput8.dll %ROOT%\both\relink_upscaler.asi >nul
call :run both
set RELINK_TEST_LOADASI=
set B=bin
call :fresh release proxy
call :run release
call :run release
echo --- release: previous session log kept
if exist %ROOT%\release\relink_hook.prev.log (echo relink_hook.prev.log present) else (echo relink_hook.prev.log MISSING & set BAD=1)
for %%f in (%ROOT%\release\relink_hook.log) do echo relink_hook.log size %%~zf bytes
echo.
call :want fresh_auto "upscaler automatic: using DLSS" "NGX initialised, DLSS available"
call :want no_dlss "using FSR (DLSS not available)" "FSR: backend AMD runtime"
call :want no_amd "using FSR (DLSS not available)" "FSR: backend built-in"
call :want neither "using the game's TAA at native resolution (neither DLSS nor FSR available)"
call :want mismatch "upscaling disabled, the game's own anti-aliasing stays. A mod update is needed."
findstr /l /c:"marker placed" %ROOT%\mismatch\relink_hook.log >nul
if not errorlevel 1 echo FAIL  mismatch: an upscaler was given pictures
if not errorlevel 1 set BAD=1
call :want tampered "nvngx_dlss.dll has no valid signature" "using FSR (DLSS not available)"
call :want asi "loaded as relink_upscaler.asi" "NGX initialised, DLSS available"
call :want both "folder: relink_upscaler.asi" "another copy is already active" "NGX initialised, DLSS available"
call :want release "release (DLSS / FSR upscaling" "NGX initialised, DLSS available"
if "%BAD%"=="1" (echo COMPAT TESTS: FAILED & exit /b 1)
echo COMPAT TESTS: ALL PASSED
exit /b 0

:want
set CASE=%1
:next
shift
if "%~1"=="" exit /b 0
findstr /l /c:%1 %ROOT%\%CASE%\relink_hook.log >nul
if errorlevel 1 echo FAIL  %CASE%: not in the log: %1
if errorlevel 1 set BAD=1
goto next

:fresh
rmdir /s /q %ROOT%\%1 2>nul
mkdir %ROOT%\%1
copy /y testrun\fake_game.exe %ROOT%\%1\ >nul
for %%f in (nvngx_dlss.dll amd_fidelityfx_loader_dx12.dll amd_fidelityfx_upscaler_dx12.dll) do copy /y %B%\%%f %ROOT%\%1\ >nul
if "%2"=="proxy" (copy /y %B%\dinput8.dll %ROOT%\%1\ >nul) else (copy /y %B%\dinput8.dll %ROOT%\%1\relink_upscaler.asi >nul)
exit /b 0

:run
echo.
echo ################ %1
pushd %ROOT%\%1
"%CD%/fake_game.exe" def3 > stdout.txt 2>&1
echo exit code %errorlevel%
if not "%errorlevel%"=="0" set BAD=1
findstr /i /c:"loaded as" /c:"plugin" stdout.txt
popd
findstr /i /c:"loaded as" /c:"automatic" /c:"no [upscaler]" /c:"switched off" /c:"signed" /c:"signature" /c:"not used" /c:"ready" /c:"backend" /c:"built-in" /c:"other DLL" /c:"Windows " /c:"adapter" /c:"d3d11.dll:" /c:"exited normally" /c:"repeats" /c:"log limit" /c:"another copy" /c:"already active" /c:"MISMATCH" %ROOT%\%1\relink_hook.log
if exist %ROOT%\%1\relink_hook.ini findstr /b "mode" %ROOT%\%1\relink_hook.ini
call :want %1 "[game exited normally]"
exit /b 0
