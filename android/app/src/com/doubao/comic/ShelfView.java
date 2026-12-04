package com.doubao.comic;

import android.annotation.SuppressLint;
import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.util.LruCache;
import android.view.MotionEvent;
import android.view.VelocityTracker;
import android.view.View;
import android.view.ViewConfiguration;
import android.widget.Scroller;

import java.io.File;
import java.util.ArrayList;
import java.util.Collections;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/** 书柜：封面缩略图网格。一个文件夹 / 一个压缩包 = 一格 */
final class ShelfView extends View {

    interface Listener {
        void onOpenBook(Book b);

        void onLongPressBook(Book b);
    }

    private final ArrayList<Book> books = new ArrayList<>();
    private final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
    private final Paint tp = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Scroller scroller;
    private final int touchSlop;
    private final ExecutorService pool = Executors.newFixedThreadPool(3);
    private final LruCache<String, Bitmap> mem = new LruCache<String, Bitmap>(24 * 1024 * 1024) {
        protected int sizeOf(String k, Bitmap v) {
            return v == null ? 0 : v.getByteCount();
        }
    };
    private final ArrayList<String> pending = new ArrayList<>();

    private String dir = "";
    private boolean showHidden = true;
    private int sortMode = SortRule.NAME_ASC;
    private Listener listener;
    private String emptyText = "空文件夹";

    private int cols = 3, cardW, cardH, gap, coverH, padTop = 0, bottomInset = 0;
    private final java.util.HashSet<String> inFlight = new java.util.HashSet<>();
    private float downX, downY, lastY;
    private int scrollY, maxScroll;
    private boolean dragging, moved;
    private VelocityTracker vt;
    private Book pressed;
    private final android.os.Handler ui = new android.os.Handler(android.os.Looper.getMainLooper());
    private final Runnable lpTask = new Runnable() {
        public void run() {
            if (!moved && pressed != null) {
                moved = true;
                handleLongPress(downX, downY);
                pressed = null;
            }
        }
    };

    ShelfView(Context c) {
        super(c);
        scroller = new Scroller(c);
        touchSlop = ViewConfiguration.get(c).getScaledTouchSlop();
        tp.setColor(0xFFEDEDED);
        tp.setTextSize(dp(13));
        tp.setTypeface(Typeface.DEFAULT);
        setBackgroundColor(0xFF121212);
        setFocusable(true);
    }

    private float dp(float v) {
        return v * getResources().getDisplayMetrics().density;
    }

    void setListener(Listener l) {
        listener = l;
    }

    String dir() {
        return dir;
    }

    int sortMode() {
        return sortMode;
    }

    /** 换目录 / 换排序：后台扫一遍，再回主线程铺格子 */
    void load(final String path, final int mode, final boolean resetScroll) {
        dir = path;
        sortMode = mode;
        books.clear();
        emptyText = "读取中…";
        invalidate();
        if (path == null || path.isEmpty()) {
            emptyText = "还没有添加书柜目录";
            return;
        }
        pool.execute(new Runnable() {
            public void run() {
                final ArrayList<Book> got = new ArrayList<>();
                final String em = scan(path, mode, got, showHidden);
                post(new Runnable() {
                    public void run() {
                        books.clear();
                        books.addAll(got);
                        emptyText = em == null ? "这里没有漫画" : em;
                        if (resetScroll) scrollY = 0;
                        layoutCards();
                        invalidate();
                        startCoverLoad();
                    }
                });
            }
        });
    }

    private void startCoverLoad() {
        // 只预取最先几本，其余等滚到眼前再加载，避免一进目录就开几十个压缩包
        final ArrayList<Book> snapshot = new ArrayList<>(books);
        int n = Math.min(9, snapshot.size());
        for (int i = 0; i < n; i++) requestCover(snapshot.get(i));
    }

    void setShowHidden(boolean v) {
        showHidden = v;
    }

