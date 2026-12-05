package com.usblink.client;

import android.app.Activity;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.Point;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.media.MediaFormat;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.os.Build;
import android.os.Bundle;
import android.os.Process;
import android.util.Log;
import android.view.Display;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.io.BufferedInputStream;
import java.io.DataInputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicLong;

/**
 * USBLink phone client.
 *
 * The phone listens on localabstract:usblink_v1; the PC daemon (usblinkd) reaches it through
 * "adb forward". On every connection the phone sends HELLO (screen size + requested mode).
 * Mode 0 = menu: the PC waits until the user taps a mode here (START) or starts one from the PC.
 */
public class MainActivity extends Activity implements SurfaceHolder.Callback {
    private static final String TAG = "USBLink";
    private static final String SOCKET_NAME = "usblink_v1";
    private static final int PROTO_VERSION = 2;

    // PC -> phone
    private static final int MSG_VIDEO_CONFIG = 0x01;
    private static final int MSG_VIDEO_FRAME  = 0x02;
    private static final int MSG_PING         = 0x03;
    private static final int MSG_STATUS       = 0x04;
    private static final int MSG_MODE         = 0x05;
    // phone -> PC
    private static final byte MSG_HELLO        = 0x10;
    private static final byte MSG_TOUCH_FRAME  = 0x11;
    private static final byte MSG_FRAME_ACK    = 0x12;
    private static final byte MSG_PONG         = 0x13;
    private static final byte MSG_START        = 0x14;
    private static final byte MSG_REQUEST_IDR  = 0x15;

    static final int MODE_MENU = 0, MODE_GAME = 1, MODE_ANDROID = 2, MODE_DESKTOP = 3;

    private FrameLayout root;
    private SurfaceView surfaceView;
    private TextView hudText;
    private LinearLayout menu;
    private TextView statusText;

    private final Object surfaceLock = new Object();
    private volatile Surface currentSurface = null;

    private final AtomicBoolean appAlive = new AtomicBoolean(true);
    private volatile LocalServerSocket serverSocket;
    private volatile LocalSocket activeClient = null;
    private volatile OutputStream activeOut = null;
    private final Object outLock = new Object();

    private volatile boolean streaming = false;
    private volatile boolean preparing = false;
    private final AtomicInteger pendingMode = new AtomicInteger(MODE_MENU);
    private volatile int currentMode = MODE_MENU;
    private int resumeMode = MODE_MENU;
    private volatile boolean visible = false;
    private volatile boolean userEnded = false;

    private final long[] metaCapTs = new long[1024];
    private final long[] metaSubNs = new long[1024];
    private final AtomicLong decodedCount = new AtomicLong(0);
    private volatile double lastDecMs = 0.0;
    private volatile String activeCodecName = "";
    private volatile long lastIdrRequestMs = 0;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setShowWhenLocked(true);
        setTurnScreenOn(true);

        WindowManager.LayoutParams lp = getWindow().getAttributes();
        if (Build.VERSION.SDK_INT >= 28) {
            lp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
        }
        Display disp = getDisplay();
        if (disp != null) {
            Display.Mode best = disp.getMode();
            for (Display.Mode m : disp.getSupportedModes()) {
                if (m.getPhysicalWidth() == best.getPhysicalWidth()
                        && m.getPhysicalHeight() == best.getPhysicalHeight()
                        && m.getRefreshRate() > best.getRefreshRate()) {
                    best = m;
                }
            }
            lp.preferredDisplayModeId = best.getModeId();
        }
        getWindow().setAttributes(lp);

        buildUi();
        hideSystemBars();
        applyIntent(getIntent());

