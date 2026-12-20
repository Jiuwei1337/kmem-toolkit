package com.kmem.toolkit;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.ServiceInfo;
import android.content.res.Configuration;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.graphics.Rect;
import android.graphics.SurfaceTexture;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.IBinder;
import android.os.Looper;
import android.text.InputType;
import android.util.DisplayMetrics;
import android.util.Log;
import android.util.TypedValue;
import android.view.ContextThemeWrapper;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.TextureView;
import android.view.View;
import android.view.WindowManager;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputMethodManager;
import android.widget.Button;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.Toast;

import java.util.concurrent.CountDownLatch;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;

public class OverlayService extends Service implements TextureView.SurfaceTextureListener {
    private static final String TAG = "KMemOverlay";
    private static final String CHANNEL_ID = "kmem_toolkit_overlay";
    private static final int NOTIF_ID = 2001;
    private static final String PREF_NAME = "kmem_pkg_prefs";

    static {
        System.loadLibrary("kmem_imgui");
    }

    public static volatile boolean sRunning = false;
    public static volatile boolean sSurfaceReady = false;
    public static volatile String sLastError = "";

    private WindowManager wm;
    private WindowManager.LayoutParams lp;
    private FrameLayout rootContainer;
    private TextureView textureView;
    private Surface renderSurface;
    private SurfaceTexture activeSurfaceTexture;

    // Independent hold-to-boost floating mini button
    private TextView boostView;
    private WindowManager.LayoutParams boostLp;
    private boolean boostWinOpen = false;
    private float boostDownRx, boostDownRy;
    private int boostStartX, boostStartY;
    private boolean boostDragging = false;
    private boolean boostTouchHeld = false;

    // Pure overlay input dialog (avoids launching an Activity or pulling KMem task to foreground)
    private FrameLayout inputOverlayRoot;
    private EditText inputEditText;

    private HandlerThread glThread;
    private Handler glHandler;
    private Handler mainHandler;
    private ExecutorService workExec;
    private RootBridge root;

    private float density;
    private int screenW;
    private int screenH;
    private int savedPanelW;
    private int savedPanelH;
    private boolean collapsed = false;
    private volatile boolean shuttingDown = false;

    private int cachedUid = 0;
    private int cachedPid = 0;
    private volatile int liveRefreshMode = 0;
    private String cachedPkg = "";
    private int lastActiveScale = 2000;
    private int boostScaleMilli = 5000;
    private boolean boostActive = false;
    private int pausedUid = 0;
    private boolean processPaused = false;
    private long prevGettime = 0, prevSleep = 0, prevVdso = 0, prevCntvct = 0;
    private long prevTsMs = 0;
    private String lastMsg = "就緒";

    private float downRawX, downRawY;
    private int startLpX, startLpY;
    private int startLpW, startLpH;
    private boolean draggingWindow = false;
    private boolean resizingWindow = false;
    private boolean touchStarted = false;

    private final Runnable telemetryTask = new Runnable() {
        @Override
        public void run() {
            if (shuttingDown) return;
            refreshStatusAsync();
            if (!collapsed) {
                mainHandler.postDelayed(this, 650);
            }
        }
    };

    public static void deliverInputResult(Context ctx, String reqId, String value) {
        Intent i = new Intent(ctx, OverlayService.class)
                .setAction("INPUT_RESULT")
                .putExtra("reqId", reqId != null ? reqId : "")
                .putExtra("value", value != null ? value : "");
        try {
            ctx.startService(i);
        } catch (Throwable t) {
            Log.e(TAG, "deliverInputResult failed", t);
        }
    }

    public static void deliverInputClosed(Context ctx) {
        Intent i = new Intent(ctx, OverlayService.class).setAction("INPUT_CLOSED");
        try {
            ctx.startService(i);
        } catch (Throwable ignored) {}
    }

    private void startForegroundCompat() {
        NotificationManager nm = (NotificationManager) getSystemService(NOTIFICATION_SERVICE);
        if (nm != null && Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            NotificationChannel ch = new NotificationChannel(
                    CHANNEL_ID, "KMem Toolkit 懸浮窗", NotificationManager.IMPORTANCE_LOW);
            ch.setSound(null, null);
            ch.enableVibration(false);
            nm.createNotificationChannel(ch);
        }
        Notification.Builder nb = (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O)
                ? new Notification.Builder(this, CHANNEL_ID)
                : new Notification.Builder(this);
        Notification notif = nb
                .setContentTitle("KMem Toolkit 運行中")
                .setContentText("在「檢視」點徹底退出，或劃掉後臺即可自動卸載內核並關閉")
                .setSmallIcon(android.R.drawable.ic_media_play)
                .setOngoing(true)
                .build();
        if (Build.VERSION.SDK_INT >= 34) {
            startForeground(NOTIF_ID, notif, ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE);
        } else {
            startForeground(NOTIF_ID, notif);
        }
    }

    @Override
    public void onCreate() {
        super.onCreate();
        sRunning = true;
        sSurfaceReady = false;
        sLastError = "";
        startForegroundCompat();

        wm = (WindowManager) getSystemService(WINDOW_SERVICE);
        updateScreenMetrics();

        mainHandler = new Handler(Looper.getMainLooper());
        glThread = new HandlerThread("KMemImGuiGL");
        glThread.start();
        glHandler = new Handler(glThread.getLooper());
        workExec = Executors.newSingleThreadExecutor();
        root = new RootBridge();

        rootContainer = new FrameLayout(this);
        textureView = new TextureView(this);
        textureView.setOpaque(false);
        textureView.setSurfaceTextureListener(this);
        textureView.setOnTouchListener((v, ev) -> handleTouch(ev));
        rootContainer.addView(textureView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));

        savedPanelW = defaultPanelWidth();
        savedPanelH = defaultPanelHeight();
        lp = new WindowManager.LayoutParams(
                savedPanelW, savedPanelH,
                WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL
                        | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN
                        | WindowManager.LayoutParams.FLAG_HARDWARE_ACCELERATED,
                PixelFormat.TRANSLUCENT);
        lp.gravity = Gravity.TOP | Gravity.START;
        lp.x = Math.max(12, (screenW - savedPanelW) / 2);
        lp.y = Math.max(72, screenH / 8);
        lp.setTitle("KMemToolkitOverlay");

        try {
            wm.addView(rootContainer, lp);
        } catch (Throwable t) {
            sLastError = t.getClass().getSimpleName() + ": " + t.getMessage();
            sRunning = false;
            Log.e(TAG, "wm.addView failed", t);
            Toast.makeText(this, "建立懸浮窗失敗：" + t.getMessage(), Toast.LENGTH_LONG).show();
            stopSelf();
            return;
        }

