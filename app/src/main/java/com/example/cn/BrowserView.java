package com.example.cn;

import android.annotation.SuppressLint;
import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.RectF;
import android.util.AttributeSet;
import android.view.GestureDetector;
import android.view.MotionEvent;
import android.view.View;
import android.widget.OverScroller;

/**
 * Displays the engine's software-rasterized viewport Bitmap and translates touch gestures into
 * CSS-pixel scroll / tap / long-press callbacks dispatched on the engine worker thread.
 */
public final class BrowserView extends View {
    public interface Listener {
        void onViewportSizeChanged(int viewWidthPx, int viewHeightPx);

        void onScrollRequested(double cssScrollY);

        void onTapRequested(float cssX, float cssY);

        void onLinkLongPressed(float cssX, float cssY);
    }

    private final Paint bitmapPaint = new Paint(Paint.FILTER_BITMAP_FLAG);
    private final Rect srcRect = new Rect();
    private final RectF dstRect = new RectF();
    private final GestureDetector gestureDetector;
    private final OverScroller scroller;

    private Bitmap frame;
    private Listener listener;
    private int cssWidth = 390;
    private int cssHeight = 800;
    private double scrollYCss;
    private double maxScrollYCss;
    private float drawScale = 1.0f;
    private boolean dragging;

    public BrowserView(Context context) {
        this(context, null);
    }

    public BrowserView(Context context, AttributeSet attrs) {
        super(context, attrs);
        setBackgroundColor(Color.WHITE);
        setFocusable(true);
        scroller = new OverScroller(context);
        gestureDetector =
                new GestureDetector(
                        context,
                        new GestureDetector.SimpleOnGestureListener() {
                            @Override
                            public boolean onDown(MotionEvent e) {
                                scroller.forceFinished(true);
                                dragging = true;
                                return true;
                            }

                            @Override
                            public boolean onScroll(
                                    MotionEvent e1, MotionEvent e2, float distanceX, float distanceY) {
                                if (!dragging || drawScale <= 0f) return false;
                                requestScroll(scrollYCss + distanceY / drawScale);
                                return true;
                            }

                            @Override
                            public boolean onSingleTapUp(MotionEvent e) {
                                dragging = false;
                                if (listener != null && drawScale > 0f) {
                                    listener.onTapRequested(e.getX() / drawScale, e.getY() / drawScale);
                                }
                                return true;
                            }

                            @Override
                            public void onLongPress(MotionEvent e) {
                                dragging = false;
                                if (listener != null && drawScale > 0f) {
                                    listener.onLinkLongPressed(e.getX() / drawScale, e.getY() / drawScale);
                                }
                            }

                            @Override
                            public boolean onFling(
                                    MotionEvent e1, MotionEvent e2, float velocityX, float velocityY) {
                                dragging = false;
                                if (drawScale <= 0f || maxScrollYCss <= 0.0) return false;
                                final int maxPx = (int) Math.round(maxScrollYCss * drawScale);
                                scroller.fling(
                                        0,
                                        (int) Math.round(scrollYCss * drawScale),
                                        0,
                                        (int) -velocityY,
                                        0,
                                        0,
                                        0,
                                        maxPx);
                                postInvalidateOnAnimation();
                                return true;
                            }
                        });
    }

    public void setListener(Listener listener) {
        this.listener = listener;
    }

    /** Updates viewport CSS geometry. Returns true if the backing Bitmap must be reallocated. */
    public boolean setCssViewport(int widthCss, int heightCss) {
        if (widthCss <= 0 || heightCss <= 0) return false;
        boolean changed = widthCss != cssWidth || heightCss != cssHeight;
        cssWidth = widthCss;
        cssHeight = heightCss;
        drawScale = getWidth() > 0 ? getWidth() / (float) cssWidth : 1.0f;
        if (changed) frame = null;
        return changed;
    }

    public int getCssWidth() {
        return cssWidth;
    }

    public int getCssHeight() {
        return cssHeight;
    }

    public Bitmap getFrame() {
        return frame;
    }

    public void setFrame(Bitmap bitmap) {
        this.frame = bitmap;
    }

    public void setScrollState(double scrollY, double maxScrollY) {
        this.scrollYCss = scrollY;
        this.maxScrollYCss = Math.max(0.0, maxScrollY);
    }

    public void stopFling() {
        scroller.forceFinished(true);
        dragging = false;
    }

    private void requestScroll(double cssY) {
        double clamped = Math.max(0.0, Math.min(cssY, maxScrollYCss));
        scrollYCss = clamped;
        if (listener != null) listener.onScrollRequested(clamped);
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        drawScale = w > 0 ? w / (float) cssWidth : 1.0f;
        if (w > 0 && h > 0 && listener != null) listener.onViewportSizeChanged(w, h);
    }

    @SuppressLint("ClickableViewAccessibility")
    @Override
    public boolean onTouchEvent(MotionEvent event) {
        if (event.getActionMasked() == MotionEvent.ACTION_UP
                || event.getActionMasked() == MotionEvent.ACTION_CANCEL) {
            dragging = false;
        }
        boolean handled = gestureDetector.onTouchEvent(event);
        return handled || super.onTouchEvent(event);
    }

    @Override
    public void computeScroll() {
        super.computeScroll();
        if (scroller.computeScrollOffset()) {
            if (drawScale > 0f) requestScroll(scroller.getCurrY() / drawScale);
            postInvalidateOnAnimation();
        }
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        Bitmap bmp = frame;
        if (bmp == null || bmp.isRecycled() || getWidth() <= 0 || getHeight() <= 0) return;
        float scale = getWidth() / (float) bmp.getWidth();
        drawScale = scale;
        int visibleRows = Math.min(bmp.getHeight(), (int) Math.ceil(getHeight() / scale));
        srcRect.set(0, 0, bmp.getWidth(), visibleRows);
        dstRect.set(0f, 0f, getWidth(), visibleRows * scale);
        canvas.drawBitmap(bmp, srcRect, dstRect, bitmapPaint);
    }
}
