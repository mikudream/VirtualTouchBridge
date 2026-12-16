import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.PixelFormat;
import android.graphics.PorterDuff;
import android.os.Looper;
import android.view.Surface;
import android.view.SurfaceControl;

import java.io.File;
import java.io.FileOutputStream;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.InetAddress;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

public class VTouchCursor {
    private static final Object LOCK = new Object();

    private static int size = 36;
    private static int half = 18;
    private static volatile boolean running = true;
    private static boolean currentPressed = false;
    private static boolean visible = false;
    private static double lastSx = 0.5;
    private static double lastSy = 0.5;
    private static String lastDisplaySig = "";
    private static String lastMainGeometrySig = "";
    private static final String DUMPSYS_DISPLAY_CACHE =
            "/data/local/tmp/vtouch_dumpsys_display.cache";
    private static String rotationFilePath = "";
    private static int lastRotationWritten = -1;
    private static volatile List<DisplayTarget> lastDisplayTargets = null;

    private static Method setLayerStackMethod = null;
    private static Method setTrustedOverlayMethod = null;
    private static Object displayManagerGlobal = null;
    private static Method getDisplayIdsMethod = null;
    private static Method getDisplayInfoMethod = null;
    private static Field infoDisplayIdField = null;
    private static Field infoLayerStackField = null;
    private static Field infoLogicalWidthField = null;
    private static Field infoLogicalHeightField = null;
    private static Field infoRotationField = null;
    private static Field infoTypeField = null;
    private static Field infoStateField = null;
    private static long lastDisplayWarnMs = 0L;

    static class DisplayTarget {
        final int displayId;
        final int layerStack;
        final int width;
        final int height;
        final int rotation;
        final int type;
        final int state;

        DisplayTarget(int displayId, int layerStack, int width, int height, int rotation,
                      int type, int state) {
            this.displayId = displayId;
            this.layerStack = layerStack;
            this.width = width;
            this.height = height;
            this.rotation = rotation;
            this.type = type;
            this.state = state;
        }
    }

    static class CursorLayer {
        final int layerStack;
        int width;
        int height;
        SurfaceControl sc;
        Surface surface;

        CursorLayer(int layerStack, int width, int height) {
            this.layerStack = layerStack;
            this.width = width;
            this.height = height;
        }
    }

    private static final Map<Integer, CursorLayer> layers = new LinkedHashMap<>();

    static {
        try {
            setLayerStackMethod = SurfaceControl.Transaction.class.getDeclaredMethod(
                    "setLayerStack", SurfaceControl.class, int.class);
            setLayerStackMethod.setAccessible(true);
        } catch (Throwable t) {
            System.out.println("WARN setLayerStack reflect failed: " + t);
        }
        try {
            setTrustedOverlayMethod = SurfaceControl.Transaction.class.getDeclaredMethod(
                    "setTrustedOverlay", SurfaceControl.class, boolean.class);
            setTrustedOverlayMethod.setAccessible(true);
        } catch (Throwable ignored) {
        }
    }

    private static void applyHiddenFlags(SurfaceControl.Transaction tx, SurfaceControl target, int layerStack) {
        if (setLayerStackMethod != null) {
            try {
                setLayerStackMethod.invoke(tx, target, layerStack);
            } catch (Throwable t) {
                System.out.println("WARN setLayerStack invoke failed stack=" + layerStack + ": " + t);
            }
        }
        if (setTrustedOverlayMethod != null) {
            try {
                setTrustedOverlayMethod.invoke(tx, target, true);
            } catch (Throwable ignored) {
            }
        }
    }

