chcp 936 >nul
@echo off
setlocal
cd /d "%~dp0"
rem 若 PATH 里没有编译器，自动使用本机便携工具链
set MINGW=mingw64\bin
where g++ >nul 2>nul || set PATH=%MINGW%;%PATH%
set CXX=g++
set CC=gcc
set WRC=windres
if not exist dist mkdir dist
if not exist build mkdir build

echo [1/4] 编译图标资源（三色图标 + 版本信息）
%WRC% --codepage=65001 -I . resources.rc -O coff -o build\app_res.o
if errorlevel 1 exit /b 1

echo [2/4] 编译 miniz
%CC% -std=c99 -O2 -c third_party\miniz.c -o build\miniz.o
if errorlevel 1 exit /b 1
%CC% -std=c99 -O2 -c third_party\miniz_tdef.c -o build\miniz_tdef.o
if errorlevel 1 exit /b 1
%CC% -std=c99 -O2 -c third_party\miniz_tinfl.c -o build\miniz_tinfl.o
if errorlevel 1 exit /b 1
%CC% -std=c99 -O2 -c third_party\miniz_zip.c -o build\miniz_zip.o
if errorlevel 1 exit /b 1

echo [3/4] 编译并链接主程序（含 libwebp 静态库）
%CXX% -std=c++17 -O2 -municode -mwindows -static -static-libgcc -static-libstdc++ -D_WIN32_WINNT=0x0601 -I third_party\webp main.cpp build\app_res.o build\miniz.o build\miniz_tdef.o build\miniz_tinfl.o build\miniz_zip.o -o "dist\连续看图C++.exe" -Lthird_party\webp -lwebpdemux -lwebp -lsharpyuv -lwindowscodecs -lmsimg32 -lole32 -luuid -loleaut32 -lshlwapi -lshell32 -lcomdlg32 -lcomctl32 -lgdi32 -luser32 -lpthread
if errorlevel 1 goto fail

echo [4/4] 完成：dist\连续看图C++.exe
exit /b 0

:fail
echo [x] 编译失败
exit /b 1