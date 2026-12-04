package com.doubao.comic;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;
import android.os.Handler;
import android.os.Looper;
import android.view.MotionEvent;
import android.view.ScaleGestureDetector;
import android.view.VelocityTracker;
import android.view.View;
import android.widget.OverScroller;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/** 纵向连续看图：每页按屏宽铺满，页与页紧贴，只解码可视区附近几页 */
public class ReaderView extends View {

    public static class Page {
        public int index;
        public String name;
        public int natW, natH;
        public int y, dispH;
        public Bitmap bmp;
        public android.graphics.Movie movie;   // GIF 动图
        public long movieStart;                // 本页开始播放的时间
        public boolean failed, loading, sized, probing;
    }

    public interface OnTapListener { void onTap(); }

    private OnTapListener tapCb;
    private float downX, downY;
    private long downT;
    private boolean moved;

    /** 单击（没拖动、时间短）时回调，用来弹出「当前文件夹」菜单 */
    public void setOnTapListener(OnTapListener l) { tapCb = l; }

    private final ArrayList<Page> pages = new ArrayList<>();
    private final Paint paint = new Paint(Paint.FILTER_BITMAP_FLAG);
    private final Paint bgPaint = new Paint();
    private final Rect dst = new Rect();
    private final Handler ui = new Handler(Looper.getMainLooper());
    private final ExecutorService pool = Executors.newSingleThreadExecutor();
    private final OverScroller scroller;
    private VelocityTracker vt;

    private Source src;
    private int fedIdx = 0;
    private int scrollTop = 0;
    private int totalH = 0;
    private float lastY = 0;
    private float lastX = 0;
    private int gap = 0;
    private int cachingPages = 3;

    // ---- 缩放：长按切 1x/2x，双指捏合 1x~4x，放大后可横向平移 ----
    private float zoom = 1f;
    private int panX = 0;
    private float pinchStartDist = 0;
    private float pinchStartZoom = 1f;
    private boolean pinching = false;
    private boolean longPressFired = false;
    private final Runnable longPressTask = new Runnable() {
        public void run() {
            longPressFired = true;
            toggleZoom();
        }
    };

    /** 原始字节的小 LRU，避免 probe 与 decode 各解一次包；同时按总字节封顶防 OOM */
    private static final int BYTE_CACHE_MAX = 28 * 1024 * 1024;
    private final LinkedHashMap<Integer, byte[]> byteCache = new LinkedHashMap<Integer, byte[]>(4, 0.75f, true);
    private int byteCacheBytes = 0;

    private void cachePut(int index, byte[] b) {
        byteCache.put(index, b);
        byteCacheBytes += b.length;
        java.util.Iterator<Map.Entry<Integer, byte[]>> it = byteCache.entrySet().iterator();
        while (byteCacheBytes > BYTE_CACHE_MAX && it.hasNext()) {
            Map.Entry<Integer, byte[]> e = it.next();
            if (e.getKey().intValue() == index) continue;
            byteCacheBytes -= e.getValue().length;
            it.remove();
        }
        // access-order 下刚放进去的在最后，淘汰最老的
        while (byteCache.size() > 4) {
            Map.Entry<Integer, byte[]> first = byteCache.entrySet().iterator().next();
            if (first.getKey().intValue() == index) break;
            byteCacheBytes -= first.getValue().length;
            byteCache.remove(first.getKey());
        }
        if (byteCacheBytes < 0) byteCacheBytes = 0;
    }

    public ReaderView(Context c) {
        super(c);
        scroller = new OverScroller(c);
        bgPaint.setColor(Color.BLACK);
        setBackgroundColor(Color.BLACK);
    }

    public void setGap(int g) {
        gap = Math.max(0, g);
        relayout();
        invalidate();
    }

    public String hint() { return src == null ? "" : src.label(); }

    public int totalPages() { return src == null ? 0 : src.size(); }

    public int fedPages() { return fedIdx; }

    public int topIndex() {
        if (pages.isEmpty()) return 0;
        for (int i = 0; i < pages.size(); i++) {
            if (pages.get(i).y + pages.get(i).dispH > scrollTop) return i;
        }
        return pages.size() - 1;
    }

    public boolean nearEnd() {
        if (pages.isEmpty()) return true;
        return totalH - (scrollTop + getHeight()) < getHeight() * 2;
    }

