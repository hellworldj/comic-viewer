package com.doubao.comic;

import android.graphics.Bitmap;
import android.graphics.Matrix;

/**
 * JPEG 的 EXIF Orientation 修正。
 * 手机拍的 / 扫描的漫画页常常带旋转标记，Android 的 BitmapFactory 不认这个标签，
 * 不修就会出现竖页被横过来。这里只解析 JPEG 的 APP1(Exif) 里 0x0112 那一个标签。
 */
final class ExifX {
    private ExifX() { }

    static int orientation(byte[] b) {
        try {
            if (b == null || b.length < 4) return 1;
            if ((b[0] & 0xFF) != 0xFF || (b[1] & 0xFF) != 0xD8) return 1;   // 不是 JPEG
            int i = 2;
            while (i + 4 < b.length) {
                if ((b[i] & 0xFF) != 0xFF) { i++; continue; }
                int marker = b[i + 1] & 0xFF;
                if (marker == 0xD8 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) { i += 2; continue; }
                if (marker == 0xDA || marker == 0xD9) break;                    // 到图像数据了
                int len = ((b[i + 2] & 0xFF) << 8) | (b[i + 3] & 0xFF);
                if (len < 2) break;
                if (marker == 0xE1 && i + 10 < b.length) {
                    // "Exif\0\0"
                    if ((b[i + 4] & 0xFF) == 'E' && (b[i + 5] & 0xFF) == 'x' && (b[i + 6] & 0xFF) == 'i'
                            && (b[i + 7] & 0xFF) == 'f') {
                        int t = i + 10;
                        boolean le = (b[t] & 0xFF) == 'I' && (b[t + 1] & 0xFF) == 'I';
                        int ifd = t + (((b[t + 4] & 0xFF) << 8) | (b[t + 5] & 0xFF));
                        if (le) ifd = t + ((b[t + 4] & 0xFF) | ((b[t + 5] & 0xFF) << 8));
                        if (ifd + 2 > b.length) return 1;
                        int n = le ? ((b[ifd] & 0xFF) | ((b[ifd + 1] & 0xFF) << 8))
                                : (((b[ifd] & 0xFF) << 8) | (b[ifd + 1] & 0xFF));
                        for (int k = 0; k < n; k++) {
                            int e = ifd + 2 + k * 12;
                            if (e + 12 > b.length) break;
                            int tag = le ? ((b[e] & 0xFF) | ((b[e + 1] & 0xFF) << 8))
                                    : (((b[e] & 0xFF) << 8) | (b[e + 1] & 0xFF));
                            if (tag == 0x0112) {
                                int v = le ? ((b[e + 8] & 0xFF) | ((b[e + 9] & 0xFF) << 8))
                                        : (((b[e + 8] & 0xFF) << 8) | (b[e + 9] & 0xFF));
                                if (v >= 1 && v <= 8) return v;
                                return 1;
                            }
                        }
                    }
                }
                i += 2 + len;
            }
        } catch (Throwable ignored) { }
        return 1;
    }

    static Bitmap apply(Bitmap bm, byte[] jpeg) {
        if (bm == null) return null;
        int o = orientation(jpeg);
        if (o == 1) return bm;
        try {
            Matrix m = new Matrix();
            switch (o) {
                case 2: m.postScale(-1, 1); break;          // 水平镜像
                case 3: m.postRotate(180); break;
                case 4: m.postScale(1, -1); break;          // 垂直镜像
                case 5: m.postRotate(90); m.postScale(-1, 1); break;
                case 6: m.postRotate(90); break;
                case 7: m.postRotate(270); m.postScale(-1, 1); break;
                case 8: m.postRotate(270); break;
                default: return bm;
            }
            Bitmap out = Bitmap.createBitmap(bm, 0, 0, bm.getWidth(), bm.getHeight(), m, true);
            if (out != bm && !bm.isRecycled()) bm.recycle();
            return out;
        } catch (Throwable t) {
            return bm;
        }
    }
}
