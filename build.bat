@echo off
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "K:\Games and other\Xbox Emulator\Quicksilver"
del /q quicksilver.asi 2>nul
cl /nologo /std:c++20 /O2 /EHsc /MT /LD main.cpp /I "K:\Games and other\Xbox Emulator\Quicksilver\include" /Fe:quicksilver.asi /Fo:obj\
if errorlevel 1 (
  echo BUILD_EXIT=%ERRORLEVEL%
  exit /b 1
)
rem the plugin folder is locked while the game runs, so the copy is manual:
rem   copy quicksilver.asi "C:\Users\vsile\AppData\Local\CNF-Larp-AMD\bin\plugins\"
echo BUILD_EXIT=0
