@echo off
cd /d "%~dp0"
where cl >nul 2>nul && goto build
set "VSI=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer"
if not exist "%VSI%\vswhere.exe" goto notools
set "VSDIR="
pushd "%VSI%"
for /f "usebackq delims=" %%i in (`.\vswhere.exe -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
popd
if not defined VSDIR goto notools
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat"
:build
cl /nologo /O2 /EHsc /std:c++17 /MT /DUNICODE /D_UNICODE rec.cpp /Fe:LiteRec.exe /link /SUBSYSTEM:WINDOWS
if errorlevel 1 goto failed
echo Built LiteRec.exe
if not defined CI pause
exit /b 0
:notools
echo C++ compiler not found. Install "Build Tools for Visual Studio"
echo and tick "Desktop development with C++", then run this again.
:failed
echo BUILD FAILED
if not defined CI pause
exit /b 1
