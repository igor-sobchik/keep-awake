@echo off
rem Builds bin\KeepAwake.exe and bin\keepawake-cli.exe with MSVC (VS 2022 Build Tools or newer).
setlocal
cd /d "%~dp0"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (echo MSVC C++ tools not found & exit /b 1)
set "PATH=%PATH%;%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1

if not exist build mkdir build
if not exist bin mkdir bin

rem A running tray app locks its exe.
if exist bin\keepawake-cli.exe bin\keepawake-cli.exe quit >nul 2>&1
rem MCP clients may be running keepawake-cli.exe: a running exe can be renamed, not overwritten.
del /q build\*.old.exe >nul 2>&1
if exist bin\keepawake-cli.exe move /y bin\keepawake-cli.exe build\keepawake-cli.%RANDOM%.old.exe >nul

set CF=/nologo /std:c++17 /O2 /W3 /EHsc /utf-8 /MT /DUNICODE /D_UNICODE /Fobuild\

cl %CF% src\icongen.cpp src\icons.cpp /Fe:build\icongen.exe /link /SUBSYSTEM:CONSOLE || exit /b 1
build\icongen.exe ico res\keepawake.ico || exit /b 1
build\icongen.exe preview build\icons-preview.png || exit /b 1

rc /nologo /fo build\app.res res\app.rc || exit /b 1
rc /nologo /fo build\cli.res res\cli.rc || exit /b 1

cl %CF% src\app.cpp src\icons.cpp build\app.res /Fe:bin\KeepAwake.exe /link /SUBSYSTEM:WINDOWS || exit /b 1
cl %CF% src\cli.cpp build\cli.res /Fe:bin\keepawake-cli.exe /link /SUBSYSTEM:CONSOLE || exit /b 1

echo.
echo Built bin\KeepAwake.exe and bin\keepawake-cli.exe
