@echo off
setlocal
cd /d "%~dp0"

set "VSDIR="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto no_vswhere

"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath > "%TEMP%\qs_vsdir.txt" 2>nul
for /f "usebackq delims=" %%i in ("%TEMP%\qs_vsdir.txt") do set "VSDIR=%%i"
del "%TEMP%\qs_vsdir.txt" 2>nul
if not defined VSDIR goto no_vsdir

call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
if errorlevel 1 goto no_vcvars

if not exist "obj" mkdir "obj"
del /q quicksilver.asi 2>nul
cl /nologo /std:c++20 /O2 /EHsc /MT /LD main.cpp /I "%~dp0include" /Fe:quicksilver.asi /Fo:obj\
if errorlevel 1 goto build_failed

echo BUILD_EXIT=0
exit /b 0

:no_vswhere
echo BUILD_EXIT=1 - vswhere not found
exit /b 1
:no_vsdir
echo BUILD_EXIT=1 - Visual Studio C++ tools not found
exit /b 1
:no_vcvars
echo BUILD_EXIT=1 - vcvars64 failed
exit /b 1
:build_failed
echo BUILD_EXIT=%ERRORLEVEL%
exit /b 1