    public void setSource(Source s) {
        Source old = src;
        src = s;
        releasePages();
        fedIdx = 0;
        if (old != null) {
            final Source fo = old;
            pool.execute(new Runnable() {
                public void run() {
                    try { fo.close(); } catch (Throwable ignored) { }
                }
            });
        }
        invalidate();
    }

    public void clear() {
        releasePages();
        invalidate();
    }

    private void releasePages() {
        for (Page p : pages) {
            if (p.bmp != null && !p.bmp.isRecycled()) p.bmp.recycle();
            p.movie = null;
        }
        pages.clear();
        byteCache.clear();
        byteCacheBytes = 0;
        scrollTop = 0;
        totalH = 0;
    }

    /** 主线程：再喂 n 页（先给占位尺寸，真实尺寸后台探测） */
    public boolean feedNext(int n) {
        if (src == null) return false;
        int total = src.size();
        if (fedIdx >= total) return false;
        int w = getWidth() > 0 ? getWidth() : 1080;
        int added = 0;
        while (added < n && fedIdx < total) {
            Page p = new Page();
            p.index = fedIdx++;
            p.name = src.name(p.index);
            p.natW = w;
            p.natH = w * 16 / 10;
            p.y = totalH;
            p.dispH = Math.max(1, (int) ((long) p.natH * w / p.natW));
            totalH += p.dispH + gap;
            pages.add(p);
            added++;
        }
        if (added > 0) {
            invalidate();
            ensureSized();
        }
        return fedIdx < total;
    }

    private byte[] bytesOf(int index) {
        synchronized (byteCache) {
            byte[] b = byteCache.get(index);
            if (b != null) return b;
        }
        if (src == null) return null;
        try {
            byte[] b = src.load(index);
            if (b != null) {
                synchronized (byteCache) { cachePut(index, b); }
            }
            return b;
        } catch (Throwable t) {
            return null;
        }
    }

    private static int[] boundsOf(byte[] b) {
        if (b == null) return null;
        BitmapFactory.Options o = new BitmapFactory.Options();
        o.inJustDecodeBounds = true;
        BitmapFactory.decodeByteArray(b, 0, b.length, o);
        if (o.outWidth <= 0 || o.outHeight <= 0) return null;
        return new int[]{o.outWidth, o.outHeight};
    }

    private void ensureSized() {
        if (src == null || pages.isEmpty()) return;
        // 先只精探第一页：同一本漫画页面尺寸几乎一样，拿到首页比例就把其余页按比例铺开，
        // 大包（每页解压要几十 MB）才不会为了量尺寸把内存和时间全吃掉。
        Page p0 = pages.get(0);
        if (p0.sized) {
            boolean changed = false;
            for (Page p : pages) {
                if (p.sized || p.probing || p.failed) continue;
                p.natW = p0.natW;
                p.natH = p0.natH;
                p.sized = true;
                changed = true;
            }
            if (changed) {
                relayout();
                invalidate();
                ensureVisible();
            }
            return;
        }
        if (p0.probing || p0.failed) return;
        p0.probing = true;
        pool.execute(new Runnable() {
            public void run() {
                final int[] sz = boundsOf(bytesOf(p0.index));
                ui.post(new Runnable() {
                    public void run() {
                        p0.probing = false;
                        if (sz != null) {
                            p0.natW = sz[0];
                            p0.natH = sz[1];
                        } else {
                            p0.failed = true;
                        }
                        p0.sized = true;
                        relayout();
                        invalidate();
                        ensureVisible();
                    }
                });
            }
        });
    }

    private void ensureSizedAll() {
        for (int i = 0; i < pages.size(); i++) {
            final Page p = pages.get(i);
            if (p.sized || p.failed || p.probing) continue;
            p.probing = true;
            pool.execute(new Runnable() {
                public void run() {
                    final int[] sz = boundsOf(bytesOf(p.index));
                    ui.post(new Runnable() {
                        public void run() {
                            p.probing = false;
                            if (sz != null) {
                                p.natW = sz[0];
                                p.natH = sz[1];
                                p.sized = true;
                                relayout();
                                invalidate();
                                ensureVisible();
                            } else {
                                p.failed = true;
                                invalidate();
                            }
                        }
                    });
                }
            });
        }
    }