    void setInsets(int top, int bottom) {
        padTop = top;
        bottomInset = Math.max(0, bottom);
        layoutCards();
        invalidate();
    }

    private void requestCover(final Book b) {
        if (b == null) return;
        if (mem.get(b.path) != null) return;
        synchronized (inFlight) {
            if (inFlight.contains(b.path)) return;
            inFlight.add(b.path);
        }
        pool.execute(new Runnable() {
            public void run() {
                final Bitmap bm = CoverStore.load(getContext(), b);
                synchronized (inFlight) { inFlight.remove(b.path); }
                if (bm == null) return;
                post(new Runnable() {
                    public void run() {
                        mem.put(b.path, bm);
                        invalidate();
                    }
                });
            }
        });
    }

    /** onDraw 时给眼前的格子补封面 */
    private void ensureCovers(int firstRow, int lastRow) {
        for (int r = firstRow; r <= lastRow; r++) {
            for (int c = 0; c < cols; c++) {
                int idx = r * cols + c;
                if (idx < 0 || idx >= books.size()) continue;
                requestCover(books.get(idx));
            }
        }
    }

    /** 后台线程里扫目录，返回空态提示文字 */
    private static String scan(String path, int mode, ArrayList<Book> out, boolean showHidden) {
        File d = new File(path);
        if (!d.isDirectory()) return "目录不存在：" + path;
        File[] fs = d.listFiles();
        if (fs == null) return "没有权限读这个目录";
        for (File f : fs) {
            String nm = f.getName();
            if (nm.equalsIgnoreCase("__MACOSX") || nm.equals("Thumbs.db")) continue;
            if (!showHidden && nm.startsWith(".")) continue;
            if (f.isDirectory()) {
                Book b = new Book(f.getAbsolutePath(), nm, true, f.lastModified());
                b.count = countImages(f, 0, 2000);
                out.add(b);
            } else if (isArchive(nm)) {
                Book b = new Book(f.getAbsolutePath(), nm, false, f.lastModified());
                out.add(b);
            }
        }
        Collections.sort(out, SortRule.bookCmp(mode));
        return out.isEmpty() ? "这个文件夹里没有子文件夹或压缩包" : null;
    }

    static boolean isArchive(String name) {
        String n = name.toLowerCase();
        return n.endsWith(".zip") || n.endsWith(".cbz") || n.endsWith(".rar")
                || n.endsWith(".cbr") || n.endsWith(".7z");
    }

    static int countImages(File d, int depth, int cap) {
        if (depth > 4) return 0;
        File[] fs = d.listFiles();
        if (fs == null) return 0;
        int n = 0;
        for (File f : fs) {
            if (n >= cap) break;
            String nm = f.getName();
            if (nm.equalsIgnoreCase("__MACOSX") || nm.equals(".thumbnails")) continue;
            if (f.isDirectory()) n += countImages(f, depth + 1, cap - n);
            else if (ImgNames.isImage(nm)) n++;
        }
        return n;
    }

    /** 某本书里有没有图片（决定点一下是直接看还是进下一层） */
    static boolean hasImages(Book b) {
        try {
            if (b.isDir) return countImages(new File(b.path), 0, 1) > 0;
            return b.count > 0;
        } catch (Throwable t) {
            return true;
        }
    }

    private void layoutCards() {
        int w = getWidth();
        if (w <= 0) return;
        gap = (int) dp(10);
        int margin = (int) dp(12);
        int target = (int) dp(112);
        cols = Math.max(2, (w - margin * 2 + gap) / (target + gap));
        cardW = (w - margin * 2 - gap * (cols - 1)) / cols;
        coverH = cardW * 3 / 2;
        cardH = coverH + (int) dp(30);
        int rows = (books.size() + cols - 1) / cols;
        maxScroll = Math.max(0, padTop + rows * (cardH + gap) + margin + bottomInset - getHeight());
        if (scrollY > maxScroll) scrollY = maxScroll;
        if (scrollY < 0) scrollY = 0;
    }

