@echo off
rem Builds whisper.cpp (vendor\whisper.cpp) with MSVC + Ninja from VS 2022.
rem Usage: scripts\build-whisper.cmd [cpu|vulkan]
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
set EXTRA=-DGGML_VULKAN=OFF
if "%MODE%"=="vulkan" set EXTRA=-DGGML_VULKAN=ON
node "%ROOT%\scripts\patch-whisper.js" || exit /b 1
rem GGML_NATIVE=OFF + GGML_CPU_ALL_VARIANTS: one build that picks AVX2/AVX-512 at run time,
rem so the binaries work on other people's CPUs too (needs GGML_BACKEND_DL).
rem GGML_OPENMP=OFF: use ggml's own lightweight threadpool instead of MSVC vcomp140 OpenMP spin-wait.
cmake -S "%ROOT%\vendor\whisper.cpp" -B "%ROOT%\build\whisper-%MODE%" -G Ninja ^
  -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=ON -DGGML_NATIVE=OFF ^
  -DGGML_BACKEND_DL=ON -DGGML_CPU_ALL_VARIANTS=ON -DGGML_OPENMP=OFF %EXTRA% ^
  -DWHISPER_BUILD_EXAMPLES=OFF -DWHISPER_BUILD_TESTS=OFF -DWHISPER_BUILD_SERVER=OFF -DWHISPER_SDL2=OFF || exit /b 1
cmake --build "%ROOT%\build\whisper-%MODE%" --config Release -j || exit /b 1
echo BUILD OK