    /** 保证可视区解码，远处位图回收 */
    private void ensureVisible() {
        if (pages.isEmpty()) return;
        int h = getHeight();
        int first = -1, last = -1;
        for (int i = 0; i < pages.size(); i++) {
            Page p = pages.get(i);
            int top = p.y, bottom = p.y + p.dispH;
            if (bottom < scrollTop - h && i < pages.size() - 1) continue;
            if (top > scrollTop + h * 2) break;
            if (first < 0) first = i;
            last = i;
        }
        if (first < 0) return;
        for (int i = first; i <= last; i++) requestDecode(i);
        for (int i = 0; i < pages.size(); i++) {
            if (i >= first - cachingPages && i <= last + cachingPages) continue;
            Page p = pages.get(i);
            if (p.bmp != null && !p.bmp.isRecycled()) p.bmp.recycle();
            p.bmp = null;
        }
    }

    /** 手指快速滑动时，已经滑过去的页不要再排进解码队列，否则队列越排越长、预览一直「读取中」 */
    private boolean stillNeeded(Page p) {
        int h = Math.max(1, getHeight());
        int top = p.y, bottom = p.y + p.dispH;
        return bottom > scrollTop - h * 2 && top < scrollTop + h * 3;
    }

    private void requestDecode(final int idx) {
        if (idx < 0 || idx >= pages.size()) return;
        final Page p = pages.get(idx);
        if (p.bmp != null || p.movie != null || p.loading || p.failed) return;
        p.loading = true;
        final int targetW = pageWidth();
        pool.execute(new Runnable() {
            public void run() {
                if (!stillNeeded(p)) {
                    ui.post(new Runnable() { public void run() { p.loading = false; } });
                    return;
                }
                Bitmap b = null;
                byte[] bytes = bytesOf(p.index);
                if (bytes != null && bytes.length > 6 && bytes[0] == 'G' && bytes[1] == 'I' && bytes[2] == 'F') {
                    try {
                        final android.graphics.Movie mv = android.graphics.Movie.decodeByteArray(bytes, 0, bytes.length);
                        if (mv != null) {
                            final int mw = mv.width(), mh = mv.height();
                            ui.post(new Runnable() {
                                public void run() {
                                    p.loading = false;
                                    p.movie = mv;
                                    p.natW = mw > 0 ? mw : 1;
                                    p.natH = mh > 0 ? mh : 1;
                                    p.sized = true;
                                    relayout();
                                    invalidate();
                                    ensureVisible();
                                }
                            });
                            return;
                        }
                    } catch (Throwable ignored) { }
                }
                if (bytes != null) {
                    try {
                        BitmapFactory.Options o = new BitmapFactory.Options();
                        o.inJustDecodeBounds = true;
                        BitmapFactory.decodeByteArray(bytes, 0, bytes.length, o);
                        int sample = 1;
                        if (o.outWidth > 0) {
                            while (o.outWidth / (sample * 2) >= targetW) sample *= 2;
                        }
                        // 长条页（宽 800 高上万）按宽算的采样远远不够，会做出几十 MB 的 bitmap 直接 OOM。
                        // 再按总像素封顶，超了就继续加大采样。
                        final long MAX_PIX = 5L * 1000 * 1000;
                        if (o.outWidth > 0 && o.outHeight > 0) {
                            while ((long) o.outWidth * o.outHeight / ((long) sample * sample) > MAX_PIX) sample *= 2;
                        }
                        o.inJustDecodeBounds = false;
                        o.inSampleSize = sample;
                        o.inPreferredConfig = Bitmap.Config.RGB_565;
                        while (true) {
                            try {
                                b = BitmapFactory.decodeByteArray(bytes, 0, bytes.length, o);
                                break;
                            } catch (OutOfMemoryError om) {
                                // 内存实在不够就牺牲清晰度再来一次
                                if (o.inSampleSize >= 32) { b = null; break; }
                                o.inSampleSize *= 2;
                            }
                        }
                        if (b != null) b = ExifX.apply(b, bytes);
                    } catch (Throwable ignored) { }
                }
                final Bitmap fb = b;
                ui.post(new Runnable() {
                    public void run() {
                        p.loading = false;
                        if (fb == null) {
                            p.failed = true;
                        } else {
                            p.bmp = fb;
                            // 每一页解出来都按真实像素比例校正一次：横竖混排、跨页大图不会被拉扁
                            if (fb.getWidth() > 0 && fb.getHeight() > 0) {
                                float a1 = p.natH > 0 ? p.natW / (float) p.natH : 0;
                                float a2 = fb.getWidth() / (float) fb.getHeight();
                                if (a1 <= 0 || Math.abs(a1 - a2) / a2 > 0.02f) {
                                    p.natW = fb.getWidth();
                                    p.natH = fb.getHeight();
                                    relayout();
                                }
                            }
                        }
                        invalidate();
                    }
                });
            }
        });
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        relayout();
        ensureVisible();
    }

