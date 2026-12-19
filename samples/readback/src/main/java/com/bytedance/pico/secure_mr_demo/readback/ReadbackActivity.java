package com.bytedance.pico.secure_mr_demo.readback;

import android.Manifest;
import android.app.NativeActivity;
import android.content.pm.PackageManager;
import android.os.Bundle;
import android.os.PowerManager;
import android.view.WindowManager;

public class ReadbackActivity extends NativeActivity {
    static {
        System.loadLibrary("readback");
    }

    private static final int REQ_CAMERA = 1001;
    private static final String WAKE_LOCK_TAG = "readback:streaming";

    private PowerManager.WakeLock wakeLock;
    /**
     * This Activity requires the camera permission because the sample accesses
     * camera input for VST image readback purposes.
     *
     * The SPATIAL_DATA permission is not required for this sample, but may be
     * required for other readback use cases.
     */
    public void requestCameraFromNative() {
        if (checkSelfPermission(android.Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(new String[]{android.Manifest.permission.CAMERA}, REQ_CAMERA);
        } 
        else
        {
            nativeSetPermission(android.Manifest.permission.CAMERA, true);
        }
    }

    @Override
    public void onRequestPermissionsResult(int rc, String[] perms, int[] grants) {
        super.onRequestPermissionsResult(rc, perms, grants);
        for (int i = 0; i < perms.length; i++)
        {
            if (perms[i].equals(android.Manifest.permission.CAMERA))
                nativeSetPermission(perms[i], grants[i] == PackageManager.PERMISSION_GRANTED);
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        // Keep the panels on for as long as this app is in front.
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        // Give native code the files dir before the WebSocket thread reads the saved server URL.
        nativeInitStorage(getFilesDir().getAbsolutePath());
        // Streaming client is independent of the camera permission, start it as early as possible.
        WsClient.start();
    }

    @Override
    protected void onResume() {
        super.onResume();
        if (wakeLock == null) {
            PowerManager powerManager = (PowerManager) getSystemService(POWER_SERVICE);
            if (powerManager != null) {
                wakeLock = powerManager.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, WAKE_LOCK_TAG);
                wakeLock.setReferenceCounted(false);
            }
        }
        if (wakeLock != null && !wakeLock.isHeld()) {
            wakeLock.acquire();
        }
    }

    @Override
    protected void onPause() {
        if (wakeLock != null && wakeLock.isHeld()) {
            wakeLock.release();
        }
        super.onPause();
    }

    @Override
    protected void onDestroy() {
        WsClient.stop();
        if (wakeLock != null && wakeLock.isHeld()) {
            wakeLock.release();
        }
        wakeLock = null;
        super.onDestroy();
    }

    /**
     * Decodes a JPEG frame of the server output stream with the platform decoder (much faster
     * than the software stb_image decoder used as a fallback in native code).
     */
    public static android.graphics.Bitmap decodeJpegFrame(byte[] data) {
        try {
            return android.graphics.BitmapFactory.decodeByteArray(data, 0, data.length);
        } catch (Throwable t) {
            return null;
        }
    }

    public native void nativeSetPermission(String permission, boolean granted);

    private static native void nativeInitStorage(String filesDir);
}