    /*
     * Use DisplayManagerGlobal.getDisplayIds()/getDisplayInfo() directly.
     * The old implementation spawned "timeout 2 dumpsys SurfaceFlinger" every
     * 1.5 s (and another "--list" dump every 3 s). Those full dumps are very
     * expensive, keep a SurfaceFlinger worker busy, and were also run by the
     * daemon for auto-rotation. On this device they caused sustained CPU load
     * and binder/display lock contention; removing them is mandatory.
     */
    private static synchronized boolean initDisplayApi() {
        if (displayManagerGlobal != null) return true;
        try {
            Class<?> g = Class.forName("android.hardware.display.DisplayManagerGlobal");
            Method gi = g.getDeclaredMethod("getInstance");
            gi.setAccessible(true);
            Object gm = gi.invoke(null);

            Method ids = g.getDeclaredMethod("getDisplayIds");
            ids.setAccessible(true);
            Method info = g.getDeclaredMethod("getDisplayInfo", int.class);
            info.setAccessible(true);

            Class<?> di = Class.forName("android.view.DisplayInfo");
            Field fId = di.getDeclaredField("displayId");
            Field fStack = di.getDeclaredField("layerStack");
            Field fW = di.getDeclaredField("logicalWidth");
            Field fH = di.getDeclaredField("logicalHeight");
            Field fRot = di.getDeclaredField("rotation");
            Field fType = di.getDeclaredField("type");
            Field fState = di.getDeclaredField("state");
            Field[] fields = new Field[] { fId, fStack, fW, fH, fRot, fType, fState };
            for (Field f : fields) {
                f.setAccessible(true);
            }

            infoDisplayIdField = fId;
            infoLayerStackField = fStack;
            infoLogicalWidthField = fW;
            infoLogicalHeightField = fH;
            infoRotationField = fRot;
            infoTypeField = fType;
            infoStateField = fState;
            getDisplayIdsMethod = ids;
            getDisplayInfoMethod = info;
            displayManagerGlobal = gm;
            return true;
        } catch (Throwable t) {
            long now = System.currentTimeMillis();
            if (now - lastDisplayWarnMs >= 10000L) {
                lastDisplayWarnMs = now;
                System.out.println("WARN display api init failed: " + t + " cause=" + t.getCause());
                System.out.flush();
            }
            return false;
        }
    }

    private static List<DisplayTarget> queryActiveDisplays() {
        LinkedHashMap<Integer, DisplayTarget> found = new LinkedHashMap<>();
        if (initDisplayApi()) {
            try {
                int[] ids = (int[]) getDisplayIdsMethod.invoke(displayManagerGlobal);
                if (ids != null) {
                    for (int id : ids) {
                        try {
                            Object info = getDisplayInfoMethod.invoke(displayManagerGlobal, id);
                            if (info == null) continue;
                            int displayId = infoDisplayIdField.getInt(info);
                            int layerStack = infoLayerStackField.getInt(info);
                            int w = infoLogicalWidthField.getInt(info);
                            int h = infoLogicalHeightField.getInt(info);
                            int rotation = infoRotationField.getInt(info);
                            int type = infoTypeField.getInt(info);
                            int state = infoStateField.getInt(info);
                            if (layerStack >= 0 && w > 0 && h > 0) {
                                found.put(layerStack, new DisplayTarget(displayId, layerStack, w, h,
                                        rotation, type, state));
                            }
                        } catch (Throwable ignoredOne) {
                        }
                    }
                }
            } catch (Throwable t) {
                long now = System.currentTimeMillis();
                if (now - lastDisplayWarnMs >= 10000L) {
                    lastDisplayWarnMs = now;
                    System.out.println("WARN display api query failed: " + t + " cause=" + t.getCause());
                    System.out.flush();
                }
            }
        }

        if (found.isEmpty()) {
            if (lastDisplayTargets != null && !lastDisplayTargets.isEmpty()) {
                return new ArrayList<>(lastDisplayTargets);
            }
            found.put(0, new DisplayTarget(0, 0, 900, 1600, 0, 1, 2));
        } else {
            lastDisplayTargets = new ArrayList<>(found.values());
        }
        return new ArrayList<>(found.values());
    }

    /*
     * The dumpsys wrapper serves `/system/bin/dumpsys display` from this
     * cache. Drop it when geometry changes so the next script call refreshes
     * the real output once instead of polling DisplayManager continuously.
     * Called with LOCK held.
     */
    private static void invalidateDumpsysDisplayCacheLocked() {
        try {
            File cache = new File(DUMPSYS_DISPLAY_CACHE);
            if (cache.exists() && cache.delete()) {
                System.out.println("VTOUCH_CURSOR_DUMPSYS_CACHE invalidated");
                System.out.flush();
            }
        } catch (Throwable ignored) {
        }
    }

