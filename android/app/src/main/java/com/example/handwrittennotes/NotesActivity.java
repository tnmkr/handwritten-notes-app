package com.example.handwrittennotes;

import android.content.Context;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.os.Build;
import android.os.Bundle;
import android.util.Log;
import android.view.Display;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceControl;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewGroup;
import android.widget.FrameLayout;

import org.libsdl.app.SDLActivity;

/**
 * Launcher activity. SDLActivity does the native work: it loads libSDL3.so and
 * libmain.so and calls our C++ main() (renamed SDL_main) on a dedicated thread.
 * Android-specific customizations live here.
 */
public class NotesActivity extends SDLActivity {
    private static final String TAG = "NotesActivity";

    /**
     * Transparent overlay for the native C++ front-buffered wet-ink pad. Only
     * exists on API 34+ (ASurfaceControl_fromJava); all drawing, EGL and input
     * routing live in src/platform/android_wet_pad.cpp.
     */
    private WetPadView mWetPadView;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if (Build.VERSION.SDK_INT < 34) return;
        ViewGroup content = findViewById(android.R.id.content);
        if (content == null) return;
        mWetPadView = new WetPadView(this);
        content.addView(mWetPadView, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));
    }

    /**
     * Thin shell for the C++ wet-ink pad: a non-interactive translucent
     * SurfaceView placed above SDL's surface, forwarding its Surface and
     * SurfaceControl. Touch/hover events fall through to SDL's surface.
     */
    private static final class WetPadView extends SurfaceView
            implements SurfaceHolder.Callback {
        WetPadView(Context context) {
            super(context);
            setZOrderMediaOverlay(true);
            setClickable(false);
            setFocusable(false);
            setFocusableInTouchMode(false);
            setBackgroundColor(Color.TRANSPARENT);
            getHolder().setFormat(PixelFormat.TRANSLUCENT);
            getHolder().addCallback(this);
        }

        @Override
        public boolean onTouchEvent(MotionEvent event) {
            return false;
        }

        @Override
        public boolean onHoverEvent(MotionEvent event) {
            return false;
        }

        @Override
        public void surfaceCreated(SurfaceHolder holder) {
            pushSurface(holder);
        }

        @Override
        public void surfaceChanged(SurfaceHolder holder, int format,
                                   int width, int height) {
            pushSurface(holder);
        }

        @Override
        public void surfaceDestroyed(SurfaceHolder holder) {
            nativeWetPadSurface(null, null, 0, 0);
        }

        private void pushSurface(SurfaceHolder holder) {
            if (Build.VERSION.SDK_INT < 34) return;
            SurfaceControl control = null;
            try {
                control = getSurfaceControl();
            } catch (RuntimeException e) {
                Log.w(TAG, "wet pad getSurfaceControl failed", e);
            }
            nativeWetPadSurface(holder.getSurface(), control, getWidth(),
                    getHeight());
        }
    }

    /** Implemented in src/platform/android_wet_pad.cpp. */
    private static native void nativeWetPadSurface(
            Surface surface, SurfaceControl control, int width, int height);

    /**
     * Forwards command-line arguments from the launching intent to native
     * main(), e.g.
     *   adb shell am start -n com.example.handwrittennotes/.NotesActivity \
     *       --es app_args "--perf-log --swap-interval 0"
     */
    @Override
    protected String[] getArguments() {
        Intent intent = getIntent();
        String args = intent != null ? intent.getStringExtra("app_args") : null;
        if (args == null) return new String[0];
        args = args.trim();
        if (args.isEmpty()) return new String[0];
        return args.split("\\s+");
    }

    @Override
    protected void onResume() {
        super.onResume();
        requestHighestRefreshRate();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) requestHighestRefreshRate();
    }

    /**
     * Asks the system to drive this surface at the panel's highest refresh rate
     * so pen input is presented at 90/120 Hz instead of the default 60 Hz.
     * Uses Surface.setFrameRate() (API 30+); older devices keep the default.
     * Safe to call repeatedly: the framework coalesces identical requests.
     */
    private void requestHighestRefreshRate() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) return;
        Surface surface = SDLActivity.getNativeSurface();
        if (surface == null || !surface.isValid()) return;
        Display display = getDisplay();
        if (display == null) return;

        String supported = "";
        float bestRate = 0.0f;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            float[] rates = display.getSupportedRefreshRates();
            if (rates != null) {
                for (float rate : rates) {
                    bestRate = Math.max(bestRate, rate);
                    supported += rate + " ";
                }
            }
        }
        if (bestRate <= 0.0f) {
            for (Display.Mode mode : display.getSupportedModes()) {
                bestRate = Math.max(bestRate, mode.getRefreshRate());
                for (float alt : mode.getAlternativeRefreshRates()) {
                    bestRate = Math.max(bestRate, alt);
                }
                supported += mode.getRefreshRate() + " ";
            }
        }
        if (bestRate <= 0.0f) return;

        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                surface.setFrameRate(bestRate,
                        Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE,
                        Surface.CHANGE_FRAME_RATE_ONLY_IF_SEAMLESS);
            } else {
                surface.setFrameRate(bestRate,
                        Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE);
            }
            Log.i(TAG, "Requested display frame rate " + bestRate
                    + " Hz (supported: " + supported.trim() + ")");
        } catch (RuntimeException e) {
            Log.w(TAG, "setFrameRate(" + bestRate + ") failed", e);
        }
    }
}
