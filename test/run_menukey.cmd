@echo off
rem Menu key setting ([menu] menu_key in relink_hook.ini), on the fake game (no game needed):
rem   default    no ini: Insert, and the written ini contains menu_key=insert
rem   home       ini with only [menu] menu_key=home: Home; the ini written on first run keeps it
rem   two        menu_key=insert,home: both keys
rem   bogus      menu_key=banana: logged, falls back to Insert
rem   v20ini     an ini from v20 (no [menu] section): menu_key=insert is added, the other settings are kept
rem   release    release build with menu_key=home (no test switches there; only the setting itself is checked)
rem   graph      frame_graph=1: the frame-time graph is shown while playing (its CPU cost is logged), and the ini keeps it
rem   esc        Esc closes the menu; the game does not see that press, but the next one
rem   shotset    screenshot_key=f9: only F9 starts the comparison screenshots (default: no key, F8 does nothing)
rem   shotold    the folder relink_shots is there from an older version: F8 stays the key, and the ini gets it
rem   shotsame   the same key for the menu and the screenshots: the menu wins
rem   report     Help tab: the problem report names the system, and "Report on GitHub" opens the right address (the browser
rem              is replaced by a program that does nothing); reportbad: the browser cannot be opened
rem   graphbl    frame_graph_corner=bottom_left is used and kept; graphbad: an unknown corner falls back to top_right
rem Developer build cases also run the key-filter self-test (RELINK_TEST_KEYFILTER: the menu key is removed from
rem DirectInput keyboard state / buffered data, other keys untouched) and simulate two presses of the menu key at
rem presents 20 and 40 (RELINK_TEST_PRESS), which must open and then close the menu.
rem usage: run_menukey.cmd [1 | 2 | 3]   only a third of the cases; the three can run at the same time. Needs build.cmd and test\run_test.cmd run first.
setlocal enabledelayedexpansion
cd /d "%~dp0.."
set ROOT=testrun_menukey
set FAILS=0
set RELINK_TEST_DINPUT=1
set PART=%1
if not "%PART%"=="" goto part%PART%

:part1
set RELINK_TEST_SHOTKEY=119
call :case default dev "" "Insert (default)" "menu_key=insert"
set RELINK_TEST_SHOTKEY=
call :log default "screenshot key: off (default)"
call :log default "test: key 119 pressed, the screenshot key is 0"
call :ini default "screenshot_key=off"
findstr /c:"comparison screenshots (" %ROOT%\default\relink_hook.log >nul && (echo   FAIL: F8 took screenshots although no key is set & set /a FAILS+=1)
call :case home dev "menu_key=home" "Home" "menu_key=home"
call :case two dev "menu_key=insert,home" "Insert or Home" "menu_key=insert,home"
call :case bogus dev "bogus" "Insert" "menu_key=insert"
call :log bogus "screenshot_key: unknown key name 'mango', no key is used"
call :ini bogus "screenshot_key=off"
findstr /c:"unknown key name 'banana'" %ROOT%\bogus\relink_hook.log >nul || (echo   FAIL: bogus key name not logged & set /a FAILS+=1)
call :case v20ini dev "v20" "Insert (default)" "menu_key=insert"
findstr /b /c:"mode=fsr" %ROOT%\v20ini\relink_hook.ini >nul || (echo   FAIL: v20 setting mode=fsr not kept & set /a FAILS+=1)
findstr /b /c:"dlss_custom_percent=55" %ROOT%\v20ini\relink_hook.ini >nul || (echo   FAIL: v20 setting dlss_custom_percent=55 not kept & set /a FAILS+=1)
findstr /b /c:"frame_graph=0" %ROOT%\v20ini\relink_hook.ini >nul || (echo   FAIL: frame_graph=0 not added to a v20 ini & set /a FAILS+=1)
findstr /b /c:"frame_graph_corner=top_right" %ROOT%\v20ini\relink_hook.ini >nul || (echo   FAIL: frame_graph_corner=top_right not added to a v20 ini & set /a FAILS+=1)
findstr /c:"frame-time graph shown" %ROOT%\v20ini\relink_hook.log >nul && (echo   FAIL: frame-time graph shown although off & set /a FAILS+=1)
call :case release rel "menu_key=home" "Home" "menu_key=home"
if not "%PART%"=="" goto done

