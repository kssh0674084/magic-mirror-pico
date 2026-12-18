package com.bytedance.pico.secure_mr_demo.readback;

import android.util.Log;

import java.io.BufferedOutputStream;
import java.io.ByteArrayOutputStream;
import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.net.URI;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.SecureRandom;
import java.security.cert.X509Certificate;
import java.util.Base64;
import java.util.HashMap;
import java.util.Locale;
import java.util.Map;

import javax.net.ssl.SSLContext;
import javax.net.ssl.SSLSocket;
import javax.net.ssl.SSLSocketFactory;
import javax.net.ssl.TrustManager;
import javax.net.ssl.X509TrustManager;

/**
 * Minimal RFC 6455 WebSocket client written from scratch (no third-party libraries).
 *
 * Supported: client-side handshake, client masking, text/binary frames, fragmentation,
 * ping/pong and close. TLS is accepted with a trust-all manager because the sample server
 * uses a self-signed CA.
 */
final class SimpleWebSocket {
    private static final String TAG = "SimpleWebSocket";
    private static final String GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    private static final int MAX_FRAME_BYTES = 8 * 1024 * 1024;

    interface Listener {
        void onOpen();

        void onText(String text);

        void onBinary(byte[] data);
    }

    private final String host;
    private final String path;
    private final int port;
    private final boolean tls;
    private final Listener listener;
    private final SecureRandom random = new SecureRandom();

    private Socket socket;
    private InputStream in;
    private OutputStream out;
    private volatile boolean closed;

    SimpleWebSocket(String url, Listener listener) {
        URI uri = URI.create(url.trim());
        String scheme = uri.getScheme() == null ? "ws" : uri.getScheme().toLowerCase(Locale.US);
        this.tls = "wss".equals(scheme) || "https".equals(scheme);
        this.host = uri.getHost();
        this.port = uri.getPort() > 0 ? uri.getPort() : (this.tls ? 443 : 80);
        String p = uri.getPath();
        this.path = (p == null || p.isEmpty()) ? "/" : p;
        this.listener = listener;
    }

    /** Connects, performs the handshake and then blocks reading frames until the socket dies. */
    void connect() throws IOException {
        Socket raw = tls ? trustAllFactory().createSocket() : new Socket();
        socket = raw;
        raw.connect(new InetSocketAddress(host, port), 5000);
        raw.setTcpNoDelay(true);
        if (raw instanceof SSLSocket) {
            ((SSLSocket) raw).startHandshake();
        }
        in = raw.getInputStream();
        out = new BufferedOutputStream(raw.getOutputStream(), 1 << 16);

        String key = newKey();
        String request = "GET " + path + " HTTP/1.1\r\n"
                + "Host: " + host + ":" + port + "\r\n"
                + "Upgrade: websocket\r\n"
                + "Connection: Upgrade\r\n"
                + "Sec-WebSocket-Key: " + key + "\r\n"
                + "Sec-WebSocket-Version: 13\r\n\r\n";
        out.write(request.getBytes(StandardCharsets.US_ASCII));
        out.flush();

        Map<String, String> headers = readHeaders();
        String status = headers.get("");
        if (status == null || !status.contains("101")) {
            throw new IOException("handshake rejected: " + status);
        }
        String accept = headers.get("sec-websocket-accept");
        if (accept == null || !accept.equals(acceptFor(key))) {
            throw new IOException("bad Sec-WebSocket-Accept: " + accept);
        }
        Log.i(TAG, "connected to " + (tls ? "wss" : "ws") + "://" + host + ":" + port + path);
        listener.onOpen();
        readLoop();
    }

    synchronized void sendText(String text) throws IOException {
        writeFrame(0x1, text.getBytes(StandardCharsets.UTF_8), true);
    }

    synchronized void sendBinary(byte[] data) throws IOException {
        writeFrame(0x2, data, true);
    }

    synchronized void close() {
        if (socket == null) {
            closed = true;
            return;
        }
        if (!closed) {
            try {
                writeFrame(0x8, new byte[]{0x03, (byte) 0xE8}, false);
            } catch (IOException ignored) {
            }
        }
        closed = true;
        try {
            socket.close();
        } catch (IOException ignored) {
        }
    }

    boolean isClosed() {
        return closed;
    }

    // ---------------------------------------------------------------- reading

