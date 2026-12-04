package com.doubao.comic;

import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Matrix;
import android.graphics.Paint;
import android.graphics.Rect;

import java.io.File;
import java.io.FileOutputStream;
import java.security.MessageDigest;
import java.util.ArrayList;

/** 封皮：用户指定优先，没有就取这本书里最前面几张图拼一张「多图封面」 */
final class CoverStore {
    private static final String P = "cover";

    private CoverStore() { }

    private static String key(String path) {
        String k = path == null ? "" : path.replace('\\', '/');
        while (k.endsWith("/")) k = k.substring(0, k.length() - 1);
        return k.toLowerCase();
    }

    static String spec(Context c, Book b) {
        SharedPreferences sp = c.getSharedPreferences(P, Context.MODE_PRIVATE);
        String k = key(b.path);
        return sp.contains(k) ? sp.getString(k, null) : null;
    }

    static void setSpec(Context c, Book b, String spec) {
        c.getSharedPreferences(P, Context.MODE_PRIVATE).edit().putString(key(b.path), spec).apply();
        dropCache(c, b);
    }

    static void clearSpec(Context c, Book b) {
        c.getSharedPreferences(P, Context.MODE_PRIVATE).edit().remove(key(b.path)).apply();
        dropCache(c, b);
    }

    static File cacheDir(Context c) {
        File d = new File(c.getCacheDir(), "covers");
        if (!d.exists()) d.mkdirs();
        return d;
    }

    private static String md5(String s) {
        try {
            MessageDigest md = MessageDigest.getInstance("MD5");
            byte[] b = md.digest(s.getBytes("UTF-8"));
            StringBuilder sb = new StringBuilder();
            for (byte x : b) sb.append(String.format("%02x", x));
            return sb.toString();
        } catch (Throwable t) {
            return Integer.toHexString(s.hashCode());
        }
    }

    private static File cacheFile(Context c, Book b) {
        String spec = spec(c, b);
        return new File(cacheDir(c), md5(b.path + "|" + b.time + "|" + (spec == null ? "" : spec)) + ".png");
    }

    static void dropCache(Context c, Book b) {
        try {
            File f = cacheFile(c, b);
            if (f.exists()) f.delete();
        } catch (Throwable ignored) { }
    }

    /** 拿封面：先看缓存文件，再现场生成；失败返回 null（界面上画文件夹图标） */
    static Bitmap load(Context c, Book b) {
        try {
            File f = cacheFile(c, b);
            if (f.exists()) {
                BitmapFactory.Options o = new BitmapFactory.Options();
                o.inPreferredConfig = Bitmap.Config.RGB_565;
                Bitmap bm = BitmapFactory.decodeFile(f.getAbsolutePath(), o);
                if (bm != null) return bm;
                f.delete();
            }
            Bitmap made = make(c, b, 380, 540);
            if (made != null) {
                try {
                    FileOutputStream out = new FileOutputStream(f);
                    made.compress(Bitmap.CompressFormat.PNG, 100, out);
                    out.close();
                } catch (Throwable ignored) { }
            }
            return made;
        } catch (Throwable t) {
            return null;
        }
    }

    // ---------------- 生成封面 ----------------

    static Bitmap make(Context c, Book b, int w, int h) throws Exception {
        Source src = null;
        try {
            src = open(c, b);
            if (src == null || src.size() == 0) return null;
            String spec = spec(c, b);
            ArrayList<Integer> idx = new ArrayList<>();
            if (spec != null) {
                for (int i = 0; i < src.size(); i++) {
                    if (spec.equals(src.name(i))) { idx.add(i); break; }
                }
                if (idx.isEmpty()) idx.add(0);
            } else {
                for (int i = 0; i < src.size() && i < 4; i++) idx.add(i);
            }
            ArrayList<Bitmap> bs = new ArrayList<>();
            for (int i : idx) {
                try {
                    Bitmap bm = decode(c, src.load(i), w / 2, h / 2);
                    if (bm != null) bs.add(bm);
                } catch (Throwable ignored) { }
                if (bs.size() >= 4) break;
            }
            if (bs.isEmpty()) return null;
            Bitmap out = Bitmap.createBitmap(w, h, Bitmap.Config.RGB_565);
            Canvas cv = new Canvas(out);
            cv.drawColor(0xFF1C1C1C);
            Paint p = new Paint(Paint.FILTER_BITMAP_FLAG | Paint.ANTI_ALIAS_FLAG);
            if (bs.size() == 1) {
                drawFill(cv, bs.get(0), new Rect(0, 0, w, h), p);
            } else {
                // 多图封面：2×2 拼，缺的格子留底色
                int gap = Math.max(2, w / 90);
                int cw = (w - gap) / 2, ch = (h - gap) / 2;
                Rect[] cells = {
                        new Rect(0, 0, cw, ch),
                        new Rect(cw + gap, 0, w, ch),
                        new Rect(0, ch + gap, cw, h),
                        new Rect(cw + gap, ch + gap, w, h)
                };
                for (int i = 0; i < bs.size() && i < 4; i++) drawFill(cv, bs.get(i), cells[i], p);
            }
            for (Bitmap bm : bs) if (bm != out && !bm.isRecycled()) bm.recycle();
            return out;
        } finally {
            if (src != null) try { src.close(); } catch (Throwable ignored) { }
        }
    }

