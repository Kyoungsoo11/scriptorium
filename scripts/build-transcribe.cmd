@echo off
rem Builds transcribe.cpp (vendor\transcribe.cpp) with MSVC + Ninja from VS 2022.
rem Usage: scripts\build-transcribe.cmd [cpu|vulkan]
setlocal
set ROOT=%~dp0..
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
set MODE=%1
if "%MODE%"=="" set MODE=cpu
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set "PATH=%VS%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%VS%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;%PATH%"
set EXTRA=-DTRANSCRIBE_VULKAN=OFF
if "%MODE%"=="vulkan" set EXTRA=-DTRANSCRIBE_VULKAN=ON
node "%ROOT%\scripts\patch-transcribe.js" || exit /b 1
rem TRANSCRIBE_GGML_BACKEND_DL + GGML_CPU_ALL_VARIANTS: one build that picks AVX2/AVX-512 at run time,
rem so the binaries work on other people's CPUs too.
rem TRANSCRIBE_USE_OPENMP=OFF: use ggml's native threadpool instead of MSVC vcomp140 OpenMP spin-wait.
cmake -S "%ROOT%\vendor\transcribe.cpp" -B "%ROOT%\build\transcribe-%MODE%" -G Ninja ^
  -DCMAKE_BUILD_TYPE=Release ^
  -DCMAKE_C_FLAGS="/utf-8" ^
  -DCMAKE_CXX_FLAGS="/utf-8" ^
  -DTRANSCRIBE_BUILD_SHARED=ON ^
  -DTRANSCRIBE_GGML_BACKEND_DL=ON ^
  -DGGML_CPU_ALL_VARIANTS=ON ^
  -DTRANSCRIBE_USE_OPENMP=OFF ^
  -DTRANSCRIBE_USE_SYSTEM_BLAS=OFF ^
  -DTRANSCRIBE_BUILD_TESTS=OFF ^
  -DTRANSCRIBE_BUILD_EXAMPLES=OFF ^
  -DTRANSCRIBE_BUILD_TOOLS=OFF ^
  -DTRANSCRIBE_INSTALL=OFF ^
  %EXTRA% || exit /b 1
cmake --build "%ROOT%\build\transcribe-%MODE%" --config Release -j || exit /b 1
echo BUILD OK
