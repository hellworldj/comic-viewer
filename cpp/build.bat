chcp 936 >nul
@echo off
setlocal
cd /d "%~dp0"
rem �� PATH ��û�б��������Զ�ʹ�ñ�����Я������
set MINGW=mingw64\bin
where g++ >nul 2>nul || set PATH=%MINGW%;%PATH%
set CXX=g++
set CC=gcc
set WRC=windres
if not exist dist mkdir dist
if not exist build mkdir build

echo [1/4] ����ͼ����Դ����ɫͼ�� + �汾��Ϣ��
%WRC% --codepage=65001 -I . resources.rc -O coff -o build\app_res.o
if errorlevel 1 exit /b 1

echo [2/4] ���� miniz
%CC% -std=c99 -O2 -c third_party\miniz.c -o build\miniz.o
if errorlevel 1 exit /b 1
%CC% -std=c99 -O2 -c third_party\miniz_tdef.c -o build\miniz_tdef.o
if errorlevel 1 exit /b 1
%CC% -std=c99 -O2 -c third_party\miniz_tinfl.c -o build\miniz_tinfl.o
if errorlevel 1 exit /b 1
%CC% -std=c99 -O2 -c third_party\miniz_zip.c -o build\miniz_zip.o
if errorlevel 1 exit /b 1

echo [3/4] ���벢���������򣨺� libwebp ��̬�⣩
%CXX% -std=c++17 -O2 -municode -mwindows -static -static-libgcc -static-libstdc++ -D_WIN32_WINNT=0x0601 -I third_party\webp main.cpp build\app_res.o build\miniz.o build\miniz_tdef.o build\miniz_tinfl.o build\miniz_zip.o -o "dist\������ͼC++.exe" -Lthird_party\webp -lwebpdemux -lwebp -lsharpyuv -lwindowscodecs -lmsimg32 -lole32 -luuid -loleaut32 -lshlwapi -lshell32 -lcomdlg32 -lcomctl32 -lgdi32 -luser32 -lpthread -ldbghelp
if errorlevel 1 goto fail

echo [4/4] ��ɣ�dist\������ͼC++.exe
exit /b 0

:fail
echo [x] ����ʧ��
exit /b 1