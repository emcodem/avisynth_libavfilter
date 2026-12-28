@echo off
rem Windows build. Result: build\bin\avslavfi.dll
rem Usage: build.cmd [cmake configure arguments, e.g. -DFFMPEG_ROOT=C:\ffmpeg-static]
rem Everything it needs is downloaded into deps: gcc with cmake and ninja (WinLibs), and FFmpeg as static libraries.
setlocal
cd /d "%~dp0"
rem the same version as in the image of tools\ffmpeg\build.sh
set GCC=winlibs-x86_64-posix-seh-gcc-16.2.0-mingw-w64ucrt-14.0.0-r2.zip
set GCC_URL=https://github.com/brechtsanders/winlibs_mingw/releases/download/16.2.0posix-14.0.0-ucrt-r2/%GCC%
set GCC_SHA256=d5dbafc4a170e762ca6143151ec918fb9e2c72736fb14cd704abebc6bdd5276a
if not exist deps\gcc\mingw64\bin\g++.exe (
  if not exist deps\gcc mkdir deps\gcc
  curl -L --fail -o deps\gcc\%GCC% %GCC_URL% || exit /b 1
  certutil -hashfile deps\gcc\%GCC% SHA256 | findstr /i %GCC_SHA256% >nul || (echo %GCC%: wrong checksum& exit /b 1)
  %SystemRoot%\System32\tar -xf deps\gcc\%GCC% -C deps\gcc || exit /b 1
  del deps\gcc\%GCC%
)
set PATH=%~dp0deps\gcc\mingw64\bin;%PATH%
rem this cmake knows no certificates by itself
set CMAKE_TLS_CAINFO=%~dp0deps\gcc\mingw64\bin\curl-ca-bundle.crt
set SSL_CERT_FILE=%CMAKE_TLS_CAINFO%
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++ %* || exit /b 1
cmake --build build || exit /b 1
