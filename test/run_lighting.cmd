@echo off
rem Tests the lighting switches of the developer build (src\lighting.cpp) without the game: test\lighting_test.cpp.
rem Optional argument: the path of your own granblue_fantasy_relink.exe. It is only read; then the game code the
rem switches rely on is the real one.
setlocal
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0.."
if not exist obj\lighting mkdir obj\lighting
cl /nologo /std:c++17 /O2 /W4 /EHsc /MT /DUNICODE /D_UNICODE /Foobj\lighting\ test\lighting_test.cpp /link /OUT:obj\lighting\lighting_test.exe user32.lib || (echo lighting_test build failed & exit /b 1)
obj\lighting\lighting_test.exe || exit /b 1
if "%~1"=="" exit /b 0
echo.
echo With the game's own code:
obj\lighting\lighting_test.exe "%~1"
exit /b %errorlevel%
