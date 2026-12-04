package com.doubao.comic;

import org.apache.commons.compress.archivers.sevenz.SevenZArchiveEntry;
import org.apache.commons.compress.archivers.sevenz.SevenZFile;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.RandomAccessFile;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashMap;
import java.util.List;
import java.util.zip.ZipEntry;
import java.util.zip.ZipException;
import java.util.zip.ZipFile;

/**
 * 统一图源：目录 / zip / rar / 7z 都只对外暴露「第 i 页的原始图片字节」。
 * 本文件不依赖任何 android 类，方便在普通 JVM 上单独测试解包逻辑。
 */
// 接口见 Source.java



final class ImgNames {
    static final String[] EXT = {".jpg", ".jpeg", ".png", ".webp", ".bmp", ".gif", ".jfif", ".avif"};

    static boolean isImage(String name) {
        if (name == null) return false;
        String n = name.toLowerCase();
        for (String e : EXT) if (n.endsWith(e)) return true;
        return false;
    }

    static boolean isJunk(String name) {
        if (name == null) return true;
        String n = name.replace('\\', '/');
        if (n.startsWith("__MACOSX/") || n.contains("/__MACOSX/")) return true;
        if (n.startsWith(".thumbnails/") || n.contains("/.thumbnails/")) return true;
        String base = n.substring(n.lastIndexOf('/') + 1);
        return base.equalsIgnoreCase("Thumbs.db") || base.equalsIgnoreCase(".nomedia");
    }

    /** 自然排序：p2.jpg < p10.jpg，避免字典序把 10 排到 2 前面 */
    static int compareNatural(String a, String b) {
        int i = 0, j = 0;
        while (i < a.length() && j < b.length()) {
            char ca = a.charAt(i), cb = b.charAt(j);
            if (Character.isDigit(ca) && Character.isDigit(cb)) {
                int si = i, sj = j;
                while (i < a.length() && Character.isDigit(a.charAt(i))) i++;
                while (j < b.length() && Character.isDigit(b.charAt(j))) j++;
                String na = a.substring(si, i), nb = b.substring(sj, j);
                int c = Integer.compare(na.length(), nb.length());
                if (c != 0) return c;
                c = na.compareTo(nb);
                if (c != 0) return c;
            } else {
                char la = Character.toLowerCase(ca), lb = Character.toLowerCase(cb);
                if (la != lb) return la - lb;
                i++;
                j++;
            }
        }
        return (a.length() - i) - (b.length() - j);
    }

    static byte[] readAll(InputStream in, long limit) throws IOException {
        ByteArrayOutputStream bos = new ByteArrayOutputStream(8192);
        byte[] buf = new byte[16384];
        int n;
        long total = 0;
        while ((n = in.read(buf)) > 0) {
            total += n;
            if (total > limit) throw new IOException("页面超过 " + limit + " 字节，放弃");
            bos.write(buf, 0, n);
        }
        return bos.toByteArray();
    }
}

/** 压缩包内部路径：层级前缀过滤 + 直接子目录收集 */
final class ArcPath {
    static String norm(String p) {
        if (p == null) return "";
        p = p.replace('\\', '/');
        while (p.startsWith("/")) p = p.substring(1);
        if (!p.isEmpty() && !p.endsWith("/")) p += "/";
        return p;
    }

    static boolean under(String nm, String prefix) {
        return prefix.isEmpty() || nm.startsWith(prefix);
    }

    /** nm 在当前层级下还有更深的目录，就把首段目录名收进 dirs */
    static void collectDirs(java.util.Collection<String> dirs, String nm, String prefix) {
        if (nm == null || !under(nm, prefix)) return;
        String rel = prefix.isEmpty() ? nm : nm.substring(prefix.length());
        int slash = rel.indexOf('/');
        if (slash <= 0) return;
        String d = rel.substring(0, slash);
        if (!d.isEmpty()) dirs.add(d);
    }

    /** 退一级；根目录再退还是根 */
    static String up(String prefix) {
        String p = norm(prefix);
        if (p.isEmpty()) return "";
        p = p.substring(0, p.length() - 1);
        int s = p.lastIndexOf('/');
        return s < 0 ? "" : p.substring(0, s + 1);
    }

