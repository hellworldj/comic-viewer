package com.doubao.comic;

/** 书柜里的一格：一个漫画文件夹，或者一个 zip/rar/7z */
final class Book {
    String path;        // 文件夹绝对路径，或压缩包绝对路径
    String name;        // 显示名
    boolean isDir;      // true=文件夹 false=压缩包
    long time;          // 修改时间，用来按时间排序
    int count;          // 图片张数（估算，探不到就是 -1）
    String coverSpec;   // 用户选的封皮：文件夹里=图片文件名；压缩包=包内条目名；null=没设

    Book(String path, String name, boolean isDir, long time) {
        this.path = path;
        this.name = name;
        this.isDir = isDir;
        this.time = time;
        this.count = -1;
    }
}
