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
#define APP_VER_PATCH 11

// 字符串形式（窄字符给 rc、宽字符给 Win32）
#define APP_VER_STR  "3.11.11"
#define APP_VER_WSTR L"3.11.11"

// 发版日期（写 yyyy-mm-dd，只给人看）
#define APP_VER_DATE "2026-12-16"
#define APP_VER_DATE_WSTR L"2026-12-16"

// 每一版一句话的说明，用于「关于」框与 log
#define APP_VER_NOTE L"递归慢扫描真正可续：进度按起始目录记在 offscanprog.ini（每 20 张+停止+退出时落盘），重开从上次做完的那张往后扫，前面的一张都不再打开；菜单合并成「递归慢扫描当前文件夹」+「跟随文件夹：点哪个文件夹就扫哪个」，去掉冗余的「立即从头」"
#define APP_VER_NOTE_WSTR APP_VER_NOTE

#endif // VIEWER_VERSION_H
