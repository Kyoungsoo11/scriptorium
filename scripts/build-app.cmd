@echo off
rem Builds native\scriptorium-app.cpp into build\app\Scriptorium.exe (the tray app).
rem Needs only VS 2022 (Build Tools, Community, Pro or Enterprise): no transcribe.cpp, no extra SDKs.
rem Usage: scripts\build-app.cmd
setlocal
set ROOT=%~dp0..
set OUT=%ROOT%\build\app
set "VS="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" (
  for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
)
if "%VS%"=="" set "VS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools"
if not exist "%VS%\VC\Auxiliary\Build\vcvars64.bat" (
  echo Visual Studio C++ Build Tools not found. Install VS 2022 Build Tools or Community with C++ desktop workload. >&2
  exit /b 1
)
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist "%OUT%" mkdir "%OUT%"
rc /nologo /fo "%OUT%\scriptorium-app.res" "%ROOT%\native\scriptorium-app.rc" || exit /b 1
cl /nologo /MT /EHsc /O2 /std:c++17 /utf-8 /W4 /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS ^
  "%ROOT%\native\scriptorium-app.cpp" /Fo"%OUT%\scriptorium-app.obj" /Fe"%OUT%\Scriptorium.exe" ^
  /link /SUBSYSTEM:WINDOWS "%OUT%\scriptorium-app.res" user32.lib shell32.lib comctl32.lib comdlg32.lib gdi32.lib advapi32.lib || exit /b 1
echo BUILD OK