    static String join(String prefix, String dir) { return norm(prefix) + dir + "/"; }

    static String[] sorted(java.util.Collection<String> in) {
        ArrayList<String> dirs = new ArrayList<>(in);
        Collections.sort(dirs, new Comparator<String>() {
            public int compare(String a, String b) { return ImgNames.compareNatural(a, b); }
        });
        return dirs.toArray(new String[0]);
    }
}

/** 普通目录（含递归子目录） */
final class FileDirSource implements Source {
    private final File root;
    private int sortMode = SortRule.NAME_ASC;
    private final ArrayList<File> files = new ArrayList<>();
    private final ArrayList<String> rel = new ArrayList<>();

    FileDirSource(File root) throws IOException {
        this(root, SortRule.NAME_ASC);
    }

    FileDirSource(File root, final int sortMode) throws IOException {
        this.root = root;
        this.sortMode = sortMode;
        if (!root.isDirectory()) throw new IOException("不是目录: " + root);
        ArrayList<Object[]> got = new ArrayList<>();
        walk(root, "", got, 0);
        Collections.sort(got, new Comparator<Object[]>() {
            public int compare(Object[] a, Object[] b) {
                File fa = (File) a[0], fb = (File) b[0];
                return SortRule.cmp((String) a[1], fa.lastModified(), (String) b[1], fb.lastModified(), sortMode);
            }
        });
        for (Object[] o : got) {
            files.add((File) o[0]);
            rel.add((String) o[1]);
        }
    }

    private void walk(File d, String prefix, ArrayList<Object[]> out, int depth) {
        if (depth > 8 || out.size() > 30000) return;
        File[] fs = d.listFiles();
        if (fs == null) return;
        ArrayList<File> subs = new ArrayList<>();
        for (File f : fs) {
            String nm = f.getName();
            if (f.isDirectory()) {
                if (!nm.equals("__MACOSX") && !nm.equals(".thumbnails")) subs.add(f);
            } else if (ImgNames.isImage(nm)) {
                out.add(new Object[]{f, prefix.isEmpty() ? nm : prefix + "/" + nm});
            }
        }
        Collections.sort(subs, new Comparator<File>() {
            public int compare(File a, File b) {
                return SortRule.cmp(a.getName(), a.lastModified(), b.getName(), b.lastModified(), sortMode);
            }
        });
        for (File s : subs) walk(s, prefix.isEmpty() ? s.getName() : prefix + "/" + s.getName(), out, depth + 1);
    }

    public String label() {
        return root.getName();
    }

    public int size() {
        return files.size();
    }

    public String name(int i) {
        return rel.get(i);
    }

    public byte[] load(int i) throws IOException {
        InputStream in = new FileInputStream(files.get(i));
        try {
            return ImgNames.readAll(in, 64L * 1024 * 1024);
        } finally {
            in.close();
        }
    }

    public void close() { }
}

/** zip / cbz：只读中央目录，翻页时才取单张，几 GB 的包也不用解压整包 */
final class ZipSource implements Source {
    private static final int MAX_ENTRIES = 200000;
    private final File file;
    private final String prefix;
    private final java.util.LinkedHashSet<String> dirs = new java.util.LinkedHashSet<>();
    private ZipFile zf;
    private final ArrayList<ZipEntry> entries = new ArrayList<>();
    private final ArrayList<String> names = new ArrayList<>();

    ZipSource(File f) throws IOException { this(f, ""); }