    private void readLoop() throws IOException {
        ByteArrayOutputStream fragment = new ByteArrayOutputStream();
        int fragmentOpcode = 0;
        while (!closed) {
            int b0 = in.read();
            if (b0 < 0) throw new EOFException("peer closed the connection");
            int b1 = in.read();
            if (b1 < 0) throw new EOFException("peer closed the connection");
            boolean fin = (b0 & 0x80) != 0;
            int opcode = b0 & 0x0F;
            boolean masked = (b1 & 0x80) != 0;
            long len = b1 & 0x7F;
            if (len == 126) {
                len = readUInt(2);
            } else if (len == 127) {
                len = readUInt(8);
            }
            if (len < 0 || len > MAX_FRAME_BYTES) throw new IOException("frame too large: " + len);
            byte[] mask = null;
            if (masked) {
                mask = new byte[4];
                readFully(mask, 4);
            }
            byte[] payload = new byte[(int) len];
            readFully(payload, payload.length);
            if (mask != null) {
                for (int i = 0; i < payload.length; i++) payload[i] ^= mask[i & 3];
            }

            if (opcode == 0x8) {
                close();
                return;
            }
            if (opcode == 0x9) {
                synchronized (this) {
                    writeFrame(0xA, payload, false);
                }
                continue;
            }
            if (opcode == 0xA) continue;

            if (opcode == 0x0) {
                if (fragmentOpcode == 0) continue;  // stray continuation
            } else {
                fragmentOpcode = opcode;
                fragment.reset();
            }
            fragment.write(payload, 0, payload.length);
            if (!fin) continue;

            byte[] message = fragment.toByteArray();
            int messageOpcode = fragmentOpcode;
            fragment.reset();
            fragmentOpcode = 0;
            if (messageOpcode == 0x1) {
                listener.onText(new String(message, StandardCharsets.UTF_8));
            } else if (messageOpcode == 0x2) {
                listener.onBinary(message);
            }
        }
    }

    private Map<String, String> readHeaders() throws IOException {
        Map<String, String> headers = new HashMap<>();
        ByteArrayOutputStream line = new ByteArrayOutputStream();
        String status = null;
        while (true) {
            int b = in.read();
            if (b < 0) throw new EOFException("connection closed during handshake");
            if (b == '\r') continue;
            if (b == '\n') {
                String text = line.toString("UTF-8");
                line.reset();
                if (text.isEmpty()) {
                    // Empty line terminates the header block; anything after it is frame data.
                    break;
                }
                if (status == null) {
                    status = text;
                    headers.put("", text);
                } else {
                    int colon = text.indexOf(':');
                    if (colon > 0) {
                        headers.put(text.substring(0, colon).trim().toLowerCase(Locale.US),
                                text.substring(colon + 1).trim());
                    }
                }
                continue;
            }
            line.write(b);
        }
        return headers;
    }

    private long readUInt(int bytes) throws IOException {
        long value = 0;
        for (int i = 0; i < bytes; i++) {
            int b = in.read();
            if (b < 0) throw new EOFException("connection closed");
            value = (value << 8) | (b & 0xFFL);
        }
        return value;
    }

    private void readFully(byte[] dst, int len) throws IOException {
        int off = 0;
        while (off < len) {
            int n = in.read(dst, off, len - off);
            if (n < 0) throw new EOFException("connection closed");
            off += n;
        }
    }

    // ---------------------------------------------------------------- writing

    private void writeFrame(int opcode, byte[] payload, boolean checkClosed) throws IOException {
        if (checkClosed && (closed || out == null)) throw new IOException("socket closed");
        int len = payload.length;
        int extra = len < 126 ? 0 : (len < 65536 ? 2 : 8);
        byte[] head = new byte[6 + extra];
        head[0] = (byte) (0x80 | opcode);
        if (extra == 0) {
            head[1] = (byte) (0x80 | len);
        } else if (extra == 2) {
            head[1] = (byte) (0x80 | 126);
            head[2] = (byte) (len >>> 8);
            head[3] = (byte) len;
        } else {
            head[1] = (byte) (0x80 | 127);
            for (int i = 0; i < 8; i++) head[2 + i] = (byte) (((long) len) >>> (8 * (7 - i)));
        }
        byte[] mask = new byte[4];
        random.nextBytes(mask);
        System.arraycopy(mask, 0, head, 2 + extra, 4);
        byte[] body = payload;
        if (len > 0) {
            body = new byte[len];
            for (int i = 0; i < len; i++) body[i] = (byte) (payload[i] ^ mask[i & 3]);
        }
        out.write(head);
        if (len > 0) out.write(body);
        out.flush();
    }

    // ---------------------------------------------------------------- helpers

    private String newKey() {
        byte[] nonce = new byte[16];
        random.nextBytes(nonce);
        return Base64.getEncoder().encodeToString(nonce);
    }

    private static String acceptFor(String key) {
        try {
            MessageDigest sha1 = MessageDigest.getInstance("SHA-1");
            byte[] digest = sha1.digest((key + GUID).getBytes(StandardCharsets.US_ASCII));
            return Base64.getEncoder().encodeToString(digest);
        } catch (Exception e) {
            throw new IllegalStateException("SHA-1 unavailable", e);
        }
    }

    private static SSLSocketFactory trustAllFactory() throws IOException {
        try {
            TrustManager[] managers = new TrustManager[]{new X509TrustManager() {
                @Override
                public void checkClientTrusted(X509Certificate[] chain, String authType) {
                }

                @Override
                public void checkServerTrusted(X509Certificate[] chain, String authType) {
                }

                @Override
                public X509Certificate[] getAcceptedIssuers() {
                    return new X509Certificate[0];
                }
            }};
            SSLContext context = SSLContext.getInstance("TLS");
            context.init(null, managers, new SecureRandom());
            return context.getSocketFactory();
        } catch (Exception e) {
            throw new IOException("TLS init failed", e);
        }
    }
}
