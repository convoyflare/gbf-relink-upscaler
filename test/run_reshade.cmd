@echo off
rem ReShade compatibility test (no game needed). ReShade is not part of this project: pass the path of a ReShade64.dll
rem you already have (for example extracted from ReShade's own setup). It is copied next to fake_game.exe as dxgi.dll
rem (ReShade's default for DirectX 10/11/12 games) or d3d11.dll; "none" runs without ReShade (control).
rem ReShade.ini turns its update check off. Needs build.cmd and test\run_test.cmd run first.
rem   test\run_reshade.cmd "C:\path\to\ReShade64.dll"
rem Cases: <build>_<ReShade as>_<fake_game mode>_<upscaler ini>[_<extra>]
rem   With ReShade the mod registers as a ReShade add-on, takes the real device / immediate context underneath ReShade's
rem   proxies and keeps DLSS / FSR; it sets [DEPTH] UseAspectRatioHeuristics=2 and avoids ReShade's menu key.
rem   extra: noaddon  RELINK_TEST_NO_RSADDON=1 (developer build only): the v20.1 fallback (D3D11 wrapped, upscaling off)
rem          keyhome  [menu] menu_key=home (ReShade's default key): the menu uses Insert this session
rem          keyshift as keyhome, but ReShade's key is Shift+Home: no clash, Home kept
rem          depth0   ReShade.ini [DEPTH] UseAspectRatioHeuristics=0 (set by the player): kept
rem          framegen AMD's frame generation runs underneath ReShade. Shows its window, for about 20 seconds
rem Pass: clean exit, no exception, menu on the swapchain, and the case's own log lines.
setlocal enabledelayedexpansion
set FAKE_GHOST=& set FAKE_GHOST_SHAPE=& set FAKE_PAN=& set FAKE_STRIP=
cd /d "%~dp0.."
if "%~1"=="" (echo usage: test\run_reshade.cmd ^<path to ReShade64.dll^> & exit /b 2)
if not exist "%~1" (echo not found: %~1 & exit /b 2)
set RS=%~f1
set ROOT=testrun_reshade
set FAILS=0
set RELINK_TEST_FRAMES=
set RELINK_TEST_DINPUT=1
call :case dev none win taa
call :case rel none win taa
call :case dev dxgi win taa
call :case dev d3d11 win taa
call :case rel dxgi win taa
call :case rel d3d11 win taa
call :case dev none dlss dlss
call :case dev dxgi dlss dlss
call :case dev d3d11 dlss dlss
call :case dev dxgi jit fsr
call :case dev d3d11 jit fsr
call :case dev dxgi win taa noaddon
call :case dev dxgi win taa keyhome
call :case rel dxgi win taa keyhome
call :case dev dxgi win taa keyshift
call :case dev dxgi win taa depth0
call :case dev dxgi jit dlss framegen
call :case rel dxgi jit dlss framegen
echo.
if %FAILS%==0 (echo RESHADE TESTS: ALL PASSED) else (echo RESHADE TESTS: %FAILS% FAILED)
exit /b %FAILS%

rem %1 dev|rel  %2 none|dxgi|d3d11  %3 fake_game mode  %4 taa|dlss|fsr (ini)  [%5 extra]
:case
set B=bin\dev
if "%1"=="rel" set B=bin
set D=%ROOT%\%1_%2_%3_%4
if not "%5"=="" set D=%D%_%5
rmdir /s /q %D% 2>nul
mkdir %D%
copy /y testrun\fake_game.exe %D%\ >nul
for %%f in (dinput8.dll nvngx_dlss.dll amd_fidelityfx_loader_dx12.dll amd_fidelityfx_upscaler_dx12.dll) do copy /y %B%\%%f %D%\ >nul
if not "%2"=="none" copy /y "%RS%" %D%\%2.dll >nul || (echo   FAIL: ReShade could not be copied & set /a FAILS+=1 & exit /b 0)
if "%4"=="dlss" copy /y testrun\relink_hook_dlss.ini %D%\relink_hook.ini >nul
if "%4"=="fsr" copy /y testrun\relink_hook.ini %D%\relink_hook.ini >nul
if "%5"=="framegen" copy /y %B%\amd_fidelityfx_framegeneration_dx12.dll %D%\ >nul
if "%5"=="framegen" (echo [framegen]& echo mode=fsrfg) >> %D%\relink_hook.ini
if "%5"=="keyhome" (echo [menu]& echo menu_key=home) > %D%\relink_hook.ini
if "%5"=="keyshift" (echo [menu]& echo menu_key=home) > %D%\relink_hook.ini
> %D%\ReShade.ini (
  echo [GENERAL]
  echo CheckForUpdates=0
  echo [OVERLAY]
  echo TutorialProgress=4
  if "%5"=="keyshift" (echo [INPUT]& echo KeyOverlay=36,0,1,0)
  if "%5"=="depth0" (echo [DEPTH]& echo UseAspectRatioHeuristics=0)
)
set RELINK_TEST_NO_RSADDON=
if "%5"=="noaddon" set RELINK_TEST_NO_RSADDON=1
set WASHIDDEN=%TEST_HIDDEN%
if "%5"=="framegen" (set TEST_HIDDEN=0& set FAKE_GAMESC=1& set FAKE_HUD=1& set FAKE_PAN=2& set RELINK_TEST_FRAMES=900)
echo.
echo ################ %1 build, ReShade: %2, mode %3, ini %4 %5
pushd %D%
"%CD%\fake_game.exe" %3 > stdout.txt 2>&1
set RC=!errorlevel!
popd
set RELINK_TEST_NO_RSADDON=
set TEST_HIDDEN=%WASHIDDEN%
set FAKE_GAMESC=& set FAKE_HUD=& set FAKE_PAN=& set RELINK_TEST_FRAMES=
set L=%D%\relink_hook.log
set OK=1
if not "!RC!"=="0" (echo   FAIL: exit code !RC! & set OK=0)
findstr /c:"[game exited normally]" %L% >nul || (echo   FAIL: no clean-exit line in relink_hook.log & set OK=0)
findstr /c:"exception 0x" %L% >nul && (echo   FAIL: exception in relink_hook.log & set OK=0)
if "%3"=="win" (findstr /c:"overlay: ImGui" %L% >nul || (echo   FAIL: menu not initialised on the swapchain & set OK=0))
if "%2"=="none" (
  findstr /c:"D3D11 is wrapped" /c:"ReShade found" %L% >nul && (echo   FAIL: ReShade reported without ReShade & set OK=0)
  goto :taa
)
if "%5"=="noaddon" (
  findstr /c:"D3D11 is wrapped by %2.dll (ReShade): the game draws" %L% >nul || (echo   FAIL: fallback message missing & set OK=0)
  findstr /c:"TAA draw recognised" %L% >nul && (echo   FAIL: context hooks active in the fallback & set OK=0)
  goto :report
)
findstr /c:"registered as add-on" %L% >nul || (echo   FAIL: not registered with ReShade & set OK=0)
findstr /c:"using the real device" %L% >nul || (echo   FAIL: real device not used & set OK=0)
findstr /c:"which this mod cannot" %L% >nul && (echo   FAIL: fell back to upscaling off & set OK=0)
if "%5"=="depth0" (
  findstr /c:"UseAspectRatioHeuristics=0 kept" %L% >nul || (echo   FAIL: player's depth setting not kept & set OK=0)
) else (
  findstr /c:"UseAspectRatioHeuristics (default 1) -> 2" %L% >nul || (echo   FAIL: depth setting not applied & set OK=0)
)
if "%5"=="keyhome" (
  findstr /c:"Home is also ReShade's menu key; this session the menu opens with Insert" %L% >nul || (echo   FAIL: key clash not handled & set OK=0)
) else (
  findstr /c:"is also ReShade's menu key" %L% >nul && (echo   FAIL: key clash reported without one & set OK=0)
)
if "%5"=="keyshift" (findstr /c:"with Ctrl/Shift/Alt" %L% >nul || (echo   FAIL: ReShade's Shift+Home not read & set OK=0))
if "%5"=="framegen" (
  findstr /c:"frame generation: hooked the real swapchain" %L% >nul || (echo   FAIL: the real swapchain was not hooked & set OK=0)
  findstr /c:"FSR-FG on the game" %L% >nul || (echo   FAIL: frame generation did not start under ReShade & set OK=0)
  findstr /c:"frame generation: HUD in" %L% >nul || (echo   FAIL: no picture without HUD was made & set OK=0)
) else (
  findstr /c:"frame generation: hooked the real swapchain" %L% >nul && (echo   FAIL: swapchain hooked without frame generation & set OK=0)
)
if exist %D%\ReShade.log (findstr /c:"Relink Upscaler" %D%\ReShade.log >nul || (echo   FAIL: add-on name not in ReShade.log & set OK=0))
:taa
if "%1"=="dev" if "%3"=="win" (findstr /c:"TAA draw recognised" %L% >nul || (echo   FAIL: TAA draw not recognised & set OK=0))
:report
findstr /c:"ReShade" /c:"menu key" /c:"wrapped" /c:"exception" /c:"evaluated" /c:"exited normally" %L%
if exist %D%\ReShade.log findstr /i /c:"add-on" %D%\ReShade.log
if !OK!==1 (echo   PASS) else (set /a FAILS+=1)
exit /b 0