    ZipSource(File f, String prefix) throws IOException {
        this.file = f;
        this.prefix = ArcPath.norm(prefix);
        ZipFile z = null;
        Throwable firstErr = null;
        // 中文 Windows 打的 zip 文件名是 GBK 且不带 UTF-8 标志位。
        // 用 UTF-8 打开时 ZipFile 会在构造阶段直接抛
        // "invalid CEN header (bad entry name or comment)"，所以先吞掉再换 GBK 重开。
        try {
            z = new ZipFile(f);
        } catch (Throwable t) {
            firstErr = t;
        }
        if (z == null) {
            try {
                z = new ZipFile(f, java.nio.charset.Charset.forName("GBK"));
            } catch (Throwable t2) {
                throw new IOException("这个 zip 打不开：" + (firstErr == null ? String.valueOf(t2) : String.valueOf(firstErr)));
            }
        }
        zf = z;
        int n = fill();
        if (n == 0 && dirs.isEmpty()) {
            // 能打开但一张图都认不出来 → 多半是 GBK 名字被当成乱码了，换 GBK 再来一次
            ZipFile g = null;
            try { g = new ZipFile(f, java.nio.charset.Charset.forName("GBK")); } catch (Throwable ignored) { }
            if (g != null) {
                ZipFile old = zf;
                int n2 = fill(g);
                if (n2 > 0 || !dirs.isEmpty()) {
                    zf = g;
                    try { old.close(); } catch (Throwable ignored) { }
                } else {
                    fill(old);
                    try { g.close(); } catch (Throwable ignored) { }
                }
            }
        }
        // 条目能列出来、却读不出来，最常见的原因是 zip 带密码。
        if (!entries.isEmpty() && entries.get(0).getSize() > 0) {
            InputStream probe = null;
            try {
                probe = zf.getInputStream(entries.get(0));
                probe.read();
            } catch (ZipException ze) {
                String m = ze.getMessage() == null ? "" : ze.getMessage().toLowerCase();
                if (m.contains("encrypt")) throw new IOException("这个 zip 设了密码，暂时读不了");
            } catch (Throwable ignored) {
            } finally {
                if (probe != null) try { probe.close(); } catch (Throwable ignored) { }
            }
        }
    }

    /** 只遍历一遍目录就把图片条目收集好，返回图片数 */
    private int fill() { return fill(zf); }

    private int fill(ZipFile z) {
        entries.clear();
        names.clear();
        dirs.clear();
        ArrayList<Object[]> got = new ArrayList<>();
        int seen = 0;
        java.util.Enumeration<? extends ZipEntry> en = z.entries();
        while (en.hasMoreElements()) {
            if (++seen > MAX_ENTRIES) break;
            ZipEntry e = en.nextElement();
            String nm = e.getName();
            if (nm == null) continue;
            // 目录条目和文件条目都能贡献「下一级文件夹」
            ArcPath.collectDirs(dirs, nm, prefix);
            if (e.isDirectory()) continue;
            if (!ImgNames.isImage(nm) || ImgNames.isJunk(nm)) continue;
            if (!ArcPath.under(nm, prefix)) continue;
            got.add(new Object[]{e, nm});
        }
        Collections.sort(got, new Comparator<Object[]>() {
            public int compare(Object[] a, Object[] b) {
                return ImgNames.compareNatural((String) a[1], (String) b[1]);
            }
        });
        for (Object[] o : got) {
            entries.add((ZipEntry) o[0]);
            names.add((String) o[1]);
        }
        return entries.size();
    }

    public String label() {
        return file.getName();
    }

    public String prefix() { return prefix; }

    public String[] subDirs() { return ArcPath.sorted(dirs); }

    public int size() {
        return entries.size();
    }

    public String name(int i) {
        return names.get(i);
    }

    public byte[] load(int i) throws IOException {
        try {
            return readEntry(i);
        } catch (IOException e) {
            throw e;
        } catch (Throwable t) {
            throw new IOException("读这一页出错：" + t);
        }
    }

    private byte[] readEntry(int i) throws IOException {
        ZipEntry e = entries.get(i);
        long sz = e.getSize();
        if (sz > 48L * 1024 * 1024) throw new IOException("这一页解压后 " + (sz >> 20) + "MB，太大了");
        InputStream in = zf.getInputStream(e);
        try {
            // 已知大小就直接按大小分配，省掉 ByteArrayOutputStream 反复扩容复制
            if (sz > 0) {
                byte[] buf = new byte[(int) sz];
                int off = 0;
                while (off < buf.length) {
                    int r = in.read(buf, off, buf.length - off);
                    if (r < 0) break;
                    off += r;
                }
                if (off == buf.length) return buf;
                return java.util.Arrays.copyOf(buf, off);
            }
            return ImgNames.readAll(in, 48L * 1024 * 1024);
        } finally {
            in.close();
        }
    }