    @Override
    protected void onSizeChanged(int w, int h, int ow, int oh) {
        super.onSizeChanged(w, h, ow, oh);
        layoutCards();
    }

    @Override
    protected void onDraw(Canvas cv) {
        int w = getWidth();
        int margin = (int) dp(12);
        if (books.isEmpty()) {
            tp.setColor(0xFF888888);
            tp.setTextSize(dp(14));
            tp.setTextAlign(Paint.Align.CENTER);
            cv.drawText(emptyText, w / 2f, getHeight() / 2f, tp);
            return;
        }
        int first = Math.max(0, (scrollY - padTop) / (cardH + gap) - 1);
        int last = Math.min(books.size() - 1, first + ((getHeight() / (cardH + gap)) + 2) * cols);
        for (int i = first * cols; i < books.size() && i <= last * cols + cols; i++) {
            int r = i / cols, c = i % cols;
            int x = margin + c * (cardW + gap);
            int y = padTop + r * (cardH + gap) - scrollY;
            if (y > getHeight() || y + cardH < 0) continue;
            drawCard(cv, books.get(i), x, y);
        }
        ensureCovers(first, last);
    }

    private void drawCard(Canvas cv, Book b, int x, int y) {
        RectF box = new RectF(x, y, x + cardW, y + coverH);
        // 封面底
        p.setColor(0xFF202020);
        p.setStyle(Paint.Style.FILL);
        cv.drawRoundRect(box, dp(6), dp(6), p);

        Bitmap bm = mem.get(b.path);
        if (bm != null && !bm.isRecycled()) {
            float sc = Math.max(box.width() / bm.getWidth(), box.height() / bm.getHeight());
            float dw = bm.getWidth() * sc, dh = bm.getHeight() * sc;
            RectF dst = new RectF(box.centerX() - dw / 2, box.centerY() - dh / 2,
                    box.centerX() + dw / 2, box.centerY() + dh / 2);
            cv.save();
            cv.clipRect(box);
            cv.drawBitmap(bm, null, dst, p);
            cv.restore();
            // 底部压一点黑，标题更清楚
            p.setColor(0x66000000);
            cv.drawRect(x, y + coverH - dp(26), x + cardW, y + coverH, p);
        } else {
            drawFolderIcon(cv, box);
        }

        // 角标：张数
        if (b.count > 0) {
            String t = b.count >= 1000 ? (b.count / 1000) + "k" : String.valueOf(b.count);
            tp.setTextSize(dp(10));
            tp.setTextAlign(Paint.Align.LEFT);
            float tw = tp.measureText(t);
            p.setColor(0xCC000000);
            cv.drawRoundRect(new RectF(x + dp(4), y + dp(4), x + dp(12) + tw, y + dp(18)), dp(4), dp(4), p);
            tp.setColor(0xFFFFFFFF);
            cv.drawText(t, x + dp(8), y + dp(14), tp);
        }
        if (b.isDir) {
            // 左上角小文件夹标记
            tp.setTextSize(dp(11));
            tp.setTextAlign(Paint.Align.RIGHT);
            tp.setColor(0xCCFFFFFF);
            cv.drawText("▣", x + cardW - dp(6), y + dp(15), tp);
        }

        // 标题
        tp.setTextAlign(Paint.Align.LEFT);
        tp.setTextSize(dp(12));
        tp.setColor(0xFFEDEDED);
        String nm = b.name;
        float avail = cardW - dp(2);
        if (tp.measureText(nm) > avail) {
            while (nm.length() > 1 && tp.measureText(nm + "…") > avail) nm = nm.substring(0, nm.length() - 1);
            nm = nm + "…";
        }
        cv.drawText(nm, x, y + coverH + dp(17), tp);
    }

