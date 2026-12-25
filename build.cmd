@echo off
rem Windows build with CMake + Ninja from the Visual Studio Build Tools. Result: build\bin
rem Usage: build.cmd [cmake configure arguments, e.g. -DFFMPEG_ROOT=C:\ffmpeg]
setlocal
if "%VCVARS%"=="" set VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat
call "%VCVARS%" >nul || exit /b 1
cd /d "%~dp0"
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release %* || exit /b 1
cmake --build build || exit /b 1