    public void close() {
        try { zf.close(); } catch (Throwable ignored) { }
    }
}


/**
 * zip 的兜底实现：用 commons-compress 的 ZipFile。
 * 标准 java.util.zip 对 ZIP64（条目 >65535）、part 后缀名、超长名字比较挑剔，
 * 大包打不开时换这条路再试一次。
 */
final class ZipSourceCC implements Source {
    private final File file;
    private final String prefix;
    private final java.util.LinkedHashSet<String> dirs = new java.util.LinkedHashSet<>();
    private final org.apache.commons.compress.archivers.zip.ZipFile zf;
    private final ArrayList<org.apache.commons.compress.archivers.zip.ZipArchiveEntry> entries = new ArrayList<>();
    private final ArrayList<String> names = new ArrayList<>();

    ZipSourceCC(File f) throws IOException { this(f, ""); }

    ZipSourceCC(File f, String prefix) throws IOException {
        this.file = f;
        this.prefix = ArcPath.norm(prefix);
        org.apache.commons.compress.archivers.zip.ZipFile z;
        try {
            z = new org.apache.commons.compress.archivers.zip.ZipFile(f, "UTF-8");
        } catch (Throwable t) {
            z = new org.apache.commons.compress.archivers.zip.ZipFile(f, "GBK");
        }
        int n = fill(z);
        if (n == 0 && dirs.isEmpty()) {
            org.apache.commons.compress.archivers.zip.ZipFile g = null;
            try { g = new org.apache.commons.compress.archivers.zip.ZipFile(f, "GBK"); } catch (Throwable ignored) { }
            if (g != null) {
                int n2 = fill(g);
                if (n2 > 0 || !dirs.isEmpty()) { try { z.close(); } catch (Throwable ignored) { } z = g; }
                else {
                    fill(z);
                    try { g.close(); } catch (Throwable ignored) { }
                }
            }
        }
        zf = z;
        // 只有子文件夹、这一层没图也要能打开，好让用户点进去
        if (entries.isEmpty() && dirs.isEmpty()) throw new IOException("这个 zip 里没有能认出的图片");
    }

    private int fill(org.apache.commons.compress.archivers.zip.ZipFile z) {
        entries.clear();
        names.clear();
        dirs.clear();
        ArrayList<Object[]> got = new ArrayList<>();
        java.util.Enumeration<org.apache.commons.compress.archivers.zip.ZipArchiveEntry> en = z.getEntries();
        int seen = 0;
        while (en.hasMoreElements()) {
            if (++seen > 200000) break;
            org.apache.commons.compress.archivers.zip.ZipArchiveEntry e = en.nextElement();
            String nm = e.getName();
            if (nm == null) continue;
            ArcPath.collectDirs(dirs, nm, prefix);
            if (e.isDirectory()) continue;
            if (!ImgNames.isImage(nm) || ImgNames.isJunk(nm)) continue;
            if (!ArcPath.under(nm, prefix)) continue;
            got.add(new Object[]{e, nm});
        }
        Collections.sort(got, new Comparator<Object[]>() {
            public int compare(Object[] a, Object[] b) {
                return ImgNames.compareNatural((String) a[1], (String) b[1]);
            }
        });
        for (Object[] o : got) {
            entries.add((org.apache.commons.compress.archivers.zip.ZipArchiveEntry) o[0]);
            names.add((String) o[1]);
        }
        return entries.size();
    }

    public String label() { return file.getName(); }

    public String prefix() { return prefix; }

    public String[] subDirs() { return ArcPath.sorted(dirs); }

    public int size() { return entries.size(); }

    public String name(int i) { return names.get(i); }

    public byte[] load(int i) throws IOException {
        try {
            return readEntry(i);
        } catch (IOException e) {
            throw e;
        } catch (Throwable t) {
            throw new IOException("读这一页出错：" + t);
        }
    }