        // Auto-load kmem_drv.ko & uid_speed.ko silently on overlay open
        workExec.execute(() -> {
            if (shuttingDown) return;
            root.loadDrv();
            root.loadLkm();
            refreshStatusAsync();
        });
    }

    private void setOverlayVisibility(boolean visible) {
        int vis = visible ? View.VISIBLE : View.INVISIBLE;
        if (rootContainer != null) rootContainer.setVisibility(vis);
        if (boostView != null && boostWinOpen) boostView.setVisibility(vis);
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        if (intent != null) {
            String act = intent.getAction();
            if ("SHOW".equals(act)) {
                setOverlayVisibility(true);
                if (collapsed && rootContainer != null) {
                    setCollapsed(false);
                } else {
                    glHandler.post(() -> {
                        if (!shuttingDown && renderSurface != null) nativeRender();
                    });
                }
            } else if ("INPUT_RESULT".equals(act)) {
                setOverlayVisibility(true);
                final String reqId = intent.getStringExtra("reqId");
                final String val = intent.getStringExtra("value");
                handleInputResult(reqId, val);
            } else if ("INPUT_CLOSED".equals(act)) {
                setOverlayVisibility(true);
            }
        }
        return START_NOT_STICKY;
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    private void updateScreenMetrics() {
        DisplayMetrics dm = getResources().getDisplayMetrics();
        density = dm.density;
        if (wm != null && Build.VERSION.SDK_INT >= 30) {
            Rect b = wm.getCurrentWindowMetrics().getBounds();
            if (b.width() > 0 && b.height() > 0) {
                screenW = b.width();
                screenH = b.height();
                return;
            }
        }
        screenW = dm.widthPixels;
        screenH = dm.heightPixels;
    }

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        updateScreenMetrics();
        if (lp != null && rootContainer != null) {
            if (collapsed) {
                applyWindowSize(barWidth(), barHeight());
            } else {
                int clampedW = Math.min(Math.max(minPanelWidth(), savedPanelW), Math.max(minPanelWidth(), screenW - 12));
                int clampedH = Math.min(Math.max(minPanelHeight(), savedPanelH), Math.max(minPanelHeight(), screenH - 40));
                applyWindowSize(clampedW, clampedH);
                final int fw = lp.width, fh = lp.height;
                glHandler.post(() -> {
                    if (!shuttingDown) {
                        nativeResize(fw, fh);
                        nativeRender();
                    }
                });
            }
        }
        if (boostView != null && boostLp != null && boostWinOpen) {
            boostLp.x = Math.max(0, Math.min(screenW - boostLp.width, boostLp.x));
            boostLp.y = Math.max(0, Math.min(screenH - boostLp.height, boostLp.y));
            wm.updateViewLayout(boostView, boostLp);
        }
    }

    private int barWidth() {
        return Math.max(minPanelWidth(), savedPanelW);
    }

    private int barHeight() {
        return Math.round(24 * density);
    }

    private int defaultPanelWidth() {
        return Math.min(screenW - 16, Math.round(380 * density));
    }

    private int defaultPanelHeight() {
        return Math.min(screenH - 80, Math.round(580 * density));
    }

    private int minPanelWidth() {
        return Math.round(280 * density);
    }

    private int minPanelHeight() {
        return Math.round(320 * density);
    }

    private void applyWindowSize(int w, int h) {
        updateScreenMetrics();
        int clampedW = Math.max(120, Math.min(screenW - 8, w));
        int clampedH = Math.max(48, Math.min(screenH - 8, h));
        lp.width = clampedW;
        lp.height = clampedH;
        lp.x = Math.max(0, Math.min(screenW - lp.width, lp.x));
        lp.y = Math.max(0, Math.min(screenH - lp.height, lp.y));
        if (rootContainer != null) wm.updateViewLayout(rootContainer, lp);
        if (activeSurfaceTexture != null) activeSurfaceTexture.setDefaultBufferSize(clampedW, clampedH);
    }

    private boolean handleTouch(MotionEvent ev) {
        if (shuttingDown) return true;
        updateScreenMetrics();
        int act = ev.getActionMasked();
        float x = ev.getX();
        float y = ev.getY();
        float rx = ev.getRawX();
        float ry = ev.getRawY();
        float slop = 10f * density;

        if (collapsed) {
            if (act == MotionEvent.ACTION_DOWN) {
                downRawX = rx;
                downRawY = ry;
                startLpX = lp.x;
                startLpY = lp.y;
                draggingWindow = false;
                resizingWindow = false;
            } else if (act == MotionEvent.ACTION_MOVE) {
                float dx = rx - downRawX;
                float dy = ry - downRawY;
                if (draggingWindow || Math.abs(dx) + Math.abs(dy) > slop) {
                    draggingWindow = true;
                    lp.x = Math.max(0, Math.min(screenW - lp.width, Math.round(startLpX + dx)));
                    lp.y = Math.max(0, Math.min(screenH - lp.height, Math.round(startLpY + dy)));
                    if (rootContainer != null) wm.updateViewLayout(rootContainer, lp);
                }
            } else if (act == MotionEvent.ACTION_UP) {
                if (!draggingWindow) {
                    setCollapsed(false);
                }
            }
            return true;
        }

        float headerH = 24f * density;
        float dragZoneMaxX = lp.width;
        float resizeZone = 42f * density;
        if (act == MotionEvent.ACTION_DOWN) {
            downRawX = rx;
            downRawY = ry;
            startLpX = lp.x;
            startLpY = lp.y;
            startLpW = lp.width;
            startLpH = lp.height;
            draggingWindow = false;
            resizingWindow = (x >= lp.width - resizeZone && y >= lp.height - resizeZone);
            if (resizingWindow) {
                touchStarted = false;
                return true;
            }
            touchStarted = (y < headerH && x < dragZoneMaxX);
            if (!touchStarted) {
                forwardTouch(0, x, y);
            }
        } else if (act == MotionEvent.ACTION_MOVE) {
            if (resizingWindow) {
                float dx = rx - downRawX;
                float dy = ry - downRawY;
                int maxW = Math.max(minPanelWidth(), screenW - lp.x - 8);
                int maxH = Math.max(minPanelHeight(), screenH - lp.y - 8);
                int newW = Math.max(minPanelWidth(), Math.min(maxW, Math.round(startLpW + dx)));
                int newH = Math.max(minPanelHeight(), Math.min(maxH, Math.round(startLpH + dy)));
                if (Math.abs(newW - lp.width) >= 4 || Math.abs(newH - lp.height) >= 4) {
                    savedPanelW = newW;
                    savedPanelH = newH;
                    applyWindowSize(newW, newH);
                    final int fw = lp.width, fh = lp.height;
                    glHandler.post(() -> {
                        if (!shuttingDown) {
                            nativeResize(fw, fh);
                            nativeRender();
                        }
                    });
                }
                return true;
            }
            if (touchStarted) {
                float dx = rx - downRawX;
                float dy = ry - downRawY;
                if (draggingWindow || Math.abs(dx) + Math.abs(dy) > slop) {
                    draggingWindow = true;
                    lp.x = Math.max(0, Math.min(screenW - lp.width, Math.round(startLpX + dx)));
                    lp.y = Math.max(0, Math.min(screenH - lp.height, Math.round(startLpY + dy)));
                    if (rootContainer != null) wm.updateViewLayout(rootContainer, lp);
                }
            } else {
                forwardTouch(2, x, y);
            }
        } else if (act == MotionEvent.ACTION_UP || act == MotionEvent.ACTION_CANCEL) {
            if (resizingWindow) {
                resizingWindow = false;
                final int fw = lp.width, fh = lp.height;
                glHandler.post(() -> {
                    if (!shuttingDown) {
                        nativeResize(fw, fh);
                        nativeRender();
                    }
                });
                if (textureView != null) textureView.postInvalidate();
                return true;
            }
            if (touchStarted) {
                if (!draggingWindow && act == MotionEvent.ACTION_UP) {
                    setCollapsed(true);
                }
                touchStarted = false;
            } else {
                forwardTouch(1, x, y);
            }
        }
        return true;
    }

    private void forwardTouch(final int action, final float x, final float y) {
        glHandler.post(() -> {
            nativeTouch(action, x, y);
            nativeRender();
            if (action == 1) nativeRender();
            liveRefreshMode = nativeGetLiveRefreshMode();
        });
    }

    private void setCollapsed(boolean collapse) {
        if (collapsed == collapse) return;
        if (collapse && !collapsed) {
            savedPanelW = lp.width;
            savedPanelH = lp.height;
        }
        collapsed = collapse;
        final int tw = collapse ? barWidth() : Math.max(minPanelWidth(), savedPanelW);
        final int th = collapse ? barHeight() : Math.max(minPanelHeight(), savedPanelH);
        applyWindowSize(tw, th);
        glHandler.post(() -> {
            if (shuttingDown) return;
            nativeSetCollapsed(collapse);
            nativeResize(lp.width, lp.height);
            nativeRender();
            mainHandler.post(() -> {
                if (textureView != null) textureView.postInvalidate();
            });
        });
        mainHandler.postDelayed(() -> {
            if (shuttingDown) return;
            glHandler.post(() -> {
                if (!shuttingDown) {
                    nativeResize(lp.width, lp.height);
                    nativeRender();
                }
            });
            if (textureView != null) textureView.postInvalidate();
        }, 90);
        mainHandler.removeCallbacks(telemetryTask);
        if (!collapse) {
            refreshStatusAsync();
            mainHandler.postDelayed(telemetryTask, 650);
        }
    }

    private void toggleBoostWindow(boolean show) {
        if (shuttingDown) return;
        boostWinOpen = show;
        if (!show) {
            if (boostActive) onNativeAction("hold_boost", "0");
            if (boostView != null) {
                try { wm.removeViewImmediate(boostView); } catch (Throwable ignored) {}
                boostView = null;
            }
            return;
        }
        if (boostView == null) {
            boostView = new TextView(this);
            boostView.setGravity(Gravity.CENTER);
            boostView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
            boostView.setTypeface(Typeface.DEFAULT_BOLD);
            boostView.setPadding(Math.round(6 * density), Math.round(4 * density),
                    Math.round(6 * density), Math.round(4 * density));
            boostView.setOnTouchListener((v, ev) -> handleBoostTouch(ev));

            boostLp = new WindowManager.LayoutParams(
                    Math.round(84 * density),
                    Math.round(34 * density),
                    WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
                    WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                            | WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL
                            | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN,
                    PixelFormat.TRANSLUCENT);
            boostLp.gravity = Gravity.TOP | Gravity.START;
            boostLp.x = Math.max(16, screenW - Math.round(118 * density));
            boostLp.y = Math.max(120, screenH / 2);
            boostLp.setTitle("KMemBoostMini");
            wm.addView(boostView, boostLp);
        }
        updateBoostViewVisual();
    }

    private void updateBoostViewVisual() {
        if (boostView == null) return;
        GradientDrawable bg = new GradientDrawable();
        bg.setCornerRadius(10f * density);
        bg.setStroke(Math.round(1.5f * density),
                boostActive ? Color.parseColor("#E65100") : Color.parseColor("#6B8EC2"));
        bg.setColor(boostActive ? Color.parseColor("#E6EF6C00") : Color.parseColor("#E8F4F7FC"));
        boostView.setBackground(bg);
        boostView.setTextColor(boostActive ? Color.WHITE : Color.parseColor("#183661"));
        double mult = boostScaleMilli / 1000.0;
        boostView.setText(boostActive
                ? String.format("加速 %.1fx", mult)
                : String.format("按住 %.1fx", mult));
    }

    private boolean handleBoostTouch(MotionEvent ev) {
        if (shuttingDown) return true;
        updateScreenMetrics();
        int act = ev.getActionMasked();
        float rx = ev.getRawX();
        float ry = ev.getRawY();
        float dragSlop = 14f * density;

        if (act == MotionEvent.ACTION_DOWN) {
            boostDownRx = rx;
            boostDownRy = ry;
            boostStartX = boostLp.x;
            boostStartY = boostLp.y;
            boostDragging = false;
            boostTouchHeld = true;
            onNativeAction("hold_boost", "1");
            boostActive = true;
            updateBoostViewVisual();
        } else if (act == MotionEvent.ACTION_MOVE) {
            float dx = rx - boostDownRx;
            float dy = ry - boostDownRy;
            if (boostDragging || Math.abs(dx) + Math.abs(dy) > dragSlop) {
                if (boostTouchHeld) {
                    boostTouchHeld = false;
                    boostActive = false;
                    onNativeAction("hold_boost", "0");
                    updateBoostViewVisual();
                }
                boostDragging = true;
                boostLp.x = Math.max(0, Math.min(screenW - boostLp.width, Math.round(boostStartX + dx)));
                boostLp.y = Math.max(0, Math.min(screenH - boostLp.height, Math.round(boostStartY + dy)));
                if (boostView != null) wm.updateViewLayout(boostView, boostLp);
            }
        } else if (act == MotionEvent.ACTION_UP || act == MotionEvent.ACTION_CANCEL) {
            if (boostTouchHeld) {
                boostTouchHeld = false;
                boostActive = false;
                onNativeAction("hold_boost", "0");
                updateBoostViewVisual();
            }
            boostDragging = false;
        }
        return true;
    }

    private void savePkgPrefs(String pkg, int scaleMilli, int boostMilli, boolean rt, boolean slp, boolean vct) {
        if (pkg == null || pkg.isEmpty()) return;
        SharedPreferences sp = getSharedPreferences(PREF_NAME, MODE_PRIVATE);
        sp.edit()
                .putInt(pkg + ".scale", scaleMilli)
                .putInt(pkg + ".boost", boostMilli)
                .putBoolean(pkg + ".rt", rt)
                .putBoolean(pkg + ".sleep", slp)
                .putBoolean(pkg + ".vct", vct)
                .apply();
    }

    private void loadPkgPrefsIfPresent(String pkg) {
        if (pkg == null || pkg.isEmpty()) return;
        SharedPreferences sp = getSharedPreferences(PREF_NAME, MODE_PRIVATE);
        if (!sp.contains(pkg + ".scale")) return;
        int savedScale = sp.getInt(pkg + ".scale", 2000);
        int savedBoost = sp.getInt(pkg + ".boost", 5000);
        boolean rt = sp.getBoolean(pkg + ".rt", false);
        boolean slp = sp.getBoolean(pkg + ".sleep", true);
        boolean vct = sp.getBoolean(pkg + ".vct", true);
        if (savedScale > 0) lastActiveScale = savedScale;
        if (savedBoost >= 1000) boostScaleMilli = savedBoost;
        root.writeProc("realtime " + (rt ? "1" : "0"));
        root.writeProc("sleep " + (slp ? "1" : "0"));
        root.writeProc("vct " + (vct ? "1" : "0"));
    }

    private void handleInputResult(final String reqId, final String value) {
        if (reqId == null) return;
        if ("speed_manual".equals(reqId)) {
            try {
                float f = Float.parseFloat(value);
                int milli = Math.max(1, Math.min(10000000, Math.round(f * 1000f)));
                onNativeAction("set_scale", String.valueOf(milli));
            } catch (Throwable ignored) {}
            return;
        }
        if ("boost_manual".equals(reqId)) {
            try {
                float f = Float.parseFloat(value);
                boostScaleMilli = Math.max(1, Math.min(10000000, Math.round(f * 1000f)));
                savePkgPrefs(cachedPkg, lastActiveScale, boostScaleMilli, false, true, true);
                lastMsg = String.format("臨時變速倍率設為 %.2fx", boostScaleMilli / 1000.0);
                mainHandler.post(this::updateBoostViewVisual);
                refreshStatusAsync();
            } catch (Throwable ignored) {}
            return;
        }
        if ("jump_manual".equals(reqId)) {
            try {
                long sec = Long.parseLong(value);
                if (sec != 0) {
                    final long clamped = Math.max(-31536000L, Math.min(31536000L, sec));
                    lastMsg = String.format("時間跳轉已設為 %+ds", clamped);
                    glHandler.post(() -> {
                        if (shuttingDown) return;
                        nativePushData("INPUT", "jump_manual\t" + clamped);
                        nativeRender();
                    });
                    refreshStatusAsync();
                }
            } catch (Throwable ignored) {}
            return;
        }
        glHandler.post(() -> {
            if (shuttingDown) return;
            nativePushData("INPUT", reqId + "\t" + (value != null ? value : ""));
            nativeRender();
        });
    }

    private void pushHelperData(final String kind, final String payload) {
        glHandler.post(() -> {
            if (shuttingDown) return;
            nativePushData(kind, payload != null ? payload : "");
            nativeRender();
        });
    }

    private void refreshStatusAsync() {
        workExec.execute(() -> {
            if (shuttingDown) return;
            RootBridge.Status st = root.readStatus(cachedPkg);
            long now = System.currentTimeMillis();
            double dt = (prevTsMs > 0 && now > prevTsMs) ? (now - prevTsMs) / 1000.0 : 1.0;
            long rGt = prevTsMs > 0 ? Math.max(0, Math.round((st.hitsGettime - prevGettime) / dt)) : 0;
            long rSl = prevTsMs > 0 ? Math.max(0, Math.round((st.hitsSleep - prevSleep) / dt)) : 0;
            long rVd = prevTsMs > 0 ? Math.max(0, Math.round((st.hitsVdso - prevVdso) / dt)) : 0;
            long rVc = prevTsMs > 0 ? Math.max(0, Math.round((st.hitsCntvct - prevCntvct) / dt)) : 0;
            prevGettime = st.hitsGettime;
            prevSleep = st.hitsSleep;
            prevVdso = st.hitsVdso;
            prevCntvct = st.hitsCntvct;
            prevTsMs = now;

            if (st.enabled && st.softOff && st.uid > 1000 && !root.isUidRunning(st.uid)) {
                root.writeProc("off force");
                st = root.readStatus(cachedPkg);
                lastMsg = "目標已退出，自動歸零關閉";
            }

            if (cachedUid <= 0 && st.uid > 0) cachedUid = st.uid;
            if (cachedPkg.isEmpty() && st.uid > 0 && st.targetPkg != null) cachedPkg = st.targetPkg;
            if (!boostActive && st.scaleMilli > 0) lastActiveScale = st.scaleMilli;

            final RootBridge.Status fst = st;
            final String showPkg = !cachedPkg.isEmpty() ? cachedPkg : fst.targetPkg;
            final int showUid = cachedUid > 0 ? cachedUid : fst.uid;
            if (!collapsed && inputOverlayRoot == null && cachedPid > 0) {
                int mode = liveRefreshMode;
                if (mode == 1) {
                    String lr = root.sendHelperCmd("RESULTS 0 100");
                    if (lr.startsWith("OK TOTAL ")) {
                        pushHelperData("RESULTS_LIVE", lr);
                    }
                } else if (mode == 2) {
                    String ls = root.sendHelperCmd("SAVE_LIST");
                    if (ls.startsWith("OK SAVED_LIST")) {
                        pushHelperData("SAVED_LIST", ls);
                    }
                }
            }
            glHandler.post(() -> {
                if (shuttingDown) return;
                nativeUpdateSpeedState(
                        fst.rootOk, fst.helperReady, fst.lkmLoaded, fst.enabled, fst.softOff,
                        showUid, cachedPid, fst.scaleMilli, lastActiveScale, boostScaleMilli,
                        boostActive, boostWinOpen,
                        fst.scaleRealtime, fst.scaleSleep, fst.trapCntvct, processPaused,
                        fst.totalJumpMs, rVd, rVc, rGt, rSl, showPkg, lastMsg);
                nativeRender();
                liveRefreshMode = nativeGetLiveRefreshMode();
            });
        });
    }

    private void dismissInputOverlay() {
        if (inputEditText != null) {
            try {
                InputMethodManager imm = (InputMethodManager) getSystemService(INPUT_METHOD_SERVICE);
                if (imm != null && inputEditText.getWindowToken() != null) {
                    imm.hideSoftInputFromWindow(inputEditText.getWindowToken(), 0);
                }
            } catch (Throwable ignored) {}
            inputEditText = null;
        }
        if (inputOverlayRoot != null) {
            try {
                wm.removeViewImmediate(inputOverlayRoot);
            } catch (Throwable ignored) {}
            inputOverlayRoot = null;
        }
    }

    public void onNativeRequestInput(final String reqId, final String title,
                                     final String hint, final String initial, final boolean numeric) {
        mainHandler.post(() -> {
            if (shuttingDown || wm == null) return;
            dismissInputOverlay();
            updateScreenMetrics();

            final Context themedCtx = new ContextThemeWrapper(this, android.R.style.Theme_DeviceDefault_Light);
            FrameLayout backdrop = new FrameLayout(themedCtx) {
                @Override
                public boolean dispatchKeyEvent(KeyEvent event) {
                    if (event.getKeyCode() == KeyEvent.KEYCODE_BACK && event.getAction() == KeyEvent.ACTION_UP) {
                        dismissInputOverlay();
                        return true;
                    }
                    return super.dispatchKeyEvent(event);
                }
            };
            backdrop.setBackgroundColor(Color.parseColor("#66000000"));
            backdrop.setFocusable(true);
            backdrop.setFocusableInTouchMode(true);
            backdrop.setOnClickListener(v -> dismissInputOverlay());

            LinearLayout card = new LinearLayout(themedCtx);
            card.setOrientation(LinearLayout.VERTICAL);
            card.setClickable(true);
            int pad = Math.round(16 * density);
            card.setPadding(pad, pad, pad, pad);

            GradientDrawable cardBg = new GradientDrawable();
            cardBg.setColor(Color.parseColor("#F8FAFD"));
            cardBg.setCornerRadius(12f * density);
            cardBg.setStroke(Math.max(2, Math.round(1.5f * density)), Color.parseColor("#99B0D0"));
            card.setBackground(cardBg);

            TextView tvTitle = new TextView(themedCtx);
            tvTitle.setText(title != null && !title.isEmpty() ? title : "輸入");
            tvTitle.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
            tvTitle.setTypeface(Typeface.DEFAULT_BOLD);
            tvTitle.setTextColor(Color.parseColor("#1A1F28"));
            LinearLayout.LayoutParams titleLp = new LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
            titleLp.bottomMargin = Math.round(10 * density);
            card.addView(tvTitle, titleLp);

            final EditText et = new EditText(themedCtx);
            et.setSingleLine(true);
            et.setHint(hint != null ? hint : "");
            et.setTextColor(Color.parseColor("#12161E"));
            et.setHintTextColor(Color.parseColor("#7A8494"));
            et.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
            et.setImeOptions(EditorInfo.IME_ACTION_DONE);
            if (initial != null && !initial.isEmpty()) {
                et.setText(initial);
                et.setSelection(initial.length());
            }
            if (numeric) {
                et.setInputType(InputType.TYPE_CLASS_NUMBER
                        | InputType.TYPE_NUMBER_FLAG_DECIMAL
                        | InputType.TYPE_NUMBER_FLAG_SIGNED);
            } else {
                et.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
            }
            card.addView(et, new LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT));

            final Runnable confirmAction = () -> {
                String val = et.getText() != null ? et.getText().toString().trim() : "";
                dismissInputOverlay();
                if (!val.isEmpty()) {
                    handleInputResult(reqId, val);
                }
            };

            et.setOnEditorActionListener((v, actionId, event) -> {
                if (actionId == EditorInfo.IME_ACTION_DONE ||
                        (event != null && event.getKeyCode() == KeyEvent.KEYCODE_ENTER &&
                         event.getAction() == KeyEvent.ACTION_DOWN)) {
                    confirmAction.run();
                    return true;
                }
                return false;
            });

            LinearLayout btnRow = new LinearLayout(themedCtx);
            btnRow.setOrientation(LinearLayout.HORIZONTAL);
            btnRow.setGravity(Gravity.END);
            LinearLayout.LayoutParams rowLp = new LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT);
            rowLp.topMargin = Math.round(12 * density);

            Button btnCancel = new Button(themedCtx);
            btnCancel.setText("取消");
            btnCancel.setTextColor(Color.parseColor("#2A3342"));
            GradientDrawable cancelBg = new GradientDrawable();
            cancelBg.setColor(Color.parseColor("#DCE3EE"));
            cancelBg.setCornerRadius(8f * density);
            btnCancel.setBackground(cancelBg);
            btnCancel.setOnClickListener(v -> dismissInputOverlay());
            LinearLayout.LayoutParams cancelLp = new LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.WRAP_CONTENT, Math.round(38 * density));
            cancelLp.rightMargin = Math.round(10 * density);
            btnRow.addView(btnCancel, cancelLp);

            Button btnOk = new Button(themedCtx);
            btnOk.setText("確定");
            btnOk.setTextColor(Color.WHITE);
            GradientDrawable okBg = new GradientDrawable();
            okBg.setColor(Color.parseColor("#247AD6"));
            okBg.setCornerRadius(8f * density);
            btnOk.setBackground(okBg);
            btnOk.setOnClickListener(v -> confirmAction.run());
            LinearLayout.LayoutParams okLp = new LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.WRAP_CONTENT, Math.round(38 * density));
            btnRow.addView(btnOk, okLp);

            card.addView(btnRow, rowLp);

            int cardW = Math.min(
                    Math.max(Math.round(280 * density), screenW - Math.round(48 * density)),
                    Math.round(360 * density));
            FrameLayout.LayoutParams cardLp = new FrameLayout.LayoutParams(
                    cardW, FrameLayout.LayoutParams.WRAP_CONTENT, Gravity.CENTER);
            backdrop.addView(card, cardLp);

            WindowManager.LayoutParams ilp = new WindowManager.LayoutParams(
                    WindowManager.LayoutParams.MATCH_PARENT,
                    WindowManager.LayoutParams.MATCH_PARENT,
                    WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
                    WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN
                            | WindowManager.LayoutParams.FLAG_DIM_BEHIND,
                    PixelFormat.TRANSLUCENT);
            ilp.dimAmount = 0.35f;
            ilp.gravity = Gravity.CENTER;
            ilp.softInputMode = WindowManager.LayoutParams.SOFT_INPUT_STATE_ALWAYS_VISIBLE
                    | WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE;
            ilp.setTitle("KMemInputDialog");

            try {
                wm.addView(backdrop, ilp);
                inputOverlayRoot = backdrop;
                inputEditText = et;
                et.requestFocus();
                et.postDelayed(() -> {
                    if (inputEditText == et) {
                        InputMethodManager imm = (InputMethodManager) getSystemService(INPUT_METHOD_SERVICE);
                        if (imm != null) imm.showSoftInput(et, InputMethodManager.SHOW_IMPLICIT);
                    }
                }, 80);
            } catch (Throwable t) {
                Log.e(TAG, "addView inputOverlayRoot failed", t);
                inputOverlayRoot = null;
                inputEditText = null;
            }
        });
    }

    public void onNativeAction(final String action, final String arg) {
        if ("collapse".equals(action)) {
            mainHandler.post(() -> setCollapsed(true));
            return;
        }
        if ("toggle_boost_win".equals(action)) {
            mainHandler.post(() -> {
                toggleBoostWindow(!boostWinOpen);
                lastMsg = boostWinOpen ? "已開啟臨時變速小窗（可拖動、按住加速）" : "已關閉臨時變速小窗";
                refreshStatusAsync();
            });
            return;
        }
        if ("quit".equals(action)) {
            mainHandler.post(this::quitAll);
            return;
        }
        workExec.execute(() -> {
            if (shuttingDown) return;
            handleWorkerAction(action, arg != null ? arg : "");
            refreshStatusAsync();
        });
    }

    private String uidPrefixCmd(RootBridge.Status cur, String subCmd) {
        if (cachedUid > 1000 && (!cur.enabled || cur.uid != cachedUid)) {
            return "uid " + cachedUid + " " + subCmd;
        }
        return subCmd;
    }

    private void handleWorkerAction(String action, String arg) {
        switch (action) {
            case "retry_root": {
                boolean ok = root.checkRoot();
                lastMsg = ok ? "Root 已授權" : "尚未獲得 Root 權限";
                break;
            }
            case "load_lkm": {
                root.loadDrv();
                RootBridge.CmdResult r = root.loadLkm();
                lastMsg = (r.exitCode == 0) ? "內核與變速模組已載入" : ("載入失敗: " + r.output);
                break;
            }
            case "lock_fg": {
                RootBridge.FgApp fg = root.detectForegroundApp();
                if (fg == null || fg.pid <= 0) {
                    lastMsg = "未偵測到可鎖定的前臺應用";
                    break;
                }
                String res = root.sendHelperCmd("ATTACH " + fg.pid);
                if (res.startsWith("OK")) {
                    cachedPid = fg.pid;
                    if (fg.uid > 1000) cachedUid = fg.uid;
                    if (fg.pkg != null && !fg.pkg.isEmpty()) {
                        cachedPkg = fg.pkg;
                        loadPkgPrefsIfPresent(fg.pkg);
                    }
                    RootBridge.Status cur = root.readStatus(cachedPkg);
                    if (cur.lkmLoaded && cur.enabled && cachedUid > 1000 && cur.uid != cachedUid) {
                        root.writeProc("uid " + cachedUid);
                    }
                    lastMsg = "已鎖定前臺 " + cachedPkg + " (PID=" + cachedPid + ", UID=" + cachedUid + ")";
                    pushHelperData("SAVED_LIST", root.sendHelperCmd("SAVE_LIST"));
                } else {
                    lastMsg = res;
                }
                break;
            }
            case "attach_pid": {
                String[] parts = arg.split("\t", -1);
                int pid = parseIntSafe(parts.length >= 1 ? parts[0] : arg, 0);
                int uid = parts.length >= 2 ? parseIntSafe(parts[1], 0) : 0;
                String pkg = parts.length >= 3 ? parts[2] : "";
                if (pid > 0) {
                    String res = root.sendHelperCmd("ATTACH " + pid);
                    if (res.startsWith("OK")) {
                        cachedPid = pid;
                        if (uid > 1000) cachedUid = uid;
                        if (!pkg.isEmpty()) {
                            cachedPkg = pkg;
                            loadPkgPrefsIfPresent(pkg);
                        }
                        RootBridge.Status cur = root.readStatus(cachedPkg);
                        if (cur.lkmLoaded && cur.enabled && cachedUid > 1000 && cur.uid != cachedUid) {
                            root.writeProc("uid " + cachedUid);
                        }
                        lastMsg = "已綁定 " + (cachedPkg.isEmpty() ? ("PID " + pid) : cachedPkg)
                                + " (PID=" + pid + ", UID=" + cachedUid + ")";
                        pushHelperData("SAVED_LIST", root.sendHelperCmd("SAVE_LIST"));
                    } else {
                        lastMsg = res;
                    }
                }
                break;
            }
            case "set_scale": {
                int milli = parseIntSafe(arg, 1000);
                if (milli > 0) lastActiveScale = milli;
                RootBridge.Status cur = root.readStatus(cachedPkg);
                if (!cur.lkmLoaded) {
                    root.loadLkm();
                    cur = root.readStatus(cachedPkg);
                }
                RootBridge.CmdResult r = root.writeProc(uidPrefixCmd(cur, "scale " + milli));
                if (r.exitCode == 0) {
                    lastMsg = (milli == 0) ? "已凍結時間 (0x)" : String.format("倍率: %.2fx", milli / 1000.0);
                    savePkgPrefs(cachedPkg, lastActiveScale, boostScaleMilli,
                            cur.scaleRealtime, cur.scaleSleep, cur.trapCntvct);
                } else {
                    lastMsg = "設定失敗：請先在「檢視」選擇目標進程";
                }
                break;
            }
            case "set_boost_scale": {
                int milli = Math.max(1, Math.min(10000000, parseIntSafe(arg, 5000)));
                boostScaleMilli = milli;
                mainHandler.post(this::updateBoostViewVisual);
                lastMsg = String.format("臨時變速倍率: %.2fx", milli / 1000.0);
                break;
            }
            case "hold_boost": {
                boolean on = "1".equals(arg);
                if (on) {
                    RootBridge.Status cur = root.readStatus(cachedPkg);
                    if (!cur.lkmLoaded) {
                        root.loadLkm();
                        cur = root.readStatus(cachedPkg);
                    }
                    if (!cur.lkmLoaded) {
                        lastMsg = "變速模組未載入";
                        break;
                    }
                    if (cachedUid <= 1000) {
                        lastMsg = "請先在「檢視」選中目標進程";
                        break;
                    }
                    boostActive = true;
                    root.writeProc(uidPrefixCmd(cur, "scale " + boostScaleMilli));
                    lastMsg = String.format("臨時加速 %.2fx 中...", boostScaleMilli / 1000.0);
                } else {
                    boostActive = false;
                    lastActiveScale = 1000;
                    RootBridge.Status cur = root.readStatus(cachedPkg);
                    if (cur.lkmLoaded && cur.enabled) {
                        root.writeProc("scale 1000");
                    }
                    lastMsg = "已鬆手恢復 1.00x";
                }
                mainHandler.post(this::updateBoostViewVisual);
                break;
            }
            case "freeze_toggle": {
                RootBridge.Status cur = root.readStatus(cachedPkg);
                if (!cur.enabled && cachedUid <= 1000) {
                    lastMsg = "請先在「檢視」選中目標進程";
                } else if (!cur.enabled || cur.uid != cachedUid) {
                    root.writeProc(uidPrefixCmd(cur, "scale 0"));
                    lastMsg = "已凍結時間 (0x)";
                } else if (cur.scaleMilli == 0) {
                    int resume = lastActiveScale > 0 ? lastActiveScale : 1000;
                    root.writeProc("scale " + resume);
                    lastMsg = String.format("已解凍恢復 %.2fx", resume / 1000.0);
                } else {
                    lastActiveScale = cur.scaleMilli;
                    root.writeProc("scale 0");
                    lastMsg = "已凍結時間 (0x)";
                }
                break;
            }
            case "jump": {
                long ms = parseLongSafe(arg, 0);
                if (ms == 0) {
                    lastMsg = "跳轉秒數為 0";
                    break;
                }
                RootBridge.Status cur = root.readStatus(cachedPkg);
                String jCmd = uidPrefixCmd(cur, "jump " + ms + (ms < 0 ? " force" : ""));
                RootBridge.CmdResult r = root.writeProc(jCmd);
                lastMsg = (r.exitCode == 0) ? ("已跳轉 " + (ms / 1000.0) + "s") : "跳轉失敗：請先選擇目標進程";
                break;
            }
            case "set_rt":
                root.writeProc("realtime " + ("1".equals(arg) ? "1" : "0"));
                lastMsg = "牆上時間: " + ("1".equals(arg) ? "開" : "關");
                break;
            case "set_sleep":
                root.writeProc("sleep " + ("1".equals(arg) ? "1" : "0"));
                lastMsg = "睡眠縮放: " + ("1".equals(arg) ? "開" : "關");
                break;
            case "set_vct":
                root.writeProc("vct " + ("1".equals(arg) ? "1" : "0"));
                lastMsg = "vDSO/CNTVCT: " + ("1".equals(arg) ? "開" : "關");
                break;
            case "set_pause": {
                boolean want = "1".equals(arg);
                if (cachedUid > 1000) {
                    root.setProcessPaused(cachedUid, want);
                    processPaused = want;
                    pausedUid = want ? cachedUid : 0;
                    lastMsg = want ? ("已掛起 UID " + cachedUid) : "已恢復進程";
                } else {
                    lastMsg = "無有效目標 UID";
                }
                break;
            }
            case "off": {
                if (processPaused && pausedUid > 1000) {
                    root.setProcessPaused(pausedUid, false);
                    processPaused = false;
                    pausedUid = 0;
                }
                if (cachedUid <= 1000 || !root.isUidRunning(cachedUid)) {
                    root.writeProc("off force");
                    lastMsg = "已徹底關閉加速 (OFF)";
                } else {
                    root.writeProc("off");
                    RootBridge.Status after = root.readStatus(cachedPkg);
                    lastMsg = after.softOff
                            ? String.format("已平滑回 1.0x (保偏移 %+.1fs 防卡死)", after.monoOffsetMs / 1000.0)
                            : "已關閉加速 (OFF)";
                }
                break;
            }
            case "helper_cmd": {
                int bar = arg.indexOf('\n');
                String kind = (bar >= 0) ? arg.substring(0, bar) : "";
                String cmd = (bar >= 0) ? arg.substring(bar + 1) : arg;
                String res = root.sendHelperCmd(cmd);
                String first = res.contains("\n") ? res.substring(0, res.indexOf('\n')) : res;
                if ("RESULTS_LIVE".equals(kind) || "SAVED_LIST_SILENT".equals(kind)) {
                    // Keep existing status note on silent/live refresh
                } else if ("PS".equals(kind) && first.startsWith("OK COUNT ")) {
                    lastMsg = "已載入 " + first.substring(9).trim() + " 個進程";
                } else if ("SEARCH_RES".equals(kind) && first.startsWith("OK ENC_INIT ")) {
                    String cnt = first.substring(12).trim().split("\\s+")[0];
                    lastMsg = "加密快照已建 (" + cnt + " 格)，改值後點「改善」";
                } else if ("SEARCH_RES".equals(kind) && first.startsWith("OK FUZZY ")) {
                    String cnt = first.substring(9).trim().split("\\s+")[0];
                    lastMsg = "模糊快照已建 (" + cnt + " 格)";
                } else if ("SEARCH_RES".equals(kind) && first.startsWith("OK COUNT ")) {
                    String cnt = first.substring(9).trim().split("\\s+")[0];
                    lastMsg = "找到 " + cnt + " 筆結果";
                } else if ("SAVED_LIST".equals(kind) && first.startsWith("OK SAVED_LIST ")) {
                    // Keep existing status note on list refresh
                } else if ("CLEAR_RES".equals(kind)) {
                    lastMsg = "已清空搜尋結果";
                } else if ("UNDO_RES".equals(kind) && first.startsWith("OK UNDO ")) {
                    lastMsg = "已撤回: " + first.substring(8);
                } else if ("OK UPDATED".equals(first)) {
                    lastMsg = "已更新";
                } else if (first.startsWith("OK WROTE ")) {
                    lastMsg = "已修改 " + first.substring(9).trim() + " 筆";
                } else if (first.startsWith("OK SAVED ")) {
                    lastMsg = "已保存到列表";
                } else if ("OK DELETED".equals(first)) {
                    lastMsg = "已刪除";
                } else if ("OK FREEZE_ALL 1".equals(first)) {
                    lastMsg = "已全部凍結";
                } else if ("OK FREEZE_ALL 0".equals(first)) {
                    lastMsg = "已全部解凍";
                } else if ("OK RADAR_INIT".equals(first)) {
                    lastMsg = "已拍攝 ±4KB 快照，回遊戲變動後點「偵測變化」";
                } else if (first.startsWith("OK RADAR_DIFF ")) {
                    lastMsg = "雷達偵測到 " + first.substring(14).trim() + " 處變化";
                } else if (first.startsWith("OK RADAR_PTRS ")) {
                    lastMsg = "掃描到 " + first.substring(14).trim() + " 個子指標";
                } else if (first.startsWith("OK PTR_SCAN ")) {
                    lastMsg = "找到 " + first.substring(12).trim() + " 條靜態基址鏈";
                } else if (first.startsWith("OK PTR_RESCAN ")) {
                    lastMsg = "複篩剩餘 " + first.substring(14).trim() + " 條基址鏈";
                } else {
                    lastMsg = first;
                }
                if (!kind.isEmpty() && !"SAVED_LIST_SILENT".equals(kind)) {
                    pushHelperData(kind, res);
                }
                break;
            }
            case "list_tables": {
                pushHelperData("TABLES", root.listTableFiles());
                break;
            }
        }
    }

    private void removeAllOverlayViews() {
        dismissInputOverlay();
        if (boostView != null) {
            try { wm.removeViewImmediate(boostView); } catch (Throwable ignored) {}
            boostView = null;
        }
        if (rootContainer != null) {
            try { wm.removeViewImmediate(rootContainer); } catch (Throwable ignored) {}
            rootContainer = null;
        }
        textureView = null;
    }

    private void quitAll() {
        if (shuttingDown) return;
        shuttingDown = true;
        sRunning = false;
        sSurfaceReady = false;
        mainHandler.removeCallbacks(telemetryTask);
        removeAllOverlayViews();
        workExec.execute(() -> {
            root.safeUnloadAndClose(processPaused ? pausedUid : 0);
            mainHandler.post(() -> {
                try { stopForeground(STOP_FOREGROUND_REMOVE); } catch (Throwable ignored) {}
                stopSelf();
                System.exit(0);
            });
        });
    }

    @Override
    public void onTaskRemoved(Intent rootIntent) {
        super.onTaskRemoved(rootIntent);
        if (!shuttingDown) {
            shuttingDown = true;
            sRunning = false;
            sSurfaceReady = false;
            mainHandler.removeCallbacks(telemetryTask);
            removeAllOverlayViews();
            try {
                workExec.submit(() -> root.safeUnloadAndClose(processPaused ? pausedUid : 0))
                        .get(1500, TimeUnit.MILLISECONDS);
            } catch (Throwable ignored) {}
            try { stopForeground(STOP_FOREGROUND_REMOVE); } catch (Throwable ignored) {}
            stopSelf();
            System.exit(0);
        }
    }

    private int parseIntSafe(String s, int def) {
        try { return Integer.parseInt(s); } catch (Throwable t) { return def; }
    }

    private long parseLongSafe(String s, long def) {
        try { return Long.parseLong(s); } catch (Throwable t) { return def; }
    }

    @Override
    public void onSurfaceTextureAvailable(SurfaceTexture surfaceTexture, int width, int height) {
        activeSurfaceTexture = surfaceTexture;
        surfaceTexture.setDefaultBufferSize(width, height);
        renderSurface = new Surface(surfaceTexture);
        glHandler.post(() -> {
            nativeInit(renderSurface, width, height, density);
            nativeSetCollapsed(collapsed);
            nativeRender();
            sSurfaceReady = true;
            mainHandler.post(() -> {
                if (textureView != null) textureView.postInvalidate();
            });
        });
        refreshStatusAsync();
        if (!collapsed) mainHandler.postDelayed(telemetryTask, 650);
    }

    @Override
    public void onSurfaceTextureSizeChanged(SurfaceTexture surfaceTexture, int width, int height) {
        activeSurfaceTexture = surfaceTexture;
        surfaceTexture.setDefaultBufferSize(width, height);
        glHandler.post(() -> {
            nativeResize(width, height);
            nativeRender();
            mainHandler.post(() -> {
                if (textureView != null) textureView.postInvalidate();
            });
        });
    }

    @Override
    public boolean onSurfaceTextureDestroyed(SurfaceTexture surfaceTexture) {
        activeSurfaceTexture = null;
        CountDownLatch latch = new CountDownLatch(1);
        glHandler.post(() -> {
            nativeDestroy();
            latch.countDown();
        });
        try { latch.await(800, TimeUnit.MILLISECONDS); } catch (InterruptedException ignored) {}
        if (renderSurface != null) {
            renderSurface.release();
            renderSurface = null;
        }
        return true;
    }

    @Override
    public void onSurfaceTextureUpdated(SurfaceTexture surfaceTexture) {}

    @Override
    public void onDestroy() {
        shuttingDown = true;
        sRunning = false;
        sSurfaceReady = false;
        mainHandler.removeCallbacks(telemetryTask);
        removeAllOverlayViews();
        try { stopForeground(STOP_FOREGROUND_REMOVE); } catch (Throwable ignored) {}
        glThread.quitSafely();
        workExec.shutdown();
        super.onDestroy();
    }

    private native void nativeInit(Surface surface, int width, int height, float density);
    private native void nativeResize(int width, int height);
    private native void nativeSetCollapsed(boolean collapsed);
    private native void nativeTouch(int action, float x, float y);
    private native void nativeUpdateSpeedState(
            boolean rootOk, boolean helperOk, boolean lkmLoaded, boolean enabled, boolean softOff,
            int uid, int pid, int scaleMilli, int lastActiveScale, int boostScaleMilli,
            boolean boostActive, boolean boostWinOpen,
            boolean rt, boolean sleep, boolean vct, boolean paused, long totalJumpMs,
            long rVdso, long rCntvct, long rGt, long rSleep,
            String pkg, String msg);
    private native void nativePushData(String kind, String payload);
    private native int nativeGetLiveRefreshMode();
    private native void nativeRender();
    private native void nativeDestroy();
}
