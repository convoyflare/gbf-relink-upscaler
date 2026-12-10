@echo off
rem Smooth Motion / Steam overlay style layer test (fake game "layer" mode, no game needed). v20.1 crashed a few
rem seconds after launch with NVIDIA Smooth Motion on: the driver makes a second swapchain inside the game's
rem CreateSwapChainForHwnd, and the Steam overlay chains to what the swapchain vtable holds, which with the old
rem class-wide vtable patch was this mod's hook -> endless ResizeBuffers loop -> stack overflow.
rem   run_layer.cmd           developer and release builds: must run clean, the layer's swapchain left alone,
rem                           the layer never forwarded to the mod (it only ever sees dxgi's own functions)
rem   run_layer.cmd old <dll> any other dinput8.dll (e.g. v20.1): only reports what happens (v20.1 loops on the
rem                           first Present: killed after 60 s, exit code 124)
rem Exit code 3 from the fake game = skipped (dxgi functions could not be found unhooked).
setlocal enabledelayedexpansion
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0.."
set ROOT=testrun_layer
if not exist %ROOT% mkdir %ROOT%
if not exist obj\layer mkdir obj\layer
cl /nologo /std:c++17 /O2 /MT /EHsc /Foobj\layer\ test\fake_game.cpp /link /OUT:%ROOT%\fake_game.exe bin\dev\dinput8.lib d3d11.lib >nul || (echo fake_game build failed & exit /b 1)
set FAILS=0
if /i "%1"=="old" (
  call :run old "%~2"
  type %ROOT%\old\stdout.txt
  echo ===== log tail =====
  powershell -NoProfile -Command "Get-Content '%ROOT%\old\relink_hook.log' -Tail 12"
  echo exit code !RC!
  exit /b 0
)
call :case dev bin\dev\dinput8.dll
call :case release bin\dinput8.dll
echo.
if %FAILS%==0 (echo LAYER TESTS: ALL PASSED) else (echo LAYER TESTS: %FAILS% FAILED)
exit /b %FAILS%

:run
set D=%ROOT%\%1
rmdir /s /q %D% 2>nul
mkdir %D%
copy /y %ROOT%\fake_game.exe %D%\ >nul
copy /y "%~2" %D%\dinput8.dll >nul
for %%f in (nvngx_dlss.dll amd_fidelityfx_loader_dx12.dll amd_fidelityfx_upscaler_dx12.dll) do copy /y bin\%%f %D%\ >nul
echo.
echo ################ %1 ^(%~2^)
pushd %D%
rem 60 s limit: a hook loop through tail calls spins forever instead of overflowing the stack (exit code 124 then)
powershell -NoProfile -Command "$p = Start-Process -FilePath '.\fake_game.exe' -ArgumentList 'layer' -NoNewWindow -PassThru -RedirectStandardOutput 'stdout.txt' -RedirectStandardError 'stderr.txt'; if (-not $p.WaitForExit(60000)) { $p.Kill(); exit 124 }; exit $p.ExitCode"
set RC=!errorlevel!
popd
exit /b 0

:case
call :run %1 %2
set D=%ROOT%\%1
set L=%D%\relink_hook.log
set S=%D%\stdout.txt
if "!RC!"=="3" (echo   SKIP: & findstr /c:"layer: SKIP" %S% & exit /b 0)
set OK=1
if not "!RC!"=="0" (echo   FAIL: exit code !RC! & set OK=0)
findstr /c:"[game exited normally]" %L% >nul || (echo   FAIL: no clean-exit line in relink_hook.log & set OK=0)
findstr /c:"exception 0x" %L% >nul && (echo   FAIL: exception in relink_hook.log & set OK=0)
findstr /c:"hook cycle" %L% >nul && (echo   FAIL: hook cycle stopped & set OK=0)
findstr /c:"overlay: ImGui" %L% >nul || (echo   FAIL: menu not initialised on the swapchain & set OK=0)
findstr /c:"another layer's own), left alone" %L% >nul || (echo   FAIL: the layer's own swapchain was not left alone & set OK=0)
findstr /c:"uses its own vtable copy" %L% >nul || (echo   FAIL: game swapchain not hooked & set OK=0)
findstr /c:"layer: own swapchain ResizeBuffers 0x00000000" %S% >nul || (echo   FAIL: layer's own ResizeBuffers failed & set OK=0)
findstr /c:"ResizeBuffers 3840x2160 0x00000000" %S% >nul || (echo   FAIL: game's ResizeBuffers failed & set OK=0)
findstr /r /c:"layer: noted swapchain .*hooked" %S% >nul && (echo   FAIL: the layer saw a hooked swapchain vtable & set OK=0)
findstr /c:", 0 forwarded" %S% >nul || (echo   FAIL: the layer forwarded calls to a hook & set OK=0)
findstr /b /c:"layer:" /c:"ResizeBuffers" %S%
findstr /c:"overlay: swapchain" /c:"hook cycle" %L%
if !OK!==1 (echo   PASS) else (set /a FAILS+=1)
exit /b 0
