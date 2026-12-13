// 连续看图工具 · C++ 版 版本号（唯一改动点：每次发版只改这一个文件）
//
// 用法：
//   main.cpp      里 #include "version.h"，窗口标题、关于框、log 开头都用这里的值
//   resources.rc  里 #include "version.h"，exe 属性的「文件版本 / 产品版本」跟着一起变
//
// 发版流程：改下面四个数字和日期 → 重新编译 → README / 程序说明的「版本记录」表加一行
#ifndef VIEWER_VERSION_H
#define VIEWER_VERSION_H

#define APP_VER_MAJOR 3
#define APP_VER_MINOR 11
#define APP_VER_PATCH 5

// 字符串形式（窄字符给 rc、宽字符给 Win32）
#define APP_VER_STR  "3.11.5"
#define APP_VER_WSTR L"3.11.5"

// 发版日期（写 yyyy-mm-dd，只给人看）
#define APP_VER_DATE "2026-12-13"
#define APP_VER_DATE_WSTR L"2026-12-13"

// 每一版一句话的说明，用于「关于」框与 log
#define APP_VER_NOTE "慢扫描支持指定文件夹：右键选「指定文件夹慢扫描…」挑一个目录，独立线程提前把它的缩略图缩好入库，不影响当前浏览；另有停止项"
#define APP_VER_NOTE_WSTR L"慢扫描支持指定文件夹：右键选「指定文件夹慢扫描…」挑一个目录，独立线程提前把它的缩略图缩好入库，不影响当前浏览；另有停止项"

#endif // VIEWER_VERSION_H
