@echo off
chcp 65001 >nul
rem 用 mingw-w64 (posix 线程模型, msvcrt 运行时) 编译连续看图工具 C++ 版 v2
rem 需要 PATH 里有 x86_64-w64-mingw32-g++-posix 和 x86_64-w64-mingw32-gcc
setlocal
cd /d "%~dp0"

set CXX=x86_64-w64-mingw32-g++-posix
set CC=x86_64-w64-mingw32-gcc
where %CXX% >nul 2>nul || (
  echo [!] 没找到 %CXX%，改下面两行指向你的 mingw-w64（须 posix 线程模型）
  set CXX=g++
  set CC=gcc
)

if not exist dist mkdir dist
if not exist build mkdir build

echo [1/2] 编译 miniz
%CXX% --version >nul 2>nul || exit /b 1
%CC% -std=c99 -O2 -c third_party\miniz.c      -o build\miniz.o      || exit /b 1
%CC% -std=c99 -O2 -c third_party\miniz_tdef.c -o build\miniz_tdef.o || exit /b 1
%CC% -std=c99 -O2 -c third_party\miniz_tinfl.c -o build\miniz_tinfl.o || exit /b 1
%CC% -std=c99 -O2 -c third_party\miniz_zip.c  -o build\miniz_zip.o  || exit /b 1

echo [2/2] 编译主程序
%CXX% -std=c++17 -O2 -municode -mwindows -static -static-libgcc -static-libstdc++ ^
  -D_WIN32_WINNT=0x0601 main.cpp ^
  build\miniz.o build\miniz_tdef.o build\miniz_tinfl.o build\miniz_zip.o ^
  -o "dist\连续看图C++.exe" ^
  -lwindowscodecs -lole32 -luuid -loleaut32 -lshlwapi -lshell32 -lcomdlg32 -lcomctl32 -lgdi32 -luser32 -lpthread
if errorlevel 1 (
  echo [x] 编译失败
  exit /b 1
)
echo [ok] dist\连续看图C++.exe