        Thread serverThread = new Thread(this::acceptLoop, "USBLinkAccept");
        serverThread.setDaemon(true);
        serverThread.start();
    }

    // ------------------------------------------------------------------ UI

    private void buildUi() {
        root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);

        surfaceView = new SurfaceView(this);
        surfaceView.getHolder().addCallback(this);
        surfaceView.setOnTouchListener(this::handleTouch);
        root.addView(surfaceView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT, Gravity.CENTER));

        hudText = new TextView(this);
        hudText.setTextColor(0xCCFFFFFF);
        hudText.setBackgroundColor(0x66000000);
        hudText.setTextSize(11f);
        hudText.setPadding(14, 4, 14, 4);
        hudText.setAlpha(0.05f);
        hudText.setVisibility(View.GONE);
        hudText.setOnClickListener(v -> v.setAlpha(v.getAlpha() > 0.2f ? 0.05f : 1.0f));
        FrameLayout.LayoutParams hudLp = new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT);
        hudLp.gravity = Gravity.TOP | Gravity.CENTER_HORIZONTAL;
        hudLp.topMargin = 6;
        root.addView(hudText, hudLp);

        menu = new LinearLayout(this);
        menu.setOrientation(LinearLayout.VERTICAL);
        menu.setGravity(Gravity.CENTER);
        menu.setBackgroundColor(0xFF101418);
        menu.setPadding(40, 24, 40, 24);

        TextView title = new TextView(this);
        title.setText("USBLink");
        title.setTextColor(Color.WHITE);
        title.setTextSize(26f);
        title.setGravity(Gravity.CENTER);
        menu.addView(title);

        statusText = new TextView(this);
        statusText.setTextColor(0xFFB0BEC5);
        statusText.setTextSize(14f);
        statusText.setGravity(Gravity.CENTER);
        statusText.setPadding(0, 12, 0, 24);
        menu.addView(statusText);

        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER);
        row.addView(makeButton("Liên Quân", MODE_GAME));
        row.addView(makeButton("Android (Waydroid)", MODE_ANDROID));
        row.addView(makeButton("Màn hình PC", MODE_DESKTOP));
        menu.addView(row);

        TextView hint = new TextView(this);
        hint.setText("Đang chơi: bấm Quay lại để về menu. Rút cáp rồi cắm lại sẽ tự vào lại.");
        hint.setTextColor(0xFF78909C);
        hint.setTextSize(12f);
        hint.setGravity(Gravity.CENTER);
        hint.setPadding(0, 24, 0, 0);
        menu.addView(hint);

        root.addView(menu, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));

        setContentView(root);
        setStatus("Đang chờ máy tính… (cắm cáp USB)");
    }

    private Button makeButton(String label, int mode) {
        Button b = new Button(this);
        b.setText(label);
        b.setAllCaps(false);
        b.setTextSize(16f);
        b.setOnClickListener(v -> requestMode(mode));
        LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(0, 160, 1f);
        p.setMargins(12, 0, 12, 0);
        b.setLayoutParams(p);
        return b;
    }

    private void setStatus(String msg) {
        runOnUiThread(() -> statusText.setText(msg));
    }

    private void setHud(String msg) {
        runOnUiThread(() -> hudText.setText(msg));
    }

    private void showStream(int videoW, int videoH) {
        runOnUiThread(() -> {
            int rw = Math.max(1, root.getWidth());
            int rh = Math.max(1, root.getHeight());
            double s = Math.min((double) rw / videoW, (double) rh / videoH);
            int sw = (int) Math.round(videoW * s);
            int sh = (int) Math.round(videoH * s);
            FrameLayout.LayoutParams p = new FrameLayout.LayoutParams(sw, sh, Gravity.CENTER);
            surfaceView.setLayoutParams(p);
            menu.setVisibility(View.GONE);
            hudText.setVisibility(View.VISIBLE);
            getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        });
    }

    private void showMenu() {
        runOnUiThread(() -> {
            menu.setVisibility(View.VISIBLE);
            hudText.setVisibility(View.GONE);
            getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        });
    }

    private void hideSystemBars() {
        WindowInsetsController ic = getWindow().getInsetsController();
        if (ic != null) {
            ic.hide(WindowInsets.Type.statusBars() | WindowInsets.Type.navigationBars());
            ic.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
        }
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) hideSystemBars();
    }

    // ------------------------------------------------------------ lifecycle

    private static int parseMode(String s) {
        if (s == null) return -1;
        switch (s) {
            case "game": return MODE_GAME;
            case "android": return MODE_ANDROID;
            case "desktop": return MODE_DESKTOP;
            case "menu": return MODE_MENU;
            default: return -1;
        }
    }

    private void applyIntent(Intent intent) {
        if (intent == null) return;
        int m = parseMode(intent.getStringExtra("mode"));
        if (m > 0) requestMode(m);
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        applyIntent(intent);
    }

    @Override
    protected void onStart() {
        super.onStart();
        visible = true;
        if (resumeMode != MODE_MENU) {
            int m = resumeMode;
            resumeMode = MODE_MENU;
            requestMode(m);
        }
    }

    @Override
    protected void onStop() {
        visible = false;
        // Leaving the app ends the stream; coming back resumes the same mode.
        if (streaming || preparing) {
            resumeMode = currentMode;
            userEnded = true;
            endSession();
        }
        super.onStop();
    }

    @Override
    public void onBackPressed() {
        if (streaming || preparing) {
            resumeMode = MODE_MENU;
            pendingMode.set(MODE_MENU);
            userEnded = true;
            endSession();
        } else {
            super.onBackPressed();
        }
    }

    @Override
    protected void onDestroy() {
        appAlive.set(false);
        endSession();
        try {
            if (serverSocket != null) serverSocket.close();
        } catch (IOException ignored) {}
        super.onDestroy();
    }

    private void requestMode(int mode) {
        currentMode = mode;
        if (activeOut != null && !streaming && !preparing) {
            preparing = true;
            setStatus("Đang chuẩn bị trên máy tính…");
            sendPacket(new byte[]{MSG_START, (byte) mode}, 2);
        } else if (activeOut == null) {
            pendingMode.set(mode);
            setStatus("Đã chọn. Đang chờ máy tính… (cắm cáp USB)");
        }
    }

    private void endSession() {
        final LocalSocket c = activeClient;
        if (c == null) return;
        new Thread(() -> {
            try { c.shutdownInput(); } catch (Exception ignored) {}
            try { c.close(); } catch (Exception ignored) {}
        }, "USBLinkClose").start();
    }

    // ------------------------------------------------------------- surface

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        synchronized (surfaceLock) {
            currentSurface = holder.getSurface();
            surfaceLock.notifyAll();
        }
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        synchronized (surfaceLock) {
            currentSurface = holder.getSurface();
            surfaceLock.notifyAll();
        }
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        synchronized (surfaceLock) {
            currentSurface = null;
        }
    }

    // ---------------------------------------------------------------- wire

    private static int getU16LE(byte[] b, int off) {
        return (b[off] & 0xFF) | ((b[off + 1] & 0xFF) << 8);
    }

    private static int getI32LE(byte[] b, int off) {
        return (b[off] & 0xFF) | ((b[off + 1] & 0xFF) << 8)
                | ((b[off + 2] & 0xFF) << 16) | ((b[off + 3] & 0xFF) << 24);
    }

    private static long getI64LE(byte[] b, int off) {
        long v = 0;
        for (int i = 0; i < 8; i++) v |= ((long) (b[off + i] & 0xFF)) << (i * 8);
        return v;
    }

    private static void putU16LE(byte[] b, int off, int v) {
        b[off] = (byte) (v & 0xFF);
        b[off + 1] = (byte) ((v >> 8) & 0xFF);
    }

    private static void putI32LE(byte[] b, int off, int v) {
        for (int i = 0; i < 4; i++) b[off + i] = (byte) ((v >> (i * 8)) & 0xFF);
    }

    private static void putI64LE(byte[] b, int off, long v) {
        for (int i = 0; i < 8; i++) b[off + i] = (byte) ((v >> (i * 8)) & 0xFF);
    }

    private void sendPacket(byte[] data, int len) {
        OutputStream os = activeOut;
        if (os == null) return;
        synchronized (outLock) {
            try {
                os.write(data, 0, len);
            } catch (IOException e) {
                Log.w(TAG, "sendPacket failed: " + e.getMessage());
                activeOut = null;
                endSession();
            }
        }
    }

    private void requestIdr() {
        long now = System.currentTimeMillis();
        if (now - lastIdrRequestMs < 300) return;
        lastIdrRequestMs = now;
        sendPacket(new byte[]{MSG_REQUEST_IDR}, 1);
    }

    private boolean handleTouch(View v, MotionEvent ev) {
        if (!streaming || activeOut == null) return true;

        int action = ev.getActionMasked();
        int count = ev.getPointerCount();
        int upIdx = (action == MotionEvent.ACTION_POINTER_UP || action == MotionEvent.ACTION_UP)
                ? ev.getActionIndex() : -1;

        byte[] pkt = new byte[2 + 10 * 9];
        pkt[0] = MSG_TOUCH_FRAME;
        int outCount = 0;

        if (action != MotionEvent.ACTION_UP && action != MotionEvent.ACTION_CANCEL) {
            int w = Math.max(1, v.getWidth());
            int h = Math.max(1, v.getHeight());
            for (int i = 0; i < count && outCount < 10; i++) {
                if (i == upIdx) continue;
                int pid = ev.getPointerId(i);
                if (pid < 0 || pid >= 10) continue;
                float nx = Math.max(0f, Math.min(1f, ev.getX(i) / w));
                float ny = Math.max(0f, Math.min(1f, ev.getY(i) / h));
                int off = 2 + outCount * 9;
                pkt[off] = (byte) pid;
                putU16LE(pkt, off + 1, Math.round(nx * 65535f));
                putU16LE(pkt, off + 3, Math.round(ny * 65535f));
                putU16LE(pkt, off + 5, Math.max(1, Math.min(1024, Math.round(ev.getPressure(i) * 1024f))));
                putU16LE(pkt, off + 7, Math.max(1, Math.min(1024, Math.round(ev.getTouchMajor(i)))));
                outCount++;
            }
        }
        pkt[1] = (byte) outCount;
        sendPacket(pkt, 2 + outCount * 9);
        return true;
    }

    private void acceptLoop() {
        for (int attempt = 0; attempt < 20 && serverSocket == null && appAlive.get(); attempt++) {
            try {
                serverSocket = new LocalServerSocket(SOCKET_NAME);
            } catch (IOException e) {
                Log.w(TAG, "bind failed, retrying: " + e.getMessage());
                try { Thread.sleep(300); } catch (InterruptedException ignored) {}
            }
        }
        if (serverSocket == null) {
            setStatus("Lỗi: không mở được cổng USBLink. Hãy đóng hẳn app rồi mở lại.");
            return;
        }
        Log.i(TAG, "Listening on localabstract:" + SOCKET_NAME);
        while (appAlive.get()) {
            try {
                LocalSocket client = serverSocket.accept();
                handleClient(client);
            } catch (IOException e) {
                if (!appAlive.get()) break;
                Log.w(TAG, "accept error: " + e.getMessage());
                try { Thread.sleep(200); } catch (InterruptedException ignored) {}
            }
        }
    }

    private void sendHello(int mode) {
        Point size = new Point();
        Display d = getDisplay();
        float hz = 60f;
        if (d != null) {
            d.getRealSize(size);
            hz = d.getMode().getRefreshRate();
            for (Display.Mode m : d.getSupportedModes()) hz = Math.max(hz, m.getRefreshRate());
        } else {
            size.set(1612, 720);
        }
        int w = Math.max(size.x, size.y);
        int h = Math.min(size.x, size.y);
        // Use the area the app can really draw in (display cutout / bars excluded) so the
        // stream fills the screen with no black bars.
        int rw = root.getWidth(), rh = root.getHeight();
        if (rw > 0 && rh > 0) {
            w = Math.max(rw, rh);
            h = Math.min(rw, rh);
        }
        byte[] p = new byte[9];
        p[0] = MSG_HELLO;
        p[1] = (byte) PROTO_VERSION;
        putU16LE(p, 2, w);
        putU16LE(p, 4, h);
        putU16LE(p, 6, Math.round(hz));
        p[8] = (byte) mode;
        sendPacket(p, 9);
    }

    private MediaCodec createLowLatencyDecoder(int w, int h, int fps, String mime, Surface surface) throws IOException {
        MediaCodecList list = new MediaCodecList(MediaCodecList.REGULAR_CODECS);
        String chosen = null;
        for (MediaCodecInfo ci : list.getCodecInfos()) {
            if (ci.isEncoder()) continue;
            boolean ok = false;
            for (String t : ci.getSupportedTypes()) {
                if (mime.equalsIgnoreCase(t)) { ok = true; break; }
            }
            if (!ok) continue;
            String name = ci.getName();
            if (name.startsWith("c2.android.") || name.startsWith("OMX.google.")) continue;
            chosen = name;
            if (name.contains("qcom") || name.contains("qti")) break;
        }

        MediaCodec codec = (chosen != null) ? MediaCodec.createByCodecName(chosen) : MediaCodec.createDecoderByType(mime);
        activeCodecName = codec.getName();
        Log.i(TAG, "Selected decoder (" + mime + "): " + activeCodecName);

        MediaFormat fmt = MediaFormat.createVideoFormat(mime, w, h);
        fmt.setInteger(MediaFormat.KEY_LOW_LATENCY, 1);
        fmt.setInteger(MediaFormat.KEY_PRIORITY, 0);
        fmt.setInteger(MediaFormat.KEY_OPERATING_RATE, 300);
        fmt.setInteger("vendor.qti-ext-dec-low-latency.enable", 1);
        fmt.setInteger("vendor.qti-ext-dec-picture-order.enable", 1);
        try {
            codec.configure(fmt, surface, null, 0);
        } catch (Exception e) {
            Log.w(TAG, "Vendor low-latency keys rejected, retrying standard", e);
            codec.reset();
            MediaFormat fallback = MediaFormat.createVideoFormat(mime, w, h);
            fallback.setInteger(MediaFormat.KEY_LOW_LATENCY, 1);
            fallback.setInteger(MediaFormat.KEY_PRIORITY, 0);
            codec.configure(fallback, surface, null, 0);
        }
        try {
            surface.setFrameRate((float) fps, Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE);
        } catch (Exception ignored) {}
        codec.start();
        return codec;
    }

    private void handleClient(LocalSocket client) {
        MediaCodec codec = null;
        final AtomicBoolean sessionAlive = new AtomicBoolean(true);
        Thread drainThread = null;
        Thread hudThread = null;

        try {
            Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_DISPLAY);
            DataInputStream dis = new DataInputStream(new BufferedInputStream(client.getInputStream(), 262144));
            activeClient = client;
            activeOut = client.getOutputStream();
            userEnded = false;

            int mode = pendingMode.getAndSet(MODE_MENU);
            if (mode != MODE_MENU) {
                currentMode = mode;
                preparing = true;
                setStatus("Đã kết nối. Đang chuẩn bị trên máy tính…");
            } else {
                setStatus("Đã kết nối máy tính. Chọn chế độ:");
            }
            sendHello(mode);

            hudThread = new Thread(() -> {
                long prev = 0;
                while (sessionAlive.get() && appAlive.get()) {
                    try { Thread.sleep(1000); } catch (InterruptedException e) { break; }
                    long cur = decodedCount.get();
                    long fps = cur - prev;
                    prev = cur;
                    if (streaming) setHud(String.format("USB %d fps | dec %.2f ms | %s", fps, lastDecMs, activeCodecName));
                }
            }, "USBLinkHUD");
            hudThread.setDaemon(true);
            hudThread.start();

            long seqPts = 1;
            byte[] headerBuf = new byte[16];
            byte[] frameBuf = new byte[1024 * 1024];

            while (appAlive.get()) {
                int type = dis.readUnsignedByte();
                if (type == MSG_VIDEO_CONFIG) {
                    dis.readFully(headerBuf, 0, 7);
                    int w = getU16LE(headerBuf, 0);
                    int h = getU16LE(headerBuf, 2);
                    int fps = getU16LE(headerBuf, 4);
                    String mime = ((headerBuf[6] & 0xFF) == 1) ? "video/hevc" : "video/avc";
                    Log.i(TAG, "VIDEO_CONFIG " + w + "x" + h + "@" + fps + " " + mime);

                    Surface surf;
                    synchronized (surfaceLock) {
                        long deadline = System.currentTimeMillis() + 5000;
                        while ((currentSurface == null || !currentSurface.isValid())
                                && appAlive.get() && System.currentTimeMillis() < deadline) {
                            surfaceLock.wait(200);
                        }
                        surf = currentSurface;
                    }
                    if (surf == null || !surf.isValid()) {
                        Log.w(TAG, "No valid surface, ending session");
                        break;
                    }
                    if (codec != null) {
                        sessionAlive.set(false);
                        if (drainThread != null) drainThread.join(500);
                        try { codec.stop(); } catch (Exception ignored) {}
                        codec.release();
                        sessionAlive.set(true);
                    }
                    codec = createLowLatencyDecoder(w, h, fps, mime, surf);
                    final MediaCodec activeCodec = codec;
                    drainThread = new Thread(() -> drainLoop(activeCodec, sessionAlive), "USBLinkDrain");
                    drainThread.setDaemon(true);
                    drainThread.start();
                    streaming = true;
                    preparing = false;
                    showStream(w, h);
                } else if (type == MSG_VIDEO_FRAME) {
                    dis.readFully(headerBuf, 0, 16);
                    long capTs = getI64LE(headerBuf, 0);
                    int len = getI32LE(headerBuf, 12);
                    if (len < 0 || len > 16 * 1024 * 1024) {
                        Log.e(TAG, "Invalid frame length: " + len);
                        break;
                    }
                    if (len > frameBuf.length) frameBuf = new byte[len];
                    dis.readFully(frameBuf, 0, len);

                    if (codec != null) {
                        int inIdx = codec.dequeueInputBuffer(20000);
                        ByteBuffer inBuf = inIdx >= 0 ? codec.getInputBuffer(inIdx) : null;
                        if (inBuf != null && inBuf.capacity() >= len) {
                            inBuf.clear();
                            inBuf.put(frameBuf, 0, len);
                            long pts = seqPts++;
                            int slot = (int) (pts & 1023L);
                            metaCapTs[slot] = capTs;
                            metaSubNs[slot] = System.nanoTime();
                            codec.queueInputBuffer(inIdx, 0, len, pts, 0);
                        } else {
                            // Frame dropped: the next P-frames would be garbage, ask for a keyframe.
                            if (inIdx >= 0) codec.queueInputBuffer(inIdx, 0, 0, 0, 0);
                            requestIdr();
                        }
                    }
                } else if (type == MSG_PING) {
                    dis.readFully(headerBuf, 0, 8);
                    byte[] pong = new byte[9];
                    pong[0] = MSG_PONG;
                    System.arraycopy(headerBuf, 0, pong, 1, 8);
                    sendPacket(pong, 9);
                } else if (type == MSG_MODE) {
                    int m = dis.readUnsignedByte();
                    if (m > 0) currentMode = m;
                } else if (type == MSG_STATUS) {
                    int n = dis.readUnsignedByte() | (dis.readUnsignedByte() << 8);
                    byte[] txt = new byte[n];
                    dis.readFully(txt);
                    String s = new String(txt, StandardCharsets.UTF_8);
                    if (s.startsWith("!")) {           // "!" = preparation failed, back to menu
                        preparing = false;
                        s = s.substring(1);
                    }
                    setStatus(s);
                } else {
                    Log.e(TAG, "Unknown message type: " + type);
                    break;
                }
            }
        } catch (Exception e) {
            Log.i(TAG, "Session ended: " + e.getMessage());
        } finally {
            boolean wasStreaming = streaming;
            streaming = false;
            preparing = false;
            sessionAlive.set(false);
            activeOut = null;
            activeClient = null;
            try { if (drainThread != null) drainThread.join(500); } catch (InterruptedException ignored) {}
            try { if (hudThread != null) hudThread.join(300); } catch (InterruptedException ignored) {}
            if (codec != null) {
                try { codec.stop(); } catch (Exception ignored) {}
                try { codec.release(); } catch (Exception ignored) {}
            }
            try { client.close(); } catch (IOException ignored) {}
            showMenu();
            if (wasStreaming && !userEnded && visible && appAlive.get()) {
                // Link dropped (cable wiggle, PC side restart): reconnect into the same mode.
                pendingMode.set(currentMode);
                setStatus("Mất kết nối USB, đang tự nối lại…");
            } else {
                setStatus(wasStreaming ? "Đã dừng. Đang chờ máy tính…" : "Đang chờ máy tính… (cắm cáp USB)");
            }
        }
    }

    private void drainLoop(MediaCodec codec, AtomicBoolean sessionAlive) {
        Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_DISPLAY);
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        byte[] ack = new byte[13];
        ack[0] = MSG_FRAME_ACK;
        while (sessionAlive.get() && appAlive.get()) {
            try {
                int outIdx = codec.dequeueOutputBuffer(info, 10000);
                if (outIdx >= 0) {
                    long pts = info.presentationTimeUs;
                    if (info.size == 0 && pts == 0) {
                        codec.releaseOutputBuffer(outIdx, false);
                        continue;
                    }
                    int slot = (int) (pts & 1023L);
                    long capTs = metaCapTs[slot];
                    long subNs = metaSubNs[slot];
                    int decUs = (int) Math.max(0L, (System.nanoTime() - subNs) / 1000L);
                    codec.releaseOutputBuffer(outIdx, true);
                    decodedCount.incrementAndGet();
                    lastDecMs = decUs / 1000.0;
                    if (capTs > 0) {
                        putI64LE(ack, 1, capTs);
                        putI32LE(ack, 9, decUs);
                        sendPacket(ack, 13);
                    }
                }
            } catch (IllegalStateException e) {
                break;
            }
        }
    }
}
