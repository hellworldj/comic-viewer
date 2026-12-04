package com.doubao.comic;

/** unrar（RARDLL）的 JNI 桥：列图片条目 + 按 header 序号取原始字节 */
final class RarNative {
    static boolean available = false;

    static {
        try {
            System.loadLibrary("comicrar");
            available = true;
        } catch (Throwable t) {
            available = false;
        }
    }

    static native long open(String path);

    static native boolean ok(long h);

    static native String error(long h);

    static native String[] names(long h);

    static native int[] headerIdx(long h);

    static native byte[] extract(long h, int hidx, long maxBytes);

    static native void close(long h);

    private RarNative() { }
}