    /** 按目标框裁切填满，不拉伸变形 */
    private static void drawFill(Canvas cv, Bitmap bm, Rect box, Paint p) {
        if (bm == null || bm.isRecycled()) return;
        float sw = bm.getWidth(), sh = bm.getHeight();
        float bw = box.width(), bh = box.height();
        float scale = Math.max(bw / sw, bh / sh);
        float dw = sw * scale, dh = sh * scale;
        Rect dst = new Rect((int) (box.left + (bw - dw) / 2), (int) (box.top + (bh - dh) / 2),
                (int) (box.left + (bw + dw) / 2), (int) (box.top + (bh + dh) / 2));
        cv.save();
        cv.clipRect(box);
        cv.drawBitmap(bm, null, dst, p);
        cv.restore();
    }

    static Bitmap decode(Context c, byte[] bytes, int targetW, int targetH) {
        if (bytes == null) return null;
        try {
            BitmapFactory.Options o = new BitmapFactory.Options();
            o.inJustDecodeBounds = true;
            BitmapFactory.decodeByteArray(bytes, 0, bytes.length, o);
            if (o.outWidth <= 0 || o.outHeight <= 0) return null;
            int sample = 1;
            int tw = Math.max(1, targetW), th = Math.max(1, targetH);
            while (o.outWidth / (sample * 2) >= tw && o.outHeight / (sample * 2) >= th) sample *= 2;
            o.inJustDecodeBounds = false;
            o.inSampleSize = sample;
            o.inPreferredConfig = Bitmap.Config.RGB_565;
            Bitmap bm = BitmapFactory.decodeByteArray(bytes, 0, bytes.length, o);
            if (bm == null) return null;
            return ExifX.apply(bm, bytes);
        } catch (Throwable t) {
            return null;
        }
    }

    /** 打开一本书的图源（目录 / zip / rar / 7z），只用于取封皮 */
    static Source open(Context c, Book b) throws Exception {
        File f = new File(b.path);
        if (b.isDir) return new FileDirSource(f, SortRule.NAME_ASC);
        String n = f.getName().toLowerCase();
        String magic = null;
        java.io.FileInputStream in = null;
        try {
            in = new java.io.FileInputStream(f);
            byte[] h = new byte[8];
            int k = in.read(h);
            if (k >= 4 && h[0] == 'P' && h[1] == 'K') magic = "zip";
            else if (k >= 6 && h[0] == 'R' && h[1] == 'a' && h[2] == 'r' && h[3] == '!') magic = "rar";
            else if (k >= 6 && h[0] == 0x37 && h[1] == 0x7A) magic = "7z";
        } catch (Throwable ignored) {
        } finally {
            if (in != null) try { in.close(); } catch (Throwable ignored) { }
        }
        if (magic == null) {
            if (n.endsWith(".zip") || n.endsWith(".cbz")) magic = "zip";
            else if (n.endsWith(".rar") || n.endsWith(".cbr")) magic = "rar";
            else if (n.endsWith(".7z")) magic = "7z";
            else return null;
        }
        if ("zip".equals(magic)) {
            try { return new ZipSource(f, ""); }
            catch (Throwable t) { return new ZipSourceCC(f, ""); }
        }
        if ("rar".equals(magic)) return new RarSource(f, "");
        File cache = new File(c.getCacheDir(), "unpack_cover");
        return new SevenZSource(f, cache, "");
    }

    /** 一本书里可以当封皮的图片清单（给「设为封皮」的选择框用） */
    static ArrayList<String> coverChoices(Context c, Book b) throws Exception {
        Source src = null;
        ArrayList<String> out = new ArrayList<>();
        try {
            src = open(c, b);
            if (src != null) for (int i = 0; i < src.size() && i < 400; i++) out.add(src.name(i));
        } finally {
            if (src != null) try { src.close(); } catch (Throwable ignored) { }
        }
        return out;
    }

}