    private byte[] readEntry(int i) throws IOException {
        org.apache.commons.compress.archivers.zip.ZipArchiveEntry e = entries.get(i);
        long sz = e.getSize();
        if (sz > 48L * 1024 * 1024) throw new IOException("这一页解压后 " + (sz >> 20) + "MB，太大了");
        InputStream in = zf.getInputStream(e);
        try {
            if (sz > 0) {
                byte[] buf = new byte[(int) sz];
                int off = 0;
                while (off < buf.length) {
                    int r = in.read(buf, off, buf.length - off);
                    if (r < 0) break;
                    off += r;
                }
                if (off == buf.length) return buf;
                return java.util.Arrays.copyOf(buf, off);
            }
            return ImgNames.readAll(in, 48L * 1024 * 1024);
        } finally {
            in.close();
        }
    }

    public void close() {
        try { zf.close(); } catch (Throwable ignored) { }
    }
}

/** rar / cbr：走 unrar(RARDLL) 的 JNI，RAR4/RAR5 与固实包都能解，按 header 顺序推进，回翻时自动重开 */
final class RarSource implements Source {
    private final File file;
    private final String prefix;
    private final java.util.LinkedHashSet<String> dirs = new java.util.LinkedHashSet<>();
    private final long h;
    private final ArrayList<String> names = new ArrayList<>();
    private final ArrayList<Integer> hidx = new ArrayList<>();

    RarSource(File f) throws IOException { this(f, ""); }

    RarSource(File f, String prefix) throws IOException {
        this.file = f;
        this.prefix = ArcPath.norm(prefix);
        if (!RarNative.available) throw new IOException("这台设备没有 rar 解码库（CPU 架构不支持）");
        long handle = RarNative.open(f.getAbsolutePath());
        if (handle == 0) throw new IOException("打开失败");
        if (!RarNative.ok(handle)) {
            String e = RarNative.error(handle);
            RarNative.close(handle);
            throw new IOException(e);
        }
        this.h = handle;
        try {
            String[] ns = RarNative.names(h);
            int[] ix = RarNative.headerIdx(h);
            if (ns == null || ix == null || ns.length != ix.length) throw new IOException("这个 rar 的目录读不出来");
            final ArrayList<Object[]> got = new ArrayList<>();
            for (int i = 0; i < ns.length; i++) {
                String nm = ns[i];
                if (nm == null) continue;
                ArcPath.collectDirs(dirs, nm, this.prefix);
                if (!ImgNames.isImage(nm) || ImgNames.isJunk(nm)) continue;
                if (!ArcPath.under(nm, this.prefix)) continue;
                got.add(new Object[]{nm, ix[i]});
            }
            Collections.sort(got, new Comparator<Object[]>() {
                public int compare(Object[] a, Object[] b) {
                    return ImgNames.compareNatural((String) a[0], (String) b[0]);
                }
            });
            for (Object[] o : got) {
                names.add((String) o[0]);
                hidx.add((Integer) o[1]);
            }
        } catch (IOException e) {
            RarNative.close(h);
            throw e;
        }
    }

    public String label() {
        return file.getName();
    }

    public String prefix() { return prefix; }

    public String[] subDirs() { return ArcPath.sorted(dirs); }

    public int size() {
        return names.size();
    }

    public String name(int i) {
        return names.get(i);
    }

    public byte[] load(int i) throws IOException {
        byte[] b;
        synchronized (this) {
            b = RarNative.extract(h, hidx.get(i).intValue(), 64L * 1024 * 1024);
        }
        if (b == null) throw new IOException(RarNative.error(h));
        return b;
    }

    public void close() {
        synchronized (this) {
            try { RarNative.close(h); } catch (Throwable ignored) { }
        }
    }
}

/**
 * 7z：格式只支持顺序解压，所以打开时先列目录（很快），
 * 后台把图片逐张解到缓存目录，读到哪张就等哪张落地。
 */
final class SevenZSource implements Source {
    private final File file;
    private final File cacheDir;
    private final String prefix;
    private final java.util.LinkedHashSet<String> dirs = new java.util.LinkedHashSet<>();
    private final ArrayList<String> names = new ArrayList<>();
    private final ArrayList<File> outs = new ArrayList<>();
    private volatile boolean done = false;
    private volatile String err = null;
    private volatile int unpacked = 0;