    private void drawFolderIcon(Canvas cv, RectF box) {
        p.setStyle(Paint.Style.FILL);
        p.setColor(0xFF2E2E2E);
        cv.drawRoundRect(box, dp(6), dp(6), p);
        float cx = box.centerX(), cy = box.centerY();
        p.setColor(0xFF4A4A4A);
        cv.drawRoundRect(new RectF(cx - dp(24), cy - dp(18), cx + dp(24), cy + dp(18)), dp(4), dp(4), p);
        p.setColor(0xFF3A3A3A);
        cv.drawRect(cx - dp(24), cy - dp(24), cx - dp(6), cy - dp(14), p);
    }

    // ---------------- 触摸 ----------------

    @SuppressLint("ClickableViewAccessibility")
    @Override
    public boolean onTouchEvent(MotionEvent e) {
        if (vt == null) vt = VelocityTracker.obtain();
        vt.addMovement(e);
        switch (e.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
                scroller.forceFinished(true);
                downX = e.getX();
                downY = e.getY();
                lastY = downY;
                dragging = true;
                moved = false;
                pressed = bookAt(e.getX(), e.getY());
                ui.removeCallbacks(lpTask);
                if (pressed != null) ui.postDelayed(lpTask, 480);
                break;
            case MotionEvent.ACTION_MOVE:
                if (!dragging) break;
                float dy = lastY - e.getY();
                if (Math.abs(e.getY() - downY) > touchSlop || Math.abs(e.getX() - downX) > touchSlop) moved = true;
                if (moved) {
                    ui.removeCallbacks(lpTask);
                    scrollY += (int) dy;
                    clampScroll();
                    invalidate();
                }
                lastY = e.getY();
                break;
            case MotionEvent.ACTION_UP:
                dragging = false;
                ui.removeCallbacks(lpTask);
                if (!moved && pressed != null) {
                    if (listener != null) listener.onOpenBook(pressed);
                } else if (moved) {
                    vt.computeCurrentVelocity(1000);
                    int vy = (int) vt.getYVelocity();
                    if (Math.abs(vy) > 300) {
                        scroller.fling(0, scrollY, 0, -vy, 0, 0, 0, maxScroll);
                        invalidate();
                    }
                }
                pressed = null;
                if (vt != null) { vt.recycle(); vt = null; }
                break;
            case MotionEvent.ACTION_CANCEL:
                dragging = false;
                ui.removeCallbacks(lpTask);
                pressed = null;
                if (vt != null) { vt.recycle(); vt = null; }
                break;
        }
        return true;
    }

    /** 长按：交给 Activity 弹菜单 */
    @Override
    public boolean performLongClick() {
        return super.performLongClick();
    }

    Book pressedBook() {
        return pressed;
    }

    void handleLongPress(float x, float y) {
        Book b = bookAt(x, y);
        if (b != null && listener != null) listener.onLongPressBook(b);
    }

    private void clampScroll() {
        if (scrollY < 0) scrollY = 0;
        if (scrollY > maxScroll) scrollY = maxScroll;
    }

    private Book bookAt(float x, float y) {
        if (books.isEmpty()) return null;
        int margin = (int) dp(12);
        int row = (int) ((y + scrollY - padTop) / (cardH + gap));
        int col = (int) ((x - margin) / (cardW + gap));
        if (col < 0 || col >= cols || row < 0) return null;
        int idx = row * cols + col;
        if (idx < 0 || idx >= books.size()) return null;
        // 点在格子里（含标题行）
        int cx = margin + col * (cardW + gap);
        int cy = padTop + row * (cardH + gap) - scrollY;
        if (x < cx || x > cx + cardW || y < cy || y > cy + cardH) return null;
        return books.get(idx);
    }

    @Override
    public void computeScroll() {
        if (scroller.computeScrollOffset()) {
            scrollY = scroller.getCurrY();
            clampScroll();
            invalidate();
        }
    }

    void forget(String path) {
        Bitmap b = mem.remove(path);
        if (b != null && !b.isRecycled()) b.recycle();
        invalidate();
    }

    ArrayList<Book> books() {
        return books;
    }
}
