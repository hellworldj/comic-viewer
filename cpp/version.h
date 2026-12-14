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
#define APP_VER_PATCH 12

// 字符串形式（窄字符给 rc、宽字符给 Win32）
#define APP_VER_STR  "3.11.12"
#define APP_VER_WSTR L"3.11.12"

// 发版日期（写 yyyy-mm-dd，只给人看）
#define APP_VER_DATE "2026-12-17"
#define APP_VER_DATE_WSTR L"2026-12-17"

// 每一版一句话的说明，用于「关于」框与 log
#define APP_VER_NOTE L"目录级缩略图索引：每个文件夹在 thumbdir_00..49.idx 里记一条（图片数/已入库数/目录修改时间），50 片按目录哈希分片、启动读进内存、查一个目录 O(1)；整目录已缩完且没改动过就直接跳过，一张文件头都不开。右键可查「这个文件夹的缩略图读过没有」"
#define APP_VER_NOTE_WSTR APP_VER_NOTE

#endif // VIEWER_VERSION_H