    /** 页面显示宽度 = 屏宽 × 缩放倍数，高度严格按原图比例算，绝不拉扁拉长 */
    private int pageWidth() {
        int w = getWidth() > 0 ? getWidth() : 1080;
        return Math.max(1, Math.round(w * zoom));
    }

    private void relayout() {
        int w = pageWidth();
        int y = 0;
        for (Page p : pages) {
            int nw = p.natW > 0 ? p.natW : w;
            int nh = p.natH > 0 ? p.natH : (int) (w * 1.6f);
            p.y = y;
            p.dispH = Math.max(1, (int) Math.round((double) nh * w / nw));
            y += p.dispH + gap;
        }
        totalH = y;
        clampScroll();
        clampPan();
    }

    private void clampPan() {
        int maxPan = Math.max(0, pageWidth() - getWidth());
        if (zoom <= 1.001f) panX = 0;
        if (panX > 0) panX = 0;
        if (panX < -maxPan) panX = -maxPan;
    }

    /** 以屏幕上某一点为锚点缩放，锚点下的画面不动 */
    private void setZoom(float nz, float anchorY) {
        if (pages.isEmpty()) {
            zoom = nz;
            relayout();
            invalidate();
            return;
        }
        nz = Math.max(1f, Math.min(4f, nz));
        if (Math.abs(nz - zoom) < 0.01f) return;
        int idx = topIndex();
        Page p = pages.get(Math.max(0, Math.min(pages.size() - 1, idx)));
        float frac = p.dispH > 0 ? (scrollTop + anchorY - p.y) / (float) p.dispH : 0;
        zoom = nz;
        int keep = scrollTop;
        relayout();
        Page q = pages.get(Math.max(0, Math.min(pages.size() - 1, idx)));
        scrollTop = q.y + (int) (frac * q.dispH) - (int) anchorY;
        if (scrollTop < 0) scrollTop = 0;
        clampScroll();
        if (zoom <= 1.001f) panX = 0;
        clampPan();
        invalidate();
        ensureVisible();
    }

    private void toggleZoom() {
        setZoom(zoom > 1.001f ? 1f : 2f, getHeight() / 2f);
    }

    private void clampScroll() {
        int max = Math.max(0, totalH - getHeight());
        if (scrollTop < 0) scrollTop = 0;
        if (scrollTop > max) scrollTop = max;
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        if (src == null || pages.isEmpty()) {
            paint.setColor(Color.WHITE);
            paint.setTextSize(44);
            paint.setTextAlign(Paint.Align.CENTER);
            String t = src == null ? "点右下角「打开」选目录或压缩包" : "正在读取…";
            canvas.drawText(t, getWidth() / 2f, getHeight() / 2f, paint);
            paint.setTextAlign(Paint.Align.LEFT);
            return;
        }
        canvas.drawRect(0, 0, getWidth(), getHeight(), bgPaint);
        int h = getHeight();
        boolean animating = false;
        long now = System.currentTimeMillis();
        for (int i = 0; i < pages.size(); i++) {
            Page p = pages.get(i);
            int top = p.y - scrollTop;
            if (top > h) break;
            if (top + p.dispH < 0) continue;
            dst.set(panX, top, panX + pageWidth(), top + p.dispH);
            if (p.movie != null) {
                // GIF：按页宽等比缩放后交给 Movie 自己逐帧画
                int mw = Math.max(1, p.movie.width());
                float sc = pageWidth() / (float) mw;
                int dur = p.movie.duration();
                if (p.movieStart == 0) p.movieStart = now;
                int t = dur > 0 ? (int) ((now - p.movieStart) % dur) : 0;
                p.movie.setTime(t);
                canvas.save();
                canvas.translate(panX, top);
                canvas.scale(sc, sc);
                p.movie.draw(canvas, 0, 0);
                canvas.restore();
                if (dur > 0) animating = true;
                continue;
            }
            Bitmap b = p.bmp;
            if (b != null && !b.isRecycled()) {
                canvas.drawBitmap(b, null, dst, paint);
            } else {
                paint.setColor(p.failed ? 0xFF442222 : 0xFF202020);
                canvas.drawRect(dst, paint);
                paint.setColor(0xFF808080);
                paint.setTextSize(30);
                canvas.drawText(p.failed ? ("读取失败 " + p.name) : "读取中…", 24, top + p.dispH / 2f, paint);
            }
        }
        ensureVisible();
        if (animating) postInvalidateDelayed(70);
    }

