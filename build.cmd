@echo off
rem Builds relink_hook with the VS 2022 toolchain (x64):
rem   bin\dinput8.dll       release: what ships. No test switches, no debug keys, short support log.
rem   bin\dev\dinput8.dll   developer build (RELINK_DEV): test switches, F9/F10/F11, full log. Used by test\*.cmd.
rem   build.cmd dev         the developer build only (quick, for test\*.cmd).
rem   build.cmd analyze     static analysis only (cl /analyze), no output DLL.
rem Dear ImGui is expected in ..\sdk\imgui (v1.93.1), the DLSS SDK in ..\sdk\DLSS (v310.9.16),
rem the FidelityFX SDK files in ..\sdk\FidelityFX (v2.4.0: api, upscaler and framegeneration headers, signedbin DLLs),
rem the Intel XeSS SDK in ..\sdk\XeSS (v3.0.2: inc\xess headers, bin\libxess.dll, libxess_fg.dll, libxell.dll).
rem Hardening: /GS /sdl /guard:cf (control-flow guard), /CETCOMPAT (shadow stack), ASLR (high entropy), DEP.
setlocal
if not defined VSCMD_VER (call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1)
cd /d "%~dp0"
set IMGUI=..\sdk\imgui
set NGX=..\sdk\DLSS
rem short junction: the SDK's own relative includes (..\..\api\include\...) exceed MAX_PATH under deep folders
if not exist ..\sdk\ffx mklink /J ..\sdk\ffx ..\sdk\FidelityFX\Kits\FidelityFX >nul
set FFX=..\sdk\ffx
if not exist "%IMGUI%\imgui.h" (echo Dear ImGui not found in %IMGUI% & exit /b 1)
if not exist "%NGX%\include\nvsdk_ngx.h" (echo DLSS SDK not found in %NGX% & exit /b 1)
set AL2=..\sdk\AntiLag2
if not exist "%AL2%\ffx_antilag2_dx11.h" (echo AMD Anti-Lag 2 SDK not found in %AL2% & exit /b 1)
if not exist "%FFX%\upscalers\include\ffx_upscale.h" (echo FidelityFX SDK not found in %FFX% & exit /b 1)
if not exist "%FFX%\framegeneration\include\ffx_framegeneration.h" (echo FidelityFX frame generation headers not found in %FFX% & exit /b 1)
set XESS=..\sdk\XeSS
if not exist "%XESS%\inc\xess\xess_d3d12.h" (echo Intel XeSS SDK not found in %XESS% & exit /b 1)
set INC=/I"%IMGUI%" /I"%IMGUI%\backends" /I"%NGX%\include" /I"%FFX%\api\include" /I"%FFX%\upscalers\include" /I"%FFX%\framegeneration\include" /I"%AL2%" /I"%XESS%\inc"
set SRC=src\hook.cpp src\overlay.cpp src\dlss.cpp src\fsr.cpp src\fsr11.cpp src\verify.cpp src\latency.cpp src\xess.cpp src\autores.cpp src\cardload.cpp src\rtkeep.cpp src\motionsharp.cpp src\hdrmod.cpp src\fgunder.cpp src\steptrace.cpp src\gpuprof.cpp src\lighting.cpp src\lang.cpp src\gamefind.cpp src\framegen.cpp src\fgshow.cpp src\fgbehind.cpp src\dlssg.cpp src\fsrfg.cpp
set CFLAGS=/nologo /std:c++17 /O2 /MT /W4 /EHsc /GS /sdl /guard:cf /DUNICODE /D_UNICODE /Zi
rem The .pdb files (bin\dinput8.pdb, bin\dev\dinput8.pdb) stay local: they turn "dinput8.dll+0x..." in a user's log
rem into a source line. Do not ship them.
rem Privacy: the release DLL must not contain the build folder path (it holds the Windows user name):
rem /PDBALTPATH keeps only the PDB file name, and NDEBUG removes ImGui asserts, which embed source file paths.

