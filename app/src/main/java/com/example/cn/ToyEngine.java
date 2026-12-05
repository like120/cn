package com.example.cn;

import android.graphics.Bitmap;

/**
 * JNI bridge to the zero-dependency C++20 Toy Browser engine (libtoybrowser.so).
 *
 * Threading contract: every instance method taking a {@code handle} MUST be invoked from the
 * same serialized worker thread (MainActivity's engine HandlerThread).
 */
public final class ToyEngine {
    private ToyEngine() {}

    static {
        System.loadLibrary("toybrowser");
    }

    public static native long nativeCreate(
            int viewportWidth,
            int viewportHeight,
            String userAgent,
            String acceptLanguage,
            boolean enableJs);

    public static native void nativeDestroy(long handle);

    public static native boolean nativeNavigate(long handle, String url);

    public static native boolean nativeLoadHtml(long handle, String html, String baseUrl);

    public static native void nativeResize(long handle, int width, int height);

    /**
     * Renders the retained viewport frame into {@code target} (must be ARGB_8888).
     *
     * @return 0 on success, 1 if {@code target} dimensions do not match the viewport, -1 on error.
     */
    public static native int nativeRender(long handle, Bitmap target);

    public static native int nativeGetFrameWidth(long handle);

    public static native int nativeGetFrameHeight(long handle);

    public static native double nativeScrollTo(long handle, double y);

    public static native boolean nativeClick(long handle, double x, double y);

    public static native String nativeLinkAt(long handle, double x, double y);

    public static native boolean nativeBack(long handle);

    public static native boolean nativeForward(long handle);

    public static native boolean nativeReload(long handle);

    /**
     * Returns {url, title, canBack("1"/"0"), canForward("1"/"0"), scrollY, maxScrollY, statsLine}.
     */
    public static native String[] nativeGetState(long handle);

    public static native String nativeGetLogs(long handle);

    public static native void nativeClearLogs(long handle);

    public static native String nativeSavePng(long handle, String path, boolean fullPage);

    public static native String nativeEval(long handle, String source);

    public static native int nativeFontCount();

    public static native String nativeTlsBackend();
}