    /* Called with LOCK held. Publishes display 0's rotation for vtouch_daemon. */
    private static void updateRotationFileLocked(List<DisplayTarget> targets) {
        if (rotationFilePath == null || rotationFilePath.isEmpty()) return;
        for (DisplayTarget dt : targets) {
            if (dt.displayId != 0 || dt.rotation < 0 || dt.rotation > 3) continue;
            int deg = dt.rotation * 90;
            if (deg == lastRotationWritten) return;

            String text = Integer.toString(deg) + "\n";
            File tmp = new File(rotationFilePath + ".tmp");
            File dest = new File(rotationFilePath);
            try {
                try (FileOutputStream out = new FileOutputStream(tmp, false)) {
                    out.write(text.getBytes(StandardCharsets.US_ASCII));
                }
                if (!tmp.renameTo(dest)) {
                    try (FileOutputStream out = new FileOutputStream(dest, false)) {
                        out.write(text.getBytes(StandardCharsets.US_ASCII));
                    }
                }
                lastRotationWritten = deg;
                System.out.println("VTOUCH_CURSOR_ROTATION rot=" + deg);
                System.out.flush();
            } catch (Throwable t) {
                System.out.println("WARN rotation file write failed: " + t);
                System.out.flush();
            }
            return;
        }
    }

    private static void drawReticle(Surface surface, boolean pressed) {
        if (surface == null || !surface.isValid()) {
            return;
        }
        Canvas canvas = surface.lockCanvas(null);
        try {
            canvas.drawColor(Color.TRANSPARENT, PorterDuff.Mode.CLEAR);

            float cx = size * 0.5f;
            float cy = size * 0.5f;
            float r = size * 0.28f;
            float tickOut = size * 0.44f;
            float tickIn = size * 0.16f;

            Paint halo = new Paint(Paint.ANTI_ALIAS_FLAG);
            halo.setStyle(Paint.Style.STROKE);
            halo.setStrokeWidth(4.5f);
            halo.setColor(0xE0000000);

            Paint ring = new Paint(Paint.ANTI_ALIAS_FLAG);
            ring.setStyle(Paint.Style.STROKE);
            ring.setStrokeWidth(2.2f);
            ring.setColor(pressed ? 0xFFFF5252 : 0xFFFFFFFF);

            canvas.drawCircle(cx, cy, r, halo);
            canvas.drawLine(cx - tickOut, cy, cx - tickIn, cy, halo);
            canvas.drawLine(cx + tickIn, cy, cx + tickOut, cy, halo);
            canvas.drawLine(cx, cy - tickOut, cx, cy - tickIn, halo);
            canvas.drawLine(cx, cy + tickIn, cx, cy + tickOut, halo);

            canvas.drawCircle(cx, cy, r, ring);
            canvas.drawLine(cx - tickOut, cy, cx - tickIn, cy, ring);
            canvas.drawLine(cx + tickIn, cy, cx + tickOut, cy, ring);
            canvas.drawLine(cx, cy - tickOut, cx, cy - tickIn, ring);
            canvas.drawLine(cx, cy + tickIn, cx, cy + tickOut, ring);

            Paint dotHalo = new Paint(Paint.ANTI_ALIAS_FLAG);
            dotHalo.setStyle(Paint.Style.FILL);
            dotHalo.setColor(0xE0000000);
            canvas.drawCircle(cx, cy, 4.0f, dotHalo);

            Paint dot = new Paint(Paint.ANTI_ALIAS_FLAG);
            dot.setStyle(Paint.Style.FILL);
            dot.setColor(pressed ? 0xFFFF3D00 : 0xFF00E5FF);
            canvas.drawCircle(cx, cy, 2.6f, dot);
        } finally {
            surface.unlockCanvasAndPost(canvas);
        }
    }

    private static void releaseLayer(CursorLayer cl) {
        if (cl.surface != null) {
            try {
                cl.surface.release();
            } catch (Throwable ignored) {
            }
            cl.surface = null;
        }
        if (cl.sc != null) {
            try (SurfaceControl.Transaction tx = new SurfaceControl.Transaction()) {
                tx.setVisibility(cl.sc, false).reparent(cl.sc, null).apply();
            } catch (Throwable ignored) {
            }
            try {
                cl.sc.release();
            } catch (Throwable ignored) {
            }
            cl.sc = null;
        }
    }

    private static void releaseAllLayers() {
        for (CursorLayer cl : layers.values()) {
            releaseLayer(cl);
        }
        layers.clear();
        visible = false;
    }

