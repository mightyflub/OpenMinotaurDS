package org.minotaurport.collection;

import android.app.Activity;
import android.app.Presentation;
import android.content.Context;
import android.hardware.display.DisplayManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.Display;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;

/**
 * Shows a full-screen surface on a second built-in display (such as the AYN
 * Thor's lower screen). Native code draws into it with the game's own GL
 * context; touches on it are queued for the game. With no second display,
 * nothing is created and the app behaves exactly as before.
 */
final class SecondScreen implements DisplayManager.DisplayListener {
    private static final String TAG = "MinotaurSecondScreen";

    private final Activity activity;
    private final DisplayManager displays;
    private LowerPresentation presentation;
    private boolean started;

    SecondScreen(Activity activity) {
        this.activity = activity;
        displays = (DisplayManager) activity.getSystemService(Context.DISPLAY_SERVICE);
    }

    void start() {
        if (started || displays == null) return;
        started = true;
        displays.registerDisplayListener(this, new Handler(Looper.getMainLooper()));
        refresh();
    }

    void stop() {
        if (!started) return;
        started = false;
        displays.unregisterDisplayListener(this);
        dismiss();
    }

    @Override public void onDisplayAdded(int displayId) { refresh(); }
    @Override public void onDisplayRemoved(int displayId) { refresh(); }
    @Override public void onDisplayChanged(int displayId) { refresh(); }

    @SuppressWarnings("deprecation")
    private int ownDisplayId() {
        Display own = Build.VERSION.SDK_INT >= 30 ? activity.getDisplay()
                                                   : activity.getWindowManager().getDefaultDisplay();
        return own != null ? own.getDisplayId() : Display.DEFAULT_DISPLAY;
    }

    /** The first presentation display that is not the one the game window is on. */
    private Display pickDisplay() {
        int own = ownDisplayId();
        for (Display display : displays.getDisplays(DisplayManager.DISPLAY_CATEGORY_PRESENTATION)) {
            if (display.getDisplayId() != own && display.getState() != Display.STATE_OFF) return display;
        }
        // If the game was moved to the second screen, use the built-in one instead.
        if (own != Display.DEFAULT_DISPLAY) {
            Display main = displays.getDisplay(Display.DEFAULT_DISPLAY);
            if (main != null && main.getState() != Display.STATE_OFF) return main;
        }
        return null;
    }

    private void refresh() {
        if (!started || activity.isFinishing()) return;
        Display target = pickDisplay();
        if (presentation != null && target != null
                && presentation.getDisplay().getDisplayId() == target.getDisplayId()) return;
        dismiss();
        if (target == null) return;
        LowerPresentation created = new LowerPresentation(activity, target);
        try {
            created.show();
            presentation = created;
            Log.i(TAG, "Using display " + target.getDisplayId() + " (" + target.getName() + ")");
        } catch (WindowManager.InvalidDisplayException e) {
            Log.w(TAG, "Second display unavailable", e);
        }
    }

    private void dismiss() {
        if (presentation != null) {
            presentation.dismiss();
            presentation = null;
        }
    }

    private static final class LowerPresentation extends Presentation implements SurfaceHolder.Callback {
        LowerPresentation(Context context, Display display) {
            super(context, display);
        }

        @Override
        protected void onCreate(Bundle savedInstanceState) {
            super.onCreate(savedInstanceState);
            Window window = getWindow();
            // Touching this screen must not take key focus from the game, or
            // the built-in controls would stop reaching it.
            window.addFlags(WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                | WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON
                | WindowManager.LayoutParams.FLAG_FULLSCREEN);
            SurfaceView view = new SurfaceView(getContext());
            view.getHolder().addCallback(this);
            view.setOnTouchListener(LowerPresentation::forwardTouch);
            setContentView(view);
            hideBars(window);
        }

        @SuppressWarnings("deprecation")
        private static void hideBars(Window window) {
            if (Build.VERSION.SDK_INT >= 30) {
                window.setDecorFitsSystemWindows(false);
                WindowInsetsController controller = window.getInsetsController();
                if (controller != null) {
                    controller.setSystemBarsBehavior(
                        WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
                    controller.hide(WindowInsets.Type.systemBars());
                }
            } else {
                window.getDecorView().setSystemUiVisibility(
                    View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                    | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
            }
        }

        private static boolean forwardTouch(View view, MotionEvent event) {
            int w = Math.max(1, view.getWidth()), h = Math.max(1, view.getHeight());
            int action = event.getActionMasked();
            switch (action) {
            case MotionEvent.ACTION_DOWN:
            case MotionEvent.ACTION_POINTER_DOWN:
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_POINTER_UP: {
                int i = event.getActionIndex();
                boolean down = action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN;
                nativeTouch(down ? 0 : 2, event.getPointerId(i), event.getX(i) / w, event.getY(i) / h);
                break;
            }
            case MotionEvent.ACTION_MOVE:
                for (int i = 0; i < event.getPointerCount(); i++)
                    nativeTouch(1, event.getPointerId(i), event.getX(i) / w, event.getY(i) / h);
                break;
            case MotionEvent.ACTION_CANCEL:
                for (int i = 0; i < event.getPointerCount(); i++)
                    nativeTouch(2, event.getPointerId(i), event.getX(i) / w, event.getY(i) / h);
                break;
            default:
                break;
            }
            return true;
        }

        @Override public void surfaceCreated(SurfaceHolder holder) {}

        @Override
        public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
            nativeSurfaceChanged(holder.getSurface(), width, height);
        }

        @Override
        public void surfaceDestroyed(SurfaceHolder holder) {
            nativeSurfaceDestroyed();
        }
    }

    // Implemented in platform/second_screen.cpp (libmain.so).
    private static native void nativeSurfaceChanged(Surface surface, int width, int height);
    private static native void nativeSurfaceDestroyed();
    /** phase: 0 down, 1 move, 2 up; x and y are 0..1 across the second screen. */
    private static native void nativeTouch(int phase, int pointerId, float x, float y);
}
