package com.doubao.comic;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.DialogInterface;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.graphics.Color;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileWriter;
import java.io.IOException;
import java.io.PrintWriter;
import java.io.StringWriter;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.Locale;
import java.util.Collections;
import java.util.Comparator;

/**
 * 核心看图：选目录 / zip / rar / 7z → 纵向连续滚动。
 * 走「所有文件访问」权限，压缩包直接按真实路径打开，不拷贝、不解整包。
 */
public class MainActivity extends Activity {

    static final int BATCH = 5;
    static final String[] ARC_EXT = {".zip", ".cbz", ".rar", ".cbr", ".7z"};

    private ReaderView reader;
    private TextView status;
    private Source current;
    private String curTitle = "";
    private boolean loading = false;
    /** 当前打开的东西（目录或压缩包），单击图片时据此列出同级文件夹 */
    private File curPath;
    /** 压缩包内部的当前子目录，例如 "第1卷/"；普通目录时为空 */
    private String curPrefix = "";
    private boolean curIsArc = false;
    private boolean showHidden = true;     // 默认显示以 . 开头的隐藏目录/文件

    // ---- 书柜 ----
    private ShelfView shelf;
    private TextView topbar, upBtn;
    private String shelfDir = "";
    private boolean shelfMode = true;
    private int sortMode = SortRule.NAME_ASC;
    private final Handler ui = new Handler(Looper.getMainLooper());

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        installCrashLog();
        getWindow().setStatusBarColor(Color.BLACK);
        getWindow().setNavigationBarColor(Color.BLACK);

        FrameLayout root = new FrameLayout(this);
        int bar = dp(38);

        shelf = new ShelfView(this);
        shelf.setListener(new ShelfView.Listener() {
            public void onOpenBook(Book b) { openBook(b); }
            public void onLongPressBook(Book b) { bookMenu(b); }
        });
        root.addView(shelf, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        shelf.setInsets(dp(38), dp(38));

        reader = new ReaderView(this);
        reader.setOnTapListener(new ReaderView.OnTapListener() {
            public void onTap() { readerMenu(); }
        });
        reader.setVisibility(View.GONE);
        root.addView(reader, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        topbar = new TextView(this);
        topbar.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        topbar.setTextColor(0xFFE6E6E6);
        topbar.setBackgroundColor(0xB3000000);
        topbar.setGravity(Gravity.CENTER_VERTICAL);
        topbar.setSingleLine(true);
        topbar.setPadding(dp(44), 0, dp(10), 0);
        topbar.setText("书柜");
        root.addView(topbar, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, bar, Gravity.TOP));

        upBtn = new TextView(this);
        upBtn.setText("↑");
        upBtn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        upBtn.setTextColor(Color.WHITE);
        upBtn.setGravity(Gravity.CENTER);
        upBtn.setBackgroundColor(0xB3000000);
        upBtn.setOnClickListener(new View.OnClickListener() {
            public void onClick(View v) { shelfUp(); }
        });
        root.addView(upBtn, new FrameLayout.LayoutParams(bar, bar, Gravity.TOP | Gravity.START));

        status = new TextView(this);
        status.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        status.setTextColor(0xFFB0B0B0);
        status.setBackgroundColor(0xCC000000);
        status.setGravity(Gravity.CENTER_VERTICAL);
        status.setPadding(dp(12), 0, dp(120), 0);
        status.setText("准备中…");
        root.addView(status, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, bar, Gravity.BOTTOM));

        LinearLayout bottom = new LinearLayout(this);
        bottom.setOrientation(LinearLayout.HORIZONTAL);
        bottom.setGravity(Gravity.CENTER_VERTICAL | Gravity.END);