    private static void buildLayer(CursorLayer cl, double sx, double sy, boolean pressed, boolean show) {
        releaseLayer(cl);
        cl.sc = new SurfaceControl.Builder()
                .setName("vtouch.cursor." + cl.layerStack)
                .setBufferSize(size, size)
                .setFormat(PixelFormat.RGBA_8888)
                .setOpaque(false)
                .setHidden(false)
                .build();
        cl.surface = new Surface(cl.sc);
        drawReticle(cl.surface, pressed);

        float px = (float) (sx * cl.width) - half;
        float py = (float) (sy * cl.height) - half;
        try (SurfaceControl.Transaction tx = new SurfaceControl.Transaction()) {
            applyHiddenFlags(tx, cl.sc, cl.layerStack);
            tx.setLayer(cl.sc, Integer.MAX_VALUE)
              .setPosition(cl.sc, px, py)
              .setVisibility(cl.sc, show)
              .apply();
        }
    }

    private static void syncDisplays(List<DisplayTarget> targets, boolean forceRecreate) {
        StringBuilder sig = new StringBuilder("[");
        StringBuilder mainGeometrySig = new StringBuilder("internal[");
        boolean firstMain = true;
        Map<Integer, DisplayTarget> targetMap = new LinkedHashMap<>();
        for (int i = 0; i < targets.size(); i++) {
            DisplayTarget dt = targets.get(i);
            targetMap.put(dt.layerStack, dt);
            // Include *all* active displays, including virtual mirrors such as
            // GameScrcpy. black_snow changes its capture-protection layer
            // behavior based on the display list from dumpsys; a cache that
            // predates a mirror appearing makes the Snow window disappear from
            // scrcpy (while still visible on the physical screen). Virtual
            // display changes are infrequent when mirroring is stable, so a
            // single cache refresh per change is acceptable.
            if (!firstMain) mainGeometrySig.append(',');
            firstMain = false;
            mainGeometrySig.append(dt.displayId).append(':').append(dt.layerStack)
                    .append(':').append(dt.width).append('x').append(dt.height)
                    .append('@').append(dt.rotation).append('#').append(dt.type)
                    .append('#').append(dt.state);
            if (i > 0) sig.append(", ");
            sig.append(dt.layerStack).append(':').append(dt.width).append('x').append(dt.height);
        }
        mainGeometrySig.append(']');
        sig.append(']');
        String sigStr = sig.toString();
        String mainSigStr = mainGeometrySig.toString();

        synchronized (LOCK) {
            updateRotationFileLocked(targets);
            if (!mainSigStr.equals(lastMainGeometrySig)) {
                lastMainGeometrySig = mainSigStr;
                invalidateDumpsysDisplayCacheLocked();
            }
            if (!sigStr.equals(lastDisplaySig)) {
                lastDisplaySig = sigStr;
                System.out.println("VTOUCH_CURSOR_DISPLAYS stacks=" + sigStr);
                System.out.flush();
            }

            Iterator<Map.Entry<Integer, CursorLayer>> it = layers.entrySet().iterator();
            while (it.hasNext()) {
                Map.Entry<Integer, CursorLayer> e = it.next();
                if (!targetMap.containsKey(e.getKey())) {
                    releaseLayer(e.getValue());
                    it.remove();
                }
            }

            for (DisplayTarget dt : targets) {
                CursorLayer cl = layers.get(dt.layerStack);
                if (cl == null) {
                    cl = new CursorLayer(dt.layerStack, dt.width, dt.height);
                    layers.put(dt.layerStack, cl);
                    buildLayer(cl, lastSx, lastSy, currentPressed, visible);
                } else {
                    boolean sizeChanged = (cl.width != dt.width || cl.height != dt.height);
                    cl.width = dt.width;
                    cl.height = dt.height;
                    if (forceRecreate || cl.sc == null || cl.surface == null || !cl.surface.isValid()) {
                        buildLayer(cl, lastSx, lastSy, currentPressed, visible);
                    } else if (sizeChanged && visible) {
                        float px = (float) (lastSx * cl.width) - half;
                        float py = (float) (lastSy * cl.height) - half;
                        try (SurfaceControl.Transaction tx = new SurfaceControl.Transaction()) {
                            tx.setPosition(cl.sc, px, py)
                              .setVisibility(cl.sc, true)
                              .apply();
                        }
                    }
                }
            }
        }
    }

    private static double clamp01(double v) {
        if (v < 0.0) return 0.0;
        if (v > 1.0) return 1.0;
        return v;
    }