    private void scrollTo(int y) {
        int max = Math.max(0, totalH - getHeight());
        if (y < 0) y = 0;
        if (y > max) y = max;
        if (y != scrollTop) {
            scrollTop = y;
            invalidate();
        }
    }

    private float dist(MotionEvent e) {
        if (e.getPointerCount() < 2) return 0;
        float dx = e.getX(1) - e.getX(0);
        float dy = e.getY(1) - e.getY(0);
        return (float) Math.sqrt(dx * dx + dy * dy);
    }

    @Override
    public boolean onTouchEvent(MotionEvent e) {
        if (vt == null) vt = VelocityTracker.obtain();
        vt.addMovement(e);
        switch (e.getActionMasked()) {
            case MotionEvent.ACTION_DOWN:
                scroller.abortAnimation();
                lastY = e.getY();
                lastX = e.getX();
                downX = e.getX();
                downY = e.getY();
                downT = System.currentTimeMillis();
                moved = false;
                longPressFired = false;
                pinching = false;
                ui.removeCallbacks(longPressTask);
                ui.postDelayed(longPressTask, 480);      // 长按 = 放大/还原
                return true;
            case MotionEvent.ACTION_POINTER_DOWN:
                ui.removeCallbacks(longPressTask);
                if (e.getPointerCount() >= 2) {
                    pinching = true;
                    moved = true;
                    pinchStartDist = dist(e);
                    pinchStartZoom = zoom;
                }
                return true;
            case MotionEvent.ACTION_POINTER_UP:
                pinching = false;
                lastY = e.getY();
                lastX = e.getX();
                return true;
            case MotionEvent.ACTION_MOVE: {
                if (pinching) {
                    float d = dist(e);
                    if (pinchStartDist > 1 && d > 1) setZoom(pinchStartZoom * d / pinchStartDist, e.getY());
                    return true;
                }
                float dy = lastY - e.getY();
                float dx = lastX - e.getX();
                lastY = e.getY();
                lastX = e.getX();
                if (Math.abs(e.getX() - downX) > 20 || Math.abs(e.getY() - downY) > 20) {
                    moved = true;
                    ui.removeCallbacks(longPressTask);
                }
                if (zoom > 1.001f && Math.abs(dx) > 0) {
                    panX -= (int) dx;
                    clampPan();
                }
                scrollTo(scrollTop + (int) dy);
                return true;
            }
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_CANCEL: {
                ui.removeCallbacks(longPressTask);
                pinching = false;
                if (longPressFired) {                   // 长按已经处理过，别再当单击
                    longPressFired = false;
                    if (vt != null) { vt.recycle(); vt = null; }
                    return true;
                }
                vt.computeCurrentVelocity(1000, 6000);
                int vy = (int) vt.getYVelocity();
                vt.recycle();
                vt = null;
                if (Math.abs(vy) > 200) {
                    scroller.fling(0, scrollTop, 0, -vy, 0, 0, 0, Math.max(0, totalH - getHeight()));
                    postInvalidateOnAnimation();
                } else if (e.getActionMasked() == MotionEvent.ACTION_UP && !moved
                        && System.currentTimeMillis() - downT < 420 && tapCb != null) {
                    // 手指没挪、按得快 → 当成单击
                    tapCb.onTap();
                }
                return true;
            }
        }
        return super.onTouchEvent(e);
    }

    @Override
    public void computeScroll() {
        if (scroller.computeScrollOffset()) {
            int y = scroller.getCurrY();
            if (y != scrollTop) { scrollTop = y; invalidate(); }
            postInvalidateOnAnimation();
        }
    }

    public int getScrollTop() { return scrollTop; }
}