    SevenZSource(File f, File cacheDir) throws IOException { this(f, cacheDir, ""); }

    SevenZSource(File f, File cacheDir, String prefix) throws IOException {
        this.file = f;
        this.cacheDir = cacheDir;
        this.prefix = ArcPath.norm(prefix);
        ArrayList<Object[]> got = new ArrayList<>();
        SevenZFile z = open();
        try {
            SevenZArchiveEntry e;
            while ((e = z.getNextEntry()) != null) {
                String nm = e.getName();
                if (nm == null) continue;
                ArcPath.collectDirs(dirs, nm, this.prefix);
                if (e.isDirectory() || !ImgNames.isImage(nm) || ImgNames.isJunk(nm)) continue;
                if (!ArcPath.under(nm, this.prefix)) continue;
                got.add(new Object[]{nm, nm});
            }
        } finally {
            z.close();
        }
        Collections.sort(got, new Comparator<Object[]>() {
            public int compare(Object[] a, Object[] b) {
                return ImgNames.compareNatural((String) a[0], (String) b[0]);
            }
        });
        for (Object[] o : got) names.add((String) o[0]);
        if (!cacheDir.exists()) cacheDir.mkdirs();
        for (int i = 0; i < names.size(); i++) outs.add(new File(cacheDir, String.format("%05d.img", i)));
        startUnpack();
    }

    private SevenZFile open() throws IOException {
        return new SevenZFile(file);
    }

    private void startUnpack() {
        Thread t = new Thread(new Runnable() {
            public void run() {
                HashMap<String, Integer> idx = new HashMap<>();
                for (int i = 0; i < names.size(); i++) idx.put(names.get(i), i);
                SevenZFile z = null;
                try {
                    z = open();
                    SevenZArchiveEntry e;
                    byte[] buf = new byte[16384];
                    while ((e = z.getNextEntry()) != null) {
                        Integer target = idx.get(e.getName());
                        if (target == null) continue;
                        File out = outs.get(target);
                        File tmp = new File(out.getPath() + ".part");
                        java.io.FileOutputStream fos = new java.io.FileOutputStream(tmp);
                        int n;
                        while ((n = z.read(buf, 0, buf.length)) > 0) fos.write(buf, 0, n);
                        fos.close();
                        if (!tmp.renameTo(out)) {
                            tmp.delete();
                            throw new IOException("写缓存失败: " + out);
                        }
                        unpacked = target + 1;
                    }
                } catch (Throwable t2) {
                    err = "7z 解压失败: " + t2.getMessage();
                } finally {
                    try { if (z != null) z.close(); } catch (Throwable ignored) { }
                    done = true;
                }
            }
        }, "sevenz-unpack");
        t.setDaemon(true);
        t.start();
    }

    public String label() {
        return file.getName();
    }

    public String prefix() { return prefix; }

    public String[] subDirs() { return ArcPath.sorted(dirs); }

    public int size() {
        return names.size();
    }

    public String name(int i) {
        return names.get(i);
    }

    public int unpackedCount() {
        return unpacked;
    }

    public String unpackError() {
        return err;
    }

    public byte[] load(int i) throws IOException {
        File f = outs.get(i);
        long deadline = System.currentTimeMillis() + 60000;
        while (!f.exists()) {
            if (err != null) throw new IOException(err);
            if (done) throw new IOException("7z 里这张没解出来");
            if (System.currentTimeMillis() > deadline) throw new IOException("7z 解压等待超时");
            try {
                Thread.sleep(60);
            } catch (InterruptedException ignored) { }
        }
        InputStream in = new FileInputStream(f);
        try {
            return ImgNames.readAll(in, 64L * 1024 * 1024);
        } finally {
            in.close();
        }
    }

    public void close() {
        for (File f : outs) {
            try { f.delete(); } catch (Throwable ignored) { }
        }
        try { cacheDir.delete(); } catch (Throwable ignored) { }
    }
}
