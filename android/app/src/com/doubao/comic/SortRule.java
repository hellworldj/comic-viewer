package com.doubao.comic;

import android.content.Context;
import android.content.SharedPreferences;

import java.util.Comparator;

/**
 * 排序规则与「每个文件夹记住自己的排序」——和桌面 C++ 版对齐：
 *  - 进「只有图片」的目录：文件名升序
 *  - 进「还有子文件夹 / 压缩包」的目录：保持当前排序
 *  - 返回上级：还原上一层原来的排序
 *  - 文件夹 / 压缩包永远排在图片前面
 */
final class SortRule {
    static final int NAME_ASC = 0, NAME_DESC = 1, TIME_ASC = 2, TIME_DESC = 3;

    private static final String P = "sort_mem";      // path -> mode

    private SortRule() { }

    static String label(int m) {
        switch (m) {
            case NAME_DESC: return "文件名 ↓";
            case TIME_ASC: return "修改时间 ↑";
            case TIME_DESC: return "修改时间 ↓";
            default: return "文件名 ↑";
        }
    }

    static int defaultMode(Context c) {
        return c.getSharedPreferences("cfg", Context.MODE_PRIVATE).getInt("sort", NAME_ASC);
    }

    static void setDefaultMode(Context c, int m) {
        c.getSharedPreferences("cfg", Context.MODE_PRIVATE).edit().putInt("sort", m).apply();
    }

    private static String key(String path) {
        if (path == null) return "";
        String k = path.replace('\\', '/');
        while (k.endsWith("/")) k = k.substring(0, k.length() - 1);
        return k.toLowerCase();
    }

    static void remember(Context c, String dir, int mode) {
        if (dir == null || dir.isEmpty()) return;
        c.getSharedPreferences(P, Context.MODE_PRIVATE).edit()
                .putInt(key(dir), mode).apply();
    }

    /** 没记过返回 -1 */
    static int recall(Context c, String dir) {
        SharedPreferences sp = c.getSharedPreferences(P, Context.MODE_PRIVATE);
        String k = key(dir);
        return sp.contains(k) ? sp.getInt(k, -1) : -1;
    }

    /** 名字 / 时间，升 / 降；时间相同回落到名字，保证顺序稳定 */
    static int cmp(String na, long ta, String nb, long tb, int mode) {
        if (mode == TIME_ASC || mode == TIME_DESC) {
            int c = Long.compare(ta, tb);
            if (c != 0) return (mode == TIME_ASC) ? c : -c;
            return ImgNames.compareNatural(na, nb);
        }
        int c = ImgNames.compareNatural(na, nb);
        return (mode == NAME_DESC) ? -c : c;
    }

    static Comparator<Book> bookCmp(final int mode) {
        return new Comparator<Book>() {
            public int compare(Book a, Book b) {
                if (a.isDir != b.isDir) return a.isDir ? -1 : 1;     // 文件夹 / 压缩包在前
                return cmp(a.name, a.time, b.name, b.time, mode);
            }
        };
    }
}
