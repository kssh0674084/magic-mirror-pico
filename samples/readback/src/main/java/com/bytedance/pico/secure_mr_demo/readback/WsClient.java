package com.bytedance.pico.secure_mr_demo.readback;

import android.util.Log;

/**
 * Owns the WebSocket connection to the streaming server and forwards every
 * frame to native code. Native code drives the protocol (start/frame_meta/ping),
 * this class only does transport.
 */
public final class WsClient {
    private static final String TAG = "WsClient";
    private static final long RECONNECT_DELAY_MS = 1500;

    private static SimpleWebSocket socket;
    private static boolean running;
    private static volatile boolean stopped;

    private static native String nativeServerUrl();

    private static native void nativeOnOpen();

    private static native void nativeOnText(String text);

    private static native void nativeOnBinary(byte[] data);

    private static native void nativeOnClosed(String reason);

    private WsClient() {
    }

    public static void start() {
        synchronized (WsClient.class) {
            if (running) return;
            running = true;
            stopped = false;
        }
        new Thread(WsClient::runLoop, "ws-client").start();
    }

    public static void stop() {
        SimpleWebSocket current;
        synchronized (WsClient.class) {
            stopped = true;
            running = false;
            current = socket;
            socket = null;
        }
        if (current != null) current.close();
    }

    /** Drops the active socket so the run loop reconnects with the (possibly new) URL. */
    public static void reconnectNow() {
        SimpleWebSocket current = current();
        if (current != null) current.close();
    }

    public static void sendText(String text) {
        SimpleWebSocket current = current();
        if (current == null) {
            Log.w(TAG, "sendText dropped, socket not ready");
            return;
        }
        try {
            current.sendText(text);
        } catch (Throwable e) {
            Log.w(TAG, "sendText failed: " + e);
            current.close();
        }
    }

    public static void sendBinary(byte[] data) {
        SimpleWebSocket current = current();
        if (current == null) return;
        try {
            current.sendBinary(data);
        } catch (Throwable e) {
            Log.w(TAG, "sendBinary(" + data.length + ") failed: " + e);
            current.close();
        }
    }

    private static SimpleWebSocket current() {
        synchronized (WsClient.class) {
            return socket;
        }
    }

    private static void runLoop() {
        while (!stopped) {
            String url = nativeServerUrl();
            Log.i(TAG, "connecting to " + url);
            SimpleWebSocket candidate = new SimpleWebSocket(url, new SimpleWebSocket.Listener() {
                @Override
                public void onOpen() {
                    nativeOnOpen();
                }

                @Override
                public void onText(String text) {
                    nativeOnText(text);
                }

                @Override
                public void onBinary(byte[] data) {
                    nativeOnBinary(data);
                }
            });
            synchronized (WsClient.class) {
                socket = candidate;
            }
            try {
                candidate.connect();
            } catch (Throwable e) {
                Log.w(TAG, "connection ended: " + e);
            }
            String reason = "disconnected";
            try {
                nativeOnClosed(reason);
            } catch (Throwable e) {
                Log.w(TAG, "onClosed failed: " + e);
            }
            synchronized (WsClient.class) {
                if (socket == candidate) socket = null;
            }
            if (stopped) break;
            try {
                Thread.sleep(RECONNECT_DELAY_MS);
            } catch (InterruptedException ignored) {
                break;
            }
        }
        Log.i(TAG, "client thread stopped");
    }
}