    private static void moveOrShow(double sx, double sy, boolean pressed) {
        synchronized (LOCK) {
            lastSx = clamp01(sx);
            lastSy = clamp01(sy);
            boolean pressedChanged = (pressed != currentPressed);
            currentPressed = pressed;
            visible = true;

            if (layers.isEmpty()) {
                CursorLayer cl = new CursorLayer(0, 900, 1600);
                layers.put(0, cl);
                buildLayer(cl, lastSx, lastSy, currentPressed, true);
                return;
            }

            try (SurfaceControl.Transaction tx = new SurfaceControl.Transaction()) {
                for (CursorLayer cl : layers.values()) {
                    if (cl.sc == null || cl.surface == null || !cl.surface.isValid()) {
                        buildLayer(cl, lastSx, lastSy, currentPressed, true);
                        continue;
                    }
                    if (pressedChanged) {
                        drawReticle(cl.surface, currentPressed);
                    }
                    float px = (float) (lastSx * cl.width) - half;
                    float py = (float) (lastSy * cl.height) - half;
                    tx.setPosition(cl.sc, px, py)
                      .setVisibility(cl.sc, true);
                }
                tx.apply();
            }
        }
    }

    private static void retopAll(double sx, double sy, boolean pressed) {
        List<DisplayTarget> targets = queryActiveDisplays();
        synchronized (LOCK) {
            lastSx = clamp01(sx);
            lastSy = clamp01(sy);
            currentPressed = pressed;
            visible = true;
        }
        syncDisplays(targets, true);
    }

    private static void hideCursor() {
        synchronized (LOCK) {
            if (!visible) {
                return;
            }
            visible = false;
            try (SurfaceControl.Transaction tx = new SurfaceControl.Transaction()) {
                for (CursorLayer cl : layers.values()) {
                    if (cl.sc != null) {
                        tx.setVisibility(cl.sc, false);
                    }
                }
                tx.apply();
            }
        }
    }

    public static void main(String[] args) throws Exception {
        int port = 39394;
        for (int i = 0; i < args.length; i++) {
            if ("--port".equals(args[i]) && i + 1 < args.length) {
                port = Integer.parseInt(args[++i]);
            } else if ("--size".equals(args[i]) && i + 1 < args.length) {
                size = Integer.parseInt(args[++i]);
                if (size < 16) size = 16;
                if ((size & 1) != 0) size++;
                half = size / 2;
            } else if ("--rotation-file".equals(args[i]) && i + 1 < args.length) {
                rotationFilePath = args[++i];
            }
        }

        Looper.prepareMainLooper();
        syncDisplays(queryActiveDisplays(), true);

        Thread watcher = new Thread(() -> {
            while (running) {
                try {
                    Thread.sleep(1500);
                } catch (InterruptedException ignored) {
                }
                if (!running) break;
                try {
                    syncDisplays(queryActiveDisplays(), false);
                } catch (Throwable t) {
                    System.out.println("WARN display sync failed: " + t);
                    System.out.flush();
                }
            }
        }, "vtouch-display-watcher");
        watcher.setDaemon(true);
        watcher.start();

        DatagramSocket sock = new DatagramSocket(port, InetAddress.getByName("127.0.0.1"));
        System.out.println("VTOUCH_CURSOR_READY port=" + port + " size=" + size + " pid=" + android.os.Process.myPid());
        System.out.flush();

        byte[] buf = new byte[512];
        DatagramPacket pkt = new DatagramPacket(buf, buf.length);

        try {
            while (running) {
                sock.receive(pkt);
                String msg = new String(pkt.getData(), pkt.getOffset(), pkt.getLength(), StandardCharsets.UTF_8).trim();
                if (msg.isEmpty()) {
                    continue;
                }
                String[] parts = msg.split("\\s+");
                String cmd = parts[0];

                if ("Q".equals(cmd)) {
                    break;
                } else if ("H".equals(cmd)) {
                    hideCursor();
                } else if (("P".equals(cmd) || "T".equals(cmd)) && parts.length >= 3) {
                    double sx = Double.parseDouble(parts[1]);
                    double sy = Double.parseDouble(parts[2]);
                    boolean pressed = parts.length >= 4 && "1".equals(parts[3]);
                    if ("T".equals(cmd)) {
                        retopAll(sx, sy, pressed);
                    } else {
                        moveOrShow(sx, sy, pressed);
                    }
                }
            }
        } finally {
            running = false;
            synchronized (LOCK) {
                releaseAllLayers();
            }
            sock.close();
        }
    }
}