        TextView bShelf = mkBtn("书柜");
        bShelf.setOnClickListener(new View.OnClickListener() {
            public void onClick(View v) { showShelfRoot(); }
        });
        TextView bMenu = mkBtn("☰");
        bMenu.setOnClickListener(new View.OnClickListener() {
            public void onClick(View v) { mainMenu(); }
        });
        bottom.addView(bShelf);
        bottom.addView(bMenu);
        FrameLayout.LayoutParams lpB = new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, bar - dp(6), Gravity.BOTTOM | Gravity.END);
        lpB.setMargins(0, 0, dp(6), dp(3));
        root.addView(bottom, lpB);

        setContentView(root);
        showLastCrash();
        showHidden = getSharedPreferences("cfg", MODE_PRIVATE).getBoolean("hidden", true);
        shelf.setShowHidden(showHidden);
        if (hasAccess()) showShelfRoot();
        else ensurePermThenBrowseDelayed();
    }


    /** 上一次如果是闪退收尾，下次进来把最后的堆栈摘要弹出来，方便截图反馈 */
    private void showLastCrash() {
        try {
            SharedPreferences sp = getSharedPreferences("cfg", MODE_PRIVATE);
            File dir = getExternalFilesDir(null);
            if (dir == null) dir = getFilesDir();
            File log = new File(dir, "崩溃.txt");
            if (log == null || !log.exists()) return;
            long len = log.length();
            if (len <= 0 || sp.getLong("crashSeen", 0) >= len) return;
            String head = "";
            java.io.RandomAccessFile raf = null;
            try {
                raf = new java.io.RandomAccessFile(log, "r");
                long from = Math.max(0, len - 1200);
                raf.seek(from);
                byte[] buf = new byte[(int) (len - from)];
                raf.readFully(buf);
                head = new String(buf, "UTF-8");
            } catch (Throwable ignored) {
            } finally {
                if (raf != null) try { raf.close(); } catch (Throwable ignored) { }
            }
            sp.edit().putLong("crashSeen", len).apply();
            head = head == null ? "" : head.trim();
            if (head.isEmpty()) return;
            String show = head.length() > 900 ? head.substring(head.length() - 900) : head;
            new AlertDialog.Builder(this)
                    .setTitle("上次闪退了")
                    .setMessage("这是上一次闪退的最后一段记录，可以直接截图：\n\n" + show)
                    .setPositiveButton("知道了", null)
                    .show();
        } catch (Throwable ignored) {
        }
    }
    private int dp(int v) {
        return (int) TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics());
    }

    // ---------- 权限 ----------

    private boolean hasAccess() {
        if (Build.VERSION.SDK_INT >= 30) {
            return Environment.isExternalStorageManager();
        }
        return checkSelfPermission(android.Manifest.permission.READ_EXTERNAL_STORAGE)
                == PackageManager.PERMISSION_GRANTED;
    }

    private void ensurePermThenBrowseDelayed() {
        if (hasAccess()) {
            return;
        }
        status.setText("需要「所有文件访问」权限才能读本机漫画目录和压缩包");
        ui.postDelayed(new Runnable() {
            public void run() { askPermission(); }
        }, 800);
    }

    private void askPermission() {
        if (Build.VERSION.SDK_INT >= 30) {
            try {
                Intent i = new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                        Uri.parse("package:" + getPackageName()));
                startActivity(i);
                return;
            } catch (Throwable ignored) { }
            try {
                startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
                return;
            } catch (Throwable ignored) { }
            status.setText("请到系统设置 → 应用 → 连续看图 → 权限，打开「所有文件访问」");
        } else {
            requestPermissions(new String[]{android.Manifest.permission.READ_EXTERNAL_STORAGE}, 12);
        }
    }

    private void ensurePermThenBrowse() {
        if (!hasAccess()) {
            askPermission();
            return;
        }
        showVolumes();
    }

    private static String canon(File f) {
        try { return f.getCanonicalPath(); } catch (Throwable t) { return f.getAbsolutePath(); }
    }

    private static void addVol(ArrayList<File> vs, ArrayList<String> seen, File dir) {
        if (dir == null) return;
        try {
            if (!dir.isDirectory() || !dir.canRead()) return;
            String c = canon(dir);
            if (c.equals("/storage") || c.equals("/") || c.equals("/storage/self")
                    || c.equals("/storage/emulated") || c.equals("/storage/enc_emulated")) return;
            for (String s : seen) if (s.equals(c)) return;
            seen.add(c);
            vs.add(dir);
        } catch (Throwable ignored) { }
    }

    /** 列出所有存储卷：内置存储 / SD 卡 / OTG（优先用 StorageManager，安卓 10+ 才看得到 SD 卡） */
    private ArrayList<File> volumes() {
        ArrayList<File> vs = new ArrayList<>();
        ArrayList<String> seen = new ArrayList<>();

        File primary = Environment.getExternalStorageDirectory();
        if (primary == null) primary = new File("/storage/emulated/0");
        addVol(vs, seen, primary);

        try {
            android.os.storage.StorageManager sm =
                    (android.os.storage.StorageManager) getSystemService(STORAGE_SERVICE);
            if (sm != null) {
                for (android.os.storage.StorageVolume v : sm.getStorageVolumes()) {
                    File dir = null;
                    if (Build.VERSION.SDK_INT >= 30) {
                        try { dir = v.getDirectory(); } catch (Throwable ignored) { }
                    }
                    if (dir == null) {
                        try {
                            java.lang.reflect.Method m = v.getClass().getMethod("getPathFile");
                            dir = (File) m.invoke(v);
                        } catch (Throwable ignored) { }
                    }
                    if (dir == null) {
                        try {
                            java.lang.reflect.Method m = v.getClass().getMethod("getPath");
                            String ps = (String) m.invoke(v);
                            if (ps != null && !ps.isEmpty()) dir = new File(ps);
                        } catch (Throwable ignored) { }
                    }
                    addVol(vs, seen, dir);
                }
            }
        } catch (Throwable ignored) { }

        // /storage 下挂的其它卷（OTG 之类）
        File store = new File("/storage");
        File[] fs = store.listFiles();
        if (fs != null) {
            ArrayList<File> others = new ArrayList<>();
            for (File f : fs) {
                if (!f.isDirectory()) continue;
                others.add(f);
            }
            Collections.sort(others, new Comparator<File>() {
                public int compare(File a, File b) { return ImgNames.compareNatural(a.getName(), b.getName()); }
            });
            for (File f : others) addVol(vs, seen, f);
        }

        // 兜底：getExternalFilesDirs 能拿到可写路径的卷，反推卷根
        try {
            File[] efd = getExternalFilesDirs(null);
            if (efd != null) {
                for (File d : efd) {
                    if (d == null) continue;
                    String p = d.getAbsolutePath();
                    int k = p.indexOf("/Android/");
                    if (k <= 0) continue;
                    addVol(vs, seen, new File(p.substring(0, k)));
                }
            }
        } catch (Throwable ignored) { }
        return vs;
    }

    private String volLabel(File v) {
        String p = v.getAbsolutePath();
        if (p.equals("/storage/emulated/0") || p.equals(Environment.getExternalStorageDirectory().getAbsolutePath())) {
            return "📱 内置存储";
        }
        if (v.getName().matches("[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}")) {
            return "💾 SD 卡  " + v.getName();
        }
        return "💾 " + v.getName() + "  (" + p + ")";
    }

    private void showVolumes() {
        final ArrayList<File> vols = volumes();
        if (vols.isEmpty()) {
            browse(rootDir());
            return;
        }
        if (vols.size() == 1) {
            browse(vols.get(0));
            return;
        }
        ArrayList<String> labels = new ArrayList<>();
        for (File v : vols) labels.add(volLabel(v) + "   " + freeSpace(v));
        AlertDialog.Builder b = new AlertDialog.Builder(this);
        b.setTitle("选择存储位置");
        b.setItems(labels.toArray(new String[0]), new DialogInterface.OnClickListener() {
            public void onClick(DialogInterface d, int which) {
                d.dismiss();
                browse(vols.get(which));
            }
        });
        b.setNegativeButton("取消", null);
        b.show();
    }

    private String freeSpace(File v) {
        try {
            android.os.StatFs sf = new android.os.StatFs(v.getAbsolutePath());
            long free = sf.getAvailableBytes();
            if (free >= 1L << 30) return String.format("可用 %.1f GB", free / (double) (1L << 30));
            return String.format("可用 %.0f MB", free / (double) (1L << 20));
        } catch (Throwable t) {
            return "";
        }
    }

    /** 7z 解压缓存放到和包同一张卡上，避免 SD 卡上的大包撑爆内置空间 */
    private File cacheDirFor(File pkg) {
        File[] dirs = getExternalFilesDirs(null);
        String pkgPath = pkg.getAbsolutePath();
        String volPrefix = null;
        int i = pkgPath.indexOf("/storage/");
        if (i >= 0) {
            String rest = pkgPath.substring(i + 9);
            int sl = rest.indexOf('/');
            volPrefix = "/storage/" + (sl >= 0 ? rest.substring(0, sl) : rest);
        }
        if (dirs != null) {
            for (File d : dirs) {
                if (d == null) continue;
                if (volPrefix != null && d.getAbsolutePath().startsWith(volPrefix)) {
                    return new File(d, "unpack");
                }
            }
            if (dirs.length > 0 && dirs[0] != null) return new File(dirs[0], "unpack");
        }
        return new File(getFilesDir(), "unpack");
    }

    @Override
    public void onRequestPermissionsResult(int req, String[] perms, int[] res) {
        super.onRequestPermissionsResult(req, perms, res);
        if (req == 12) {
            if (hasAccess()) {
                if (rootPref() != null) showShelfRoot();
                else showVolumes();
            } else {
                status.setText("没给读存储权限，读不了本机文件");
            }
        }
    }

    private File rootDir() {
        File f = Environment.getExternalStorageDirectory();
        if (f != null && f.canRead()) return f;
        File alt = new File("/storage/emulated/0");
        if (alt.canRead()) return alt;
        File[] vols = new File("/storage").listFiles();
        if (vols != null) {
            for (File v : vols) {
                if (v.isDirectory() && v.canRead() && !v.getName().equals("emulated") && !v.getName().equals("self")) {
                    return v;
                }
            }
        }
        return new File("/");
    }

    // ---------- 文件浏览 ----------

    private void browse(final File dir) {
        File[] fs = dir.listFiles();
        if (fs == null) {
            toast("这个目录读不了: " + dir.getName());
            return;
        }
        final ArrayList<File> dirs = new ArrayList<>();
        final ArrayList<File> arcs = new ArrayList<>();
        for (File f : fs) {
            String n = f.getName();
            if (n.startsWith(".") && !showHidden) continue;
            if (f.isDirectory()) dirs.add(f);
            else if (isArchive(n)) arcs.add(f);
        }
        final Comparator<File> cmp = new Comparator<File>() {
            public int compare(File a, File b) { return ImgNames.compareNatural(a.getName(), b.getName()); }
        };
        Collections.sort(dirs, cmp);
        Collections.sort(arcs, cmp);

        ArrayList<String> labels = new ArrayList<>();
        final ArrayList<Object> actions = new ArrayList<>();
        File parent = dir.getParentFile();
        if (parent != null && parent.listFiles() != null) {
            labels.add("↑ 上级目录  " + parent.getName());
            actions.add(parent);
        }
        for (File d : dirs) {
            String n = d.getName();
            labels.add((n.startsWith(".") ? "· " : "") + "📁 " + n + "  (" + countHint(d) + ")");
            actions.add(d);
        }
        for (File a : arcs) {
            String n = a.getName();
            labels.add((n.startsWith(".") ? "· " : "") + "📦 " + n + "  " + mb(a.length()));
            actions.add(a);
        }
        if (labels.isEmpty()) {
            labels.add("（这里没有子目录，也没有 zip/rar/7z）");
            actions.add(null);
        }

        AlertDialog.Builder b = new AlertDialog.Builder(this);
        b.setTitle(dir.getAbsolutePath());
        b.setItems(labels.toArray(new String[0]), new DialogInterface.OnClickListener() {
            public void onClick(DialogInterface d, int which) {
                d.dismiss();
                Object o = actions.get(which);
                if (o == null) return;
                File target = (File) o;
                if (target.isDirectory()) {
                    browse(target);
                } else {
                    openArchive(target);
                }
            }
        });
        b.setNeutralButton(showHidden ? "隐藏项 ✓ 显示" : "隐藏项 ✗ 不显示", new DialogInterface.OnClickListener() {
            public void onClick(DialogInterface d, int w) {
                d.dismiss();
                showHidden = !showHidden;
                getSharedPreferences("cfg", MODE_PRIVATE).edit().putBoolean("hidden", showHidden).apply();
                shelf.setShowHidden(showHidden);
                if (shelfMode) shelf.load(shelfDir, sortMode, false);
                browse(dir);
            }
        });
        b.setNegativeButton("选这个目录", new DialogInterface.OnClickListener() {
            public void onClick(DialogInterface d, int w) {
                d.dismiss();
                openDir(dir);
            }
        });
        b.setPositiveButton("关闭", null);
        b.show();
    }

    private String countHint(File d) {
        try {
            File[] fs = d.listFiles();
            if (fs == null) return "?";
            int n = 0;
            for (File f : fs) {
                if (f.isDirectory()) n++;
                else if (ImgNames.isImage(f.getName())) n++;
            }
            return n + " 项";
        } catch (Throwable t) {
            return "?";
        }
    }

    private String mb(long n) {
        if (n >= 1L << 30) return String.format("%.1f GB", n / (double) (1L << 30));
        return String.format("%.1f MB", n / (double) (1L << 20));
    }

    private boolean isArchive(String name) {
        String n = name.toLowerCase();
        for (String e : ARC_EXT) if (n.endsWith(e)) return true;
        return false;
    }

    private void toast(String s) {
        status.setText(s);
    }

    // ---------- 打开 ----------


    /** 压缩包内部的文件夹菜单：根 / 上级 / 直接子目录 */
    private void showArcPicker(final File f, final String prefix, String[] subsIn) {
        final String pre = ArcPath.norm(prefix);
        final ArrayList<String> show = new ArrayList<>();
        final ArrayList<String> act = new ArrayList<>();
        if (!pre.isEmpty()) {
            show.add("🏠 压缩包根");
            act.add("");
            show.add("⬆ 上级");
            act.add("..");
        }
        if (subsIn != null) {
            for (String d : subsIn) {
                if (d == null || d.isEmpty()) continue;
                show.add("📁 " + d);
                act.add(d);
            }
        }
        if (show.isEmpty()) { toast("这个压缩包里没有子文件夹"); return; }
        try {
            new AlertDialog.Builder(this)
                    .setTitle("包内文件夹：" + f.getName() + (pre.isEmpty() ? "" : "  /  " + pre.substring(0, pre.length() - 1)))
                    .setItems(show.toArray(new String[0]), new DialogInterface.OnClickListener() {
                        public void onClick(DialogInterface d, int which) {
                            d.dismiss();
                            if (which >= act.size()) return;
                            String a = act.get(which);
                            String np;
                            if (a.isEmpty()) np = "";
                            else if ("..".equals(a)) np = ArcPath.up(pre);
                            else np = ArcPath.join(pre, a);
                            openArchive(f, np);
                        }
                    })
                    .setNegativeButton("取消", null)
                    .show();
        } catch (Throwable t) {
            toast("菜单打不开：" + t.getMessage());
        }
    }
    /** 单击图片弹出：列出当前所在目录下的子文件夹，点一个直接跳过去看 */
    private void showDirPicker() {
        // 正在看压缩包 → 列包内部这一层的文件夹
        if (curIsArc && curPath != null) {
            String[] subs = current == null ? null : current.subDirs();
            if (subs == null || subs.length == 0) {
                if (curPrefix.isEmpty()) { toast("这个压缩包里没有子文件夹"); return; }
            }
            showArcPicker(curPath, curPrefix, subs == null ? new String[0] : subs);
            return;
        }
        File base = null;
        try {
            if (curPath != null) {
                base = curPath.isDirectory() ? curPath : curPath.getParentFile();
            }
        } catch (Throwable ignored) { }
        if (base == null) base = rootDir();
        if (base == null || !base.canRead()) { toast("当前并非某个目录，先点「打开」选一下"); return; }

        final File b = base;
        File[] subs = null;
        try { subs = b.listFiles(); } catch (Throwable ignored) { }
        ArrayList<File> dirs = new ArrayList<>();
        if (subs != null) {
            for (File f : subs) {
                if (!f.isDirectory()) continue;
                if (!showHidden && f.getName().startsWith(".")) continue;
                dirs.add(f);
            }
        }
        Collections.sort(dirs, new Comparator<File>() {
            public int compare(File a, File c) { return ImgNames.compareNatural(a.getName(), c.getName()); }
        });

        final File parent = b.getParentFile();
        boolean hasUp = parent != null && parent.canRead();
        if (hasUp) dirs.add(0, null);   // 占位：第 0 项是「上级」

        String[] items = new String[dirs.size()];
        for (int i = 0; i < dirs.size(); i++) {
            File d = dirs.get(i);
            items[i] = d == null ? "⬆ 上级：" + parent.getName() : "\uD83D\uDCC1 " + d.getName();
        }
        if (items.length == 0) items = new String[]{"（这个目录下没有子文件夹）"};

        final ArrayList<File> list = dirs;
        try {
            new AlertDialog.Builder(this)
                    .setTitle("当前文件夹：" + b.getName())
                    .setItems(items, new DialogInterface.OnClickListener() {
                        public void onClick(DialogInterface d, int which) {
                            d.dismiss();
                            if (which >= list.size()) return;
                            File t = list.get(which);
                            if (t == null) { browse(parent); return; }
                            openDir(t);
                        }
                    })
                    .setNeutralButton("看列表", new DialogInterface.OnClickListener() {
                        public void onClick(DialogInterface d, int w) { d.dismiss(); browse(b); }
                    })
                    .setNegativeButton("取消", null)
                    .show();
        } catch (Throwable t) {
            toast("菜单打不开：" + t.getMessage());
        }
    }

    private void openDir(final File dir) { openDir(dir, sortMode); }

    private void openDir(final File dir, final int mode) {
        curPath = dir;
        curIsArc = false;
        curPrefix = "";
        curTitle = dir.getName();
        status.setText("正在索引 " + curTitle + " …");
        loading = true;
        // 进阅读就收起书柜
        shelfMode = false;
        shelf.setVisibility(View.GONE);
        reader.setVisibility(View.VISIBLE);
        SortRule.remember(this, dir.getAbsolutePath(), mode);
        new Thread(new Runnable() {
            public void run() {
                try {
                    final FileDirSource s = new FileDirSource(dir, mode);
                    ui.post(new Runnable() {
                        public void run() {
                            loading = false;
                            if (s.size() == 0) {
                                status.setText(curTitle + " 里没有图片，下面看它的子文件夹");
                                browse(dir);
                                return;
                            }
                            attach(s, curTitle);
                        }
                    });
                } catch (final Throwable t) {
                    ui.post(new Runnable() {
                        public void run() {
                            loading = false;
                            status.setText("打开失败: " + t.getMessage());
                        }
                    });
                }
            }
        }).start();
    }

    private TextView mkBtn(String t) {
        TextView v = new TextView(this);
        v.setText(t);
        v.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        v.setTextColor(Color.WHITE);
        v.setGravity(Gravity.CENTER);
        v.setBackgroundColor(0xEE2B2B2B);
        v.setPadding(dp(12), 0, dp(12), 0);
        return v;
    }

    // ---------------- 书柜 ----------------

    private String rootPref() {
        return getSharedPreferences("cfg", MODE_PRIVATE).getString("shelfRoot", null);
    }

    private void setRootPref(String p) {
        getSharedPreferences("cfg", MODE_PRIVATE).edit().putString("shelfRoot", p).apply();
    }

    private static boolean samePath(String a, String b) {
        if (a == null || b == null) return false;
        String x = a.replace('\\', '/'), y = b.replace('\\', '/');
        while (x.endsWith("/")) x = x.substring(0, x.length() - 1);
        while (y.endsWith("/")) y = y.substring(0, y.length() - 1);
        return x.equalsIgnoreCase(y);
    }

    private String tailOf(String path) {
        if (path == null) return "";
        String p = path;
        while (p.endsWith("/")) p = p.substring(0, p.length() - 1);
        int i = p.lastIndexOf('/');
        return i >= 0 ? p.substring(i + 1) : p;
    }

    private void showShelfRoot() {
        String r = rootPref();
        if (r == null) { pickRoot(null); return; }
        int m = SortRule.recall(this, r);
        if (m < 0) m = SortRule.defaultMode(this);
        openShelfAt(r, m, true);
    }

    private void openShelfAt(String dir, int mode, boolean resetScroll) {
        if (dir == null || dir.isEmpty()) { pickRoot(null); return; }
        // 进书柜前记住来处的排序，返回上级时还原
        if (shelfDir != null && !shelfDir.isEmpty() && !samePath(shelfDir, dir)) {
            SortRule.remember(this, shelfDir, sortMode);
        }
        shelfDir = dir;
        sortMode = mode;
        shelfMode = true;
        SortRule.remember(this, dir, mode);
        reader.setVisibility(View.GONE);
        shelf.setVisibility(View.VISIBLE);
        String r = rootPref();
        upBtn.setVisibility(r != null && !samePath(dir, r) ? View.VISIBLE : View.GONE);
        topbar.setText(tailOf(dir) + "   ·   " + SortRule.label(mode));
        shelf.load(dir, mode, resetScroll);
        updateStatus();
    }

    private void shelfUp() {
        if (shelfDir == null || shelfDir.isEmpty()) return;
        File p = new File(shelfDir).getParentFile();
        if (p == null) return;
        if (!hasAccess() || !p.canRead()) { toast("上级目录读不了"); return; }
        int m = SortRule.recall(this, p.getAbsolutePath());
        if (m < 0) m = sortMode;
        openShelfAt(p.getAbsolutePath(), m, true);
    }

    private void enterShelf(File dir, int mode) {
        openShelfAt(dir.getAbsolutePath(), mode, true);
    }

    /** 书柜里点一本书：文件夹直接看，只有子文件夹就进下一层 */
    private void openBook(Book b) {
        if (b == null) return;
        if (!b.isDir) { openArchive(new File(b.path)); return; }
        File f = new File(b.path);
        int n = b.count >= 0 ? b.count : ShelfView.countImages(f, 0, 1);
        boolean hasSub = hasSubBooks(f);
        if (n == 0) { enterShelf(f, sortMode); return; }
        // 纯图片目录按文件名升序；还有子文件夹的目录沿用当前排序
        openDir(f, hasSub ? sortMode : SortRule.NAME_ASC);
    }

    private boolean hasSubBooks(File d) {
        File[] fs = d.listFiles();
        if (fs == null) return false;
        for (File f : fs) {
            if (f.isDirectory()) {
                String nm = f.getName();
                if (nm.equals("__MACOSX") || nm.equals(".thumbnails")) continue;
                return true;
            }
            if (ShelfView.isArchive(f.getName())) return true;
        }
        return false;
    }

    /** 长按一本书：封皮 / 打开 / 进目录 */
    private void bookMenu(final Book b) {
        final ArrayList<String> items = new ArrayList<>();
        final ArrayList<Integer> act = new ArrayList<>();
        items.add("打开"); act.add(0);
        items.add("设为封皮…"); act.add(1);
        if (CoverStore.spec(this, b) != null) { items.add("取消封皮"); act.add(2); }
        if (b.isDir) { items.add("进入这个文件夹"); act.add(3); }
        items.add("刷新封面"); act.add(4);
        new AlertDialog.Builder(this)
                .setTitle(b.name)
                .setItems(items.toArray(new String[0]), new DialogInterface.OnClickListener() {
                    public void onClick(DialogInterface d, int which) {
                        d.dismiss();
                        int a = act.get(which);
                        if (a == 0) openBook(b);
                        else if (a == 1) setCover(b);
                        else if (a == 2) {
                            CoverStore.clearSpec(MainActivity.this, b);
                            shelf.forget(b.path);
                            shelf.load(shelfDir, sortMode, false);
                        } else if (a == 3) {
                            enterShelf(new File(b.path), sortMode);
                        } else {
                            shelf.forget(b.path);
                            CoverStore.dropCache(MainActivity.this, b);
                            shelf.load(shelfDir, sortMode, false);
                        }
                    }
                })
                .setNegativeButton("取消", null)
                .show();
    }

    private void setCover(final Book b) {
        toast("正在列出可当封皮的图…");
        new Thread(new Runnable() {
            public void run() {
                final ArrayList<String> names;
                ArrayList<String> tmp = new ArrayList<>();
                try {
                    tmp = CoverStore.coverChoices(MainActivity.this, b);
                } catch (Throwable ignored) { }
                names = tmp;
                ui.post(new Runnable() {
                    public void run() {
                        if (names.isEmpty()) { toast("这本书里没找到图片"); return; }
                        final String[] arr = names.toArray(new String[0]);
                        new AlertDialog.Builder(MainActivity.this)
                                .setTitle("选一张当封皮（共 " + arr.length + " 张）")
                                .setItems(arr, new DialogInterface.OnClickListener() {
                                    public void onClick(DialogInterface d, int which) {
                                        d.dismiss();
                                        CoverStore.setSpec(MainActivity.this, b, arr[which]);
                                        shelf.forget(b.path);
                                        shelf.load(shelfDir, sortMode, false);
                                    }
                                })
                                .setNegativeButton("取消", null)
                                .show();
                    }
                });
            }
        }).start();
    }

    /** 选书柜根目录：目录清单，点进去，点「用这个目录」确认 */
    private void pickRoot(File dir) {
        if (!hasAccess()) { ensurePermThenBrowse(); return; }
        if (dir == null) {
            final ArrayList<File> vs = volumes();
            if (vs.isEmpty()) { toast("没有可读的存储"); return; }
            if (vs.size() > 1) {
                ArrayList<String> labels = new ArrayList<>();
                for (File v : vs) labels.add(volLabel(v));
                new AlertDialog.Builder(this)
                        .setTitle("选择存储位置")
                        .setItems(labels.toArray(new String[0]), new DialogInterface.OnClickListener() {
                            public void onClick(DialogInterface d, int which) {
                                d.dismiss();
                                pickRoot(vs.get(which));
                            }
                        })
                        .setNegativeButton("取消", null)
                        .show();
                return;
            }
            dir = vs.get(0);
        }
        final File cur = dir;
        File[] fs;
        try { fs = cur.listFiles(); } catch (Throwable t) { fs = null; }
        ArrayList<File> dirs = new ArrayList<>();
        if (fs != null) for (File f : fs) {
            if (!f.isDirectory()) continue;
            if (!showHidden && f.getName().startsWith(".")) continue;
            dirs.add(f);
        }
        Collections.sort(dirs, new Comparator<File>() {
            public int compare(File a, File b) { return ImgNames.compareNatural(a.getName(), b.getName()); }
        });
        final File parent = cur.getParentFile();
        final int extra = 1 + (parent != null && parent.canRead() ? 1 : 0);
        String[] items = new String[dirs.size() + extra];
        items[0] = "✔ 把这里当书柜（" + cur.getName() + "）";
        if (extra == 2) items[1] = "⬆ 上级：" + parent.getName();
        for (int i = 0; i < dirs.size(); i++) items[i + extra] = "📁 " + dirs.get(i).getName();
        final ArrayList<File> list = dirs;
        new AlertDialog.Builder(this)
                .setTitle("选择书柜目录：" + cur.getAbsolutePath())
                .setItems(items, new DialogInterface.OnClickListener() {
                    public void onClick(DialogInterface d, int which) {
                        d.dismiss();
                        if (which == 0) {
                            setRootPref(cur.getAbsolutePath());
                            openShelfAt(cur.getAbsolutePath(), SortRule.defaultMode(MainActivity.this), true);
                        } else if (extra == 2 && which == 1) {
                            pickRoot(parent);
                        } else {
                            pickRoot(list.get(which - extra));
                        }
                    }
                })
                .setNegativeButton("取消", null)
                .show();
    }

    /** 主菜单：书柜 / 打开 / 排序 */
    private void mainMenu() {
        String[] items = {"书柜", "打开目录或压缩包", "排序…", "选择书柜根目录",
                showHidden ? "隐藏文件：显示中 ✓" : "隐藏文件：不显示 ✗"};
        new AlertDialog.Builder(this)
                .setTitle(shelfMode ? "书柜" : "阅读")
                .setItems(items, new DialogInterface.OnClickListener() {
                    public void onClick(DialogInterface d, int which) {
                        d.dismiss();
                        if (which == 0) showShelfRoot();
                        else if (which == 1) ensurePermThenBrowse();
                        else if (which == 2) sortMenu();
                        else if (which == 3) pickRoot(null);
                        else toggleHidden();
                    }
                })
                .setNegativeButton("取消", null)
                .show();
    }

    private void sortMenu() {
        final int[] modes = {SortRule.NAME_ASC, SortRule.NAME_DESC, SortRule.TIME_ASC, SortRule.TIME_DESC};
        String[] items = new String[modes.length];
        for (int i = 0; i < modes.length; i++) items[i] = SortRule.label(modes[i]);
        new AlertDialog.Builder(this)
                .setTitle("排序（当前 " + SortRule.label(sortMode) + "）")
                .setItems(items, new DialogInterface.OnClickListener() {
                    public void onClick(DialogInterface d, int which) {
                        d.dismiss();
                        int m = modes[which];
                        sortMode = m;
                        SortRule.setDefaultMode(MainActivity.this, m);
                        if (shelfMode) {
                            SortRule.remember(MainActivity.this, shelfDir, m);
                            topbar.setText(tailOf(shelfDir) + "   ·   " + SortRule.label(m));
                            shelf.load(shelfDir, m, false);
                        } else if (curPath != null && curPath.isDirectory()) {
                            openDir(curPath, m);
                        }
                        updateStatus();
                    }
                })
                .setNegativeButton("取消", null)
                .show();
    }

    private void toggleHidden() {
        showHidden = !showHidden;
        getSharedPreferences("cfg", MODE_PRIVATE).edit().putBoolean("hidden", showHidden).apply();
        shelf.setShowHidden(showHidden);
        if (shelfMode) shelf.load(shelfDir, sortMode, false);
        toast(showHidden ? "显示隐藏文件（. 开头的）" : "不显示隐藏文件");
    }

    private void readerMenu() {
        ArrayList<String> items = new ArrayList<>();
        items.add("返回书柜");
        items.add("切换页（目录 / 包内目录）");
        items.add("排序…");
        new AlertDialog.Builder(this)
                .setTitle(curTitle == null ? "阅读" : curTitle)
                .setItems(items.toArray(new String[0]), new DialogInterface.OnClickListener() {
                    public void onClick(DialogInterface d, int which) {
                        d.dismiss();
                        if (which == 0) {
                            String r = rootPref();
                            if (r != null && !shelfDir.isEmpty()) openShelfAt(shelfDir, sortMode, false);
                            else showShelfRoot();
                        } else if (which == 1) showDirPicker();
                        else sortMenu();
                    }
                })
                .setNegativeButton("取消", null)
                .show();
    }

    /** Java 层崩溃（含 OOM）留一份堆栈，重启后能交给开发者定位 */
    private void installCrashLog() {
        final Thread.UncaughtExceptionHandler def = Thread.getDefaultUncaughtExceptionHandler();
        Thread.setDefaultUncaughtExceptionHandler(new Thread.UncaughtExceptionHandler() {
            public void uncaughtException(Thread t, Throwable e) {
                try {
                    File dir = getExternalFilesDir(null);
                    if (dir == null) dir = getFilesDir();
                    FileWriter w = new FileWriter(new File(dir, "崩溃.txt"), true);
                    w.write(new SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.US).format(new Date())
                            + "  thread=" + t.getName() + "  文件=" + curTitle
                            + "  路径=" + (curPath == null ? "?" : curPath.getAbsolutePath())
                            + "  包内=" + curPrefix + "\n");
                    StringWriter sw = new StringWriter();
                    e.printStackTrace(new PrintWriter(sw));
                    w.write(sw.toString() + "\n");
                    w.close();
                } catch (Throwable ignored) {
                }
                if (def != null) def.uncaughtException(t, e);
                else {
                    android.os.Process.killProcess(android.os.Process.myPid());
                    System.exit(1);
                }
            }
        });
    }

    /** 读文件头判断真实容器格式，识别不出来返回 null */
    private static String sniff(File f) {
        FileInputStream in = null;
        try {
            in = new FileInputStream(f);
            byte[] b = new byte[8];
            int n = in.read(b);
            if (n >= 4 && b[0] == 'P' && b[1] == 'K' && (b[2] == 3 || b[2] == 5) && (b[3] == 4 || b[3] == 6)) return "zip";
            if (n >= 6 && b[0] == 'R' && b[1] == 'a' && b[2] == 'r' && b[3] == '!' && b[4] == 0x1A && b[5] == 0x07) return "rar";
            if (n >= 6 && b[0] == 0x37 && b[1] == 0x7A && b[2] == (byte) 0xBC && b[3] == (byte) 0xAF && b[4] == 0x27 && b[5] == 0x1C) return "7z";
        } catch (Throwable ignored) {
        } finally {
            if (in != null) try { in.close(); } catch (Throwable ignored) { }
        }
        return null;
    }

    /** 把打开失败的原因追加写到应用私有目录，方便排查 */
    private String logErr(File f, String msg) {
        File dir = getExternalFilesDir(null);
        if (dir == null) dir = getFilesDir();
        File log = new File(dir, "打开失败.txt");
        try {
            FileWriter w = new FileWriter(log, true);
            String t = new SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.US).format(new Date());
            w.write(t + "  " + f.getAbsolutePath() + "\n    " + msg + "\n");
            w.close();
        } catch (Throwable ignored) {
        }
        return log.getAbsolutePath();
    }

    private void openArchive(final File f) { openArchive(f, ""); }

    /** prefix 是压缩包内部的子目录（空串=包根），用来在包内一层层浏览 */
    private void openArchive(final File f, final String prefix) {
        final String pf = ArcPath.norm(prefix);
        shelfMode = false;
        if (shelf != null) {
            shelf.setVisibility(View.GONE);
            reader.setVisibility(View.VISIBLE);
        }
        curPath = f;
        curIsArc = true;
        curPrefix = pf;
        curTitle = f.getName();
        if (!pf.isEmpty()) curTitle = f.getName() + " / " + pf.substring(0, pf.length() - 1);
        status.setText("正在打开 " + curTitle + " …");
        loading = true;
        // 大包（几百 MB、条目上万）读目录要几秒，中途给个提示，别让人以为死了
        final String title0 = curTitle;
        ui.postDelayed(new Runnable() {
            public void run() {
                if (loading && title0.equals(curTitle)) status.setText(title0 + "  正在读目录…（包大，请稍等）");
            }
        }, 5000);
        new Thread(new Runnable() {
            public void run() {
                Source s = null;
                String err = null;
                try {
                    // 先看文件头判断真实格式（压缩包被改过扩展名也能读）
                    String magic = sniff(f);
                    String n = f.getName().toLowerCase();
                    if (magic == null) {
                        if (n.endsWith(".zip") || n.endsWith(".cbz")) magic = "zip";
                        else if (n.endsWith(".rar") || n.endsWith(".cbr")) magic = "rar";
                        else if (n.endsWith(".7z")) magic = "7z";
                    }
                    if ("zip".equals(magic)) {
                        try {
                            s = new ZipSource(f, pf);
                        } catch (Throwable zt) {
                            // 标准 ZipFile 打不开（ZIP64 / 名字过长 / 结构挑刺）→ 换 commons-compress 再试
                            try {
                                s = new ZipSourceCC(f, pf);
                            } catch (Throwable zt2) {
                                throw new IOException(String.valueOf(zt.getMessage() == null ? zt : zt.getMessage())
                                        + " / 兜底也失败：" + (zt2.getMessage() == null ? zt2.toString() : zt2.getMessage()));
                            }
                        }
                    } else if ("rar".equals(magic)) {
                        s = new RarSource(f, pf);
                    } else if ("7z".equals(magic)) {
                        File cache = new File(cacheDirFor(f), String.valueOf(Math.abs(f.getAbsolutePath().hashCode())));
                        s = new SevenZSource(f, cache, pf);
                    } else {
                        err = "不认识的格式（文件头不是 zip/rar/7z）";
                    }
                } catch (Throwable t) {
                    err = t.getMessage() == null ? t.toString() : t.getMessage();
                    if (s != null) { try { s.close(); } catch (Throwable ignored) { } }
                    s = null;
                }
                final Source fs = s;
                final String ferr = err;
                ui.post(new Runnable() {
                    public void run() {
                        loading = false;
                        if (fs == null) {
                            String logPath = logErr(f, ferr);
                            status.setText(curTitle + " 打开失败: " + ferr + "\n出错记录: " + logPath);
                            return;
                        }
                        if (fs.size() == 0) {
                            String[] subs = fs.subDirs();
                            fs.close();
                            if (subs != null && subs.length > 0) {
                                status.setText(curTitle + " 这一层没图片，选下面的文件夹");
                                showArcPicker(f, pf, subs);
                            } else {
                                status.setText(curTitle + " 里没找到图片");
                            }
                            return;
                        }
                        attach(fs, curTitle);
                    }
                });
            }
        }).start();
    }

    private void attach(Source s, String title) {
        if (current != null) { try { current.close(); } catch (Throwable ignored) { } }
        current = s;
        curTitle = title;
        reader.setSource(s);
        reader.feedNext(BATCH);
        getSharedPreferences("cfg", MODE_PRIVATE).edit().putString("last", title).apply();
        updateStatus();
    }

    private void updateStatus() {
        if (shelfMode) {
            int n = shelf == null ? 0 : shelf.books().size();
            status.setText(tailOf(shelfDir) + "   ·   " + n + " 格   ·   " + SortRule.label(sortMode));
            return;
        }
        if (current == null) {
            status.setText("点右下角「打开」选目录或压缩包");
            return;
        }
        int total = current.size();
        int pos = Math.min(reader.topIndex() + 1, total);
        String extra = "";
        if (current instanceof SevenZSource) {
            SevenZSource z = (SevenZSource) current;
            if (z.unpackError() != null) extra = "  (7z 解压出错)";
            else if (z.unpackedCount() < total) extra = "  解压 " + z.unpackedCount() + "/" + total;
        }
        status.setText(curTitle + "   " + pos + "/" + total + " 页" + extra);
    }

    @Override
    public void onWindowFocusChanged(boolean has) {
        super.onWindowFocusChanged(has);
        if (has) {
            getWindow().getDecorView().setSystemUiVisibility(
                    View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                            | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                            | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                            | View.SYSTEM_UI_FLAG_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
        }
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (!hasAccess()) {
            status.setText("需要在设置里开「所有文件访问」权限");
        }
        ui.postDelayed(tick, 400);
    }

    private final Runnable tick = new Runnable() {
        public void run() {
            if (!isFinishing()) {
                if (current != null && !loading && reader.nearEnd()) reader.feedNext(BATCH);
                updateStatus();
                ui.postDelayed(this, 400);
            }
        }
    };
}