:part2
rem big: 200 %% menu text in high contrast on the 3840x2160 test window, opened half off the screen: it must be moved
rem back so that it is whole on the screen
set RELINK_TEST_OFFSCREEN=1
set RELINK_TEST_ADVANCED=1
call :case big dev "big" "Insert" "text_size=200"
set RELINK_TEST_OFFSCREEN=
set RELINK_TEST_ADVANCED=
findstr /b /c:"theme=high_contrast" %ROOT%\big\relink_hook.ini >nul || (echo   FAIL: theme=high_contrast not kept & set /a FAILS+=1)
findstr /c:"(menu text size 200%%)" %ROOT%\big\relink_hook.log >nul || (echo   FAIL: menu text size 200%% not applied & set /a FAILS+=1)
findstr /c:"moved back inside the 3840x2160 screen" %ROOT%\big\relink_hook.log >nul || (echo   FAIL: menu not kept on the screen & set /a FAILS+=1)
rem graph: [menu] frame_graph=1 shows the frame-time graph while playing (default corner top right) and is kept in the ini
set RELINK_TEST_FRAMES=700
call :case graph dev "frame_graph=1" "Insert (default)" "frame_graph=1"
set RELINK_TEST_FRAMES=
findstr /b /c:"frame_graph_corner=top_right" %ROOT%\graph\relink_hook.ini >nul || (echo   FAIL: frame_graph_corner=top_right not written & set /a FAILS+=1)
findstr /c:"frame-time graph shown while playing (top_right)" %ROOT%\graph\relink_hook.log >nul || (echo   FAIL: frame-time graph not shown & set /a FAILS+=1)
findstr /c:"frame-time graph shown: overlay CPU time" %ROOT%\graph\relink_hook.log >nul || (echo   FAIL: graph cost not logged & set /a FAILS+=1)
rem esc: the menu is closed with Esc; the key is hidden from the game until it has been let go of, and no longer
set RELINK_TEST_FRAMES=700
call :case esc dev "" "Insert (default)" "menu_key=insert"
set RELINK_TEST_FRAMES=
findstr /c:"test: Esc pressed at present 40" %ROOT%\esc\relink_hook.log >nul || (echo   FAIL: Esc was not simulated & set /a FAILS+=1)
findstr /c:"test: Esc is the game's again at present" %ROOT%\esc\relink_hook.log || (echo   FAIL: Esc stays hidden from the game & set /a FAILS+=1)
rem graphbl: a chosen corner is used and kept; graphbad: an unknown corner name falls back to top right
call :case graphbl dev "graphbl" "Insert (default)" "frame_graph_corner=bottom_left"
findstr /c:"frame-time graph shown while playing (bottom_left)" %ROOT%\graphbl\relink_hook.log >nul || (echo   FAIL: graph not in the bottom-left corner & set /a FAILS+=1)
call :case graphbad dev "graphbad" "Insert (default)" "frame_graph_corner=top_right"
findstr /c:"frame-time graph shown while playing (top_right)" %ROOT%\graphbad\relink_hook.log >nul || (echo   FAIL: unknown corner did not fall back to top right & set /a FAILS+=1)
if not "%PART%"=="" goto done

:part3
rem the screenshot key: 120 = F9, 119 = F8, 36 = Home
set RELINK_TEST_SHOTKEY=120
call :case shotset dev "screenshot_key=f9" "Insert (default)" "screenshot_key=f9"
call :log shotset "screenshot key: F9"
call :log shotset "F9 -> comparison screenshots ("
set RELINK_TEST_SHOTKEY=119
call :case shotold dev "shotold" "Insert (default)" "screenshot_key=f8"
call :log shotold "screenshot key: F8 (used before)"
call :log shotold "F8 -> comparison screenshots ("
set RELINK_TEST_SHOTKEY=36
call :case shotsame dev "shotsame" "Home" "screenshot_key=home"
call :log shotsame "screenshot key: Home, not used: it opens the menu"
call :log shotsame "test: key 36 pressed, the screenshot key is 0"
set RELINK_TEST_SHOTKEY=
set RELINK_TEST_REPORT=30
set RELINK_TEST_WEB=%SystemRoot%\System32\rundll32.exe
rem the test programs may not start others, except here
set RELINK_TEST_UPDATER=1
call :case report dev "" "Insert (default)" "menu_key=insert"
set RELINK_TEST_UPDATER=
call :log report "report: opening https://github.com/convoyflare/gbf-relink-upscaler/issues/new/choose?gpu="
findstr /r /c:"&system=Windows.201[01].20build" %ROOT%\report\relink_hook.log >nul || (echo   FAIL: the address lacks the system & set /a FAILS+=1)
call :log report "report: browser opened"
findstr /b /c:"system: Windows 1" %ROOT%\report\relink_hook_report.txt || (echo   FAIL: the report does not name the system & set /a FAILS+=1)
set RELINK_TEST_WEB=%SystemRoot%\System32\not_there.exe
call :case reportbad dev "" "Insert (default)" "menu_key=insert"
call :log reportbad "report: browser NOT opened"
set RELINK_TEST_WEB=
set RELINK_TEST_REPORT=

