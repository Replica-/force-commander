@echo off
rem Builds FCLauncher.exe (32-bit, Release) into build\. Pass "install" to also copy it into game\.
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS (echo Visual Studio C++ build tools not found. & exit /b 1)
call "%VS%\VC\Auxiliary\Build\vcvars32.bat" >nul || exit /b 1
cd /d "%~dp0"
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release || exit /b 1
cmake --build build || exit /b 1
if /i "%~1"=="install" (
  tasklist /fi "imagename eq focom.exe" | find /i "focom.exe" >nul && (echo The game is running; close it before installing. & exit /b 1)
  if not exist game\Resource\focom.exe (echo game\ has no Force Commander copy, skipping install. & exit /b 0)
  copy /y build\FCLauncher.exe game\ >nul && copy /y build\fcfix.dll game\ >nul && echo Installed FCLauncher.exe and fcfix.dll to game\
)
