@echo off
rem Builds openal32.dll (the proxy). Pass "release" to leave out the dev test harness
rem (_local\harness\testharness.h), which release.bat requires. "droplog" is a release build that
rem also logs every generated item to vultra_drops.csv: for personal use, never ship it.
setlocal
rem Use the newest Visual Studio (or Build Tools) with the C++ tools, and its default Windows SDK.
rem A stray quote in PATH or a VSINSTALLDIR left by an old install breaks vcvars32.bat, so drop both.
set "PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer;%PATH:"=%"
set "VSINSTALLDIR="
set "VSDIR="
for /f "delims=" %%I in ('vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath') do set "VSDIR=%%I"
if not defined VSDIR (echo BUILD FAILED: no Visual Studio with the C++ tools found & exit /b 1)
call "%VSDIR%\VC\Auxiliary\Build\vcvars32.bat" >nul
if errorlevel 1 (echo BUILD FAILED: could not set up the compiler & exit /b 1)
echo Using MSVC %VCToolsVersion%, Windows SDK %WindowsSDKVersion:\=%

set EXTRA=
if /i "%~1"=="release" set EXTRA=/DVULTRA_NO_TEST_HARNESS
if /i "%~1"=="droplog" set EXTRA=/DVULTRA_NO_TEST_HARNESS /DVULTRA_DROP_LOG

cd /d "%~dp0"
del /q openal32.dll openal32.lib openal32.exp dllmain.obj vultra.res 2>nul
rc /nologo /fo vultra.res vultra.rc
if errorlevel 1 (echo BUILD FAILED & exit /b 1)
cl /nologo /LD /O2 /MT /EHsc /DNDEBUG %EXTRA% dllmain.cpp vultra.res /link /OUT:openal32.dll /MACHINE:X86
if errorlevel 1 (echo BUILD FAILED & exit /b 1)
if defined EXTRA (echo BUILD OK - no test harness: %EXTRA%) else (echo BUILD OK)
endlocal