:done
echo.
if %FAILS%==0 (echo MENU KEY TESTS: ALL PASSED) else (echo MENU KEY TESTS: %FAILS% FAILED)
exit /b %FAILS%

rem :log <case> <text that its log must hold>    :ini <case> <start of a line that its ini must hold>
:log
findstr /c:%2 %ROOT%\%1\relink_hook.log || (echo   FAIL: %1: the log lacks %2 & set /a FAILS+=1)
exit /b 0
:ini
findstr /b /c:%2 %ROOT%\%1\relink_hook.ini >nul || (echo   FAIL: %1: relink_hook.ini lacks %2 & set /a FAILS+=1)
exit /b 0

rem :case <name> <dev|rel> <ini content: "" none, "v20" a v20 ini, else one line under [menu]> <expected key label> <expected ini line>
:case
set D=%ROOT%\%1
set B=bin\dev
if "%2"=="rel" set B=bin
rmdir /s /q %D% 2>nul
mkdir %D%
copy /y testrun\fake_game.exe %D%\ >nul
for %%f in (dinput8.dll nvngx_dlss.dll amd_fidelityfx_loader_dx12.dll amd_fidelityfx_upscaler_dx12.dll) do copy /y %B%\%%f %D%\ >nul
if "%~3"=="v20" (
  > %D%\relink_hook.ini (
    echo ; relink_hook settings. Change them in game with the Insert key menu; they are saved here.
    echo [upscaler]
    echo mode=fsr
    echo dlss_quality=custom
    echo dlss_custom_percent=55
    echo [fsr]
    echo quality=balanced
  )
) else if "%~3"=="big" (
  > %D%\relink_hook.ini (
    echo [menu]
    echo menu_key=insert
    echo text_size=200
    echo theme=high_contrast
  )
) else if "%~3"=="graphbl" (
  > %D%\relink_hook.ini (
    echo [menu]
    echo frame_graph=1
    echo frame_graph_corner=bottom_left
  )
) else if "%~3"=="bogus" (
  > %D%\relink_hook.ini (
    echo [menu]
    echo menu_key=banana
    echo screenshot_key=mango
  )
) else if "%~3"=="shotold" (
  mkdir %D%\relink_shots
) else if "%~3"=="shotsame" (
  > %D%\relink_hook.ini (
    echo [menu]
    echo menu_key=home
    echo screenshot_key=home
  )
) else if "%~3"=="graphbad" (
  > %D%\relink_hook.ini (
    echo [menu]
    echo frame_graph=1
    echo frame_graph_corner=banana
  )
) else if not "%~3"=="" (
  > %D%\relink_hook.ini (
    echo [menu]
    echo %~3
  )
)
echo.
echo ################ %1 ^(%2 build, ini: %~3^)
set RELINK_TEST_KEYFILTER=
set RELINK_TEST_PRESS=
if "%2"=="dev" (set RELINK_TEST_KEYFILTER=1& set RELINK_TEST_PRESS=20,40)
if "%1"=="esc" set RELINK_TEST_PRESS=20,40:esc
pushd %D%
"%CD%\fake_game.exe" win > stdout.txt 2>&1
set RC=!errorlevel!
popd
set OK=1
if not "!RC!"=="0" (echo   FAIL: exit code !RC! & set OK=0)
findstr /c:"menu key: %~4" %D%\relink_hook.log >nul || (echo   FAIL: expected "menu key: %~4" & set OK=0)
findstr /b /c:"%~5" %D%\relink_hook.ini >nul || (echo   FAIL: relink_hook.ini lacks "%~5" & set OK=0)
findstr /c:"[game exited normally]" %D%\relink_hook.log >nul || (echo   FAIL: no clean-exit line & set OK=0)
if "%2"=="dev" (
  findstr /c:"key filter self-test (" %D%\relink_hook.log | findstr /e /c:": OK" >nul || (echo   FAIL: key filter self-test & set OK=0)
  findstr /c:"overlay: menu opened" %D%\relink_hook.log >nul || (echo   FAIL: simulated menu key did not open the menu & set OK=0)
  findstr /c:"overlay: menu closed" %D%\relink_hook.log >nul || (echo   FAIL: simulated menu key did not close the menu & set OK=0)
)
findstr /c:"menu key" /c:"self-test" /c:"menu opened" /c:"menu closed" /c:"menu_key" /c:"settings saved" /c:"moved back inside" /c:"ui scale" %D%\relink_hook.log
if !OK!==1 (echo   PASS) else (set /a FAILS+=1)
exit /b 0
