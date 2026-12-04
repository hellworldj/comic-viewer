package com.doubao.comic;

import java.io.IOException;

/**
 * 统一图源：目录 / zip / rar / 7z 都只对外暴露「第 i 页的原始图片字节」。
 * 本文件不依赖任何 android 类，方便在普通 JVM 上单独测试解包逻辑。
 */
public interface Source {
    String label();

    int size();

    String name(int i);

    /** 取第 i 页原始字节（未解码）。实现方保证不返回 null，失败抛 IOException */
    byte[] load(int i) throws IOException;

    void close();

    /** 压缩包内部的当前子目录（普通目录图源返回空串） */
    default String prefix() { return ""; }

    /** 当前层级的直接子目录名，菜单里给用户跳转用 */
    default String[] subDirs() { return new String[0]; }
}
