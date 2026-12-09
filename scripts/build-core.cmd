@echo off
rem Builds native\scriptorium-core.cpp against a transcribe.cpp build (scripts\build-transcribe.cmd first).
rem Usage: scripts\build-core.cmd [cpu|vulkan]
setlocal
set ROOT=%~dp0..
set MODE=%1
if "%MODE%"=="" set MODE=cpu
set T=%ROOT%\vendor\transcribe.cpp
set B=%ROOT%\build\transcribe-%MODE%
set "VS="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" (
  for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
)
if "%VS%"=="" set "VS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools"
if not exist "%VS%\VC\Auxiliary\Build\vcvars64.bat" (
  echo Visual Studio C++ Build Tools not found. >&2
  exit /b 1
)
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
rc /nologo /fo "%B%\scriptorium-core.res" "%ROOT%\native\scriptorium-core.rc" || exit /b 1
cl /nologo /MD /EHsc /O2 /std:c++17 /utf-8 /W3 /D_CRT_SECURE_NO_WARNINGS /DTRANSCRIBE_SHARED ^
  /I "%T%\include" "%ROOT%\native\scriptorium-core.cpp" ^
  /Fo"%B%\scriptorium-core.obj" /Fe"%B%\bin\scriptorium-core.exe" ^
  /link "%B%\scriptorium-core.res" "%B%\src\transcribe.lib" || exit /b 1
echo BUILD OK