if /i "%1"=="analyze" (
  if not exist obj\analyze mkdir obj\analyze
  cl %CFLAGS% /Fdobj\analyze\ /analyze /analyze:external- /external:anglebrackets /external:W0 %INC% /c /Foobj\analyze\ %SRC% || exit /b 1
  echo ANALYZE DONE
  exit /b 0
)

if not exist bin\dev mkdir bin\dev
if not exist obj\rel mkdir obj\rel
if not exist obj\dev mkdir obj\dev
if not exist obj\imgui_np mkdir obj\imgui_np
rem ImGui objects are rebuilt only when missing (they never change here)
if not exist obj\imgui_np\imgui_widgets.obj (
  cl /nologo /c /std:c++17 /O2 /MT /W3 /EHsc /GS /guard:cf /DNDEBUG /DIMGUI_IMPL_WIN32_DISABLE_GAMEPAD /I"%IMGUI%" /Foobj\imgui_np\ ^
     "%IMGUI%\imgui.cpp" "%IMGUI%\imgui_draw.cpp" "%IMGUI%\imgui_tables.cpp" "%IMGUI%\imgui_widgets.cpp" ^
     "%IMGUI%\backends\imgui_impl_dx11.cpp" "%IMGUI%\backends\imgui_impl_win32.cpp" || exit /b 1
)
if /i not "%1"=="dev" call :one rel bin "/DNDEBUG" || exit /b 1
call :one dev bin\dev "/DRELINK_DEV" || exit /b 1
for %%d in (bin bin\dev) do (
  copy /y "%NGX%\lib\Windows_x86_64\rel\nvngx_dlss.dll" %%d\ >nul || exit /b 1
  copy /y "%FFX%\signedbin\amd_fidelityfx_loader_dx12.dll" %%d\ >nul || exit /b 1
  copy /y "%FFX%\signedbin\amd_fidelityfx_upscaler_dx12.dll" %%d\ >nul || exit /b 1
  copy /y "%XESS%\bin\libxess.dll" %%d\ >nul || exit /b 1
)
rem frame generation (src\framegen.cpp)
for %%d in (bin bin\dev) do for %%f in (libxess_fg.dll libxell.dll) do copy /y "%XESS%\bin\%%f" %%d\ >nul || exit /b 1
for %%d in (bin bin\dev) do for %%f in ("%NGX%\lib\Windows_x86_64\rel\nvngx_dlssg.dll" "%FFX%\signedbin\amd_fidelityfx_framegeneration_dx12.dll") do copy /y %%f %%d\ >nul || exit /b 1
echo BUILD OK
exit /b 0

:one
rem menu translations (src\lang\*.po) as resources
rc /nologo /i src /fo obj\%1\lang.res src\lang.rc || exit /b 1
cl %CFLAGS% /Fdobj/%1/ %~3 %INC% /Foobj\%1\ %SRC% %~4 ^
   obj\imgui_np\imgui.obj obj\imgui_np\imgui_draw.obj obj\imgui_np\imgui_tables.obj obj\imgui_np\imgui_widgets.obj ^
   obj\imgui_np\imgui_impl_dx11.obj obj\imgui_np\imgui_impl_win32.obj obj\%1\lang.res ^
   /link /DEBUG:FULL /OPT:REF /OPT:ICF /PDB:%2/dinput8.pdb /PDBALTPATH:dinput8.pdb /DLL /DEF:src\dinput8.def /OUT:%2\dinput8.dll /GUARD:CF /CETCOMPAT /DYNAMICBASE /HIGHENTROPYVA /NXCOMPAT ^
   user32.lib d3d11.lib dxgi.lib d3dcompiler.lib imm32.lib dwmapi.lib advapi32.lib ^
   "%NGX%\lib\Windows_x86_64\x64\nvsdk_ngx_s.lib" || exit /b 1
exit /b 0
