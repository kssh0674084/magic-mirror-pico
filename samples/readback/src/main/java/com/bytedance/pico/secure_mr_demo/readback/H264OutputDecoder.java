package com.bytedance.pico.secure_mr_demo.readback;

import android.media.Image;
import android.media.MediaCodec;
import android.media.MediaFormat;

import java.nio.ByteBuffer;

/**
 * Hardware H264 decoder for the server output stream (MediaCodec video/avc).
 *
 * decode() queues one access unit and returns the RGB24 frame the decoder produced, or null
 * while the decoder is warming up / when no output is ready yet. The returned array is reused
 * across calls and must be copied before the next decode().
 */
public final class H264OutputDecoder {
    private static MediaCodec codec;
    private static int width;
    private static int height;
    private static byte[] rgbOut;
    private static boolean waitKey = true;
    private static final MediaCodec.BufferInfo bufferInfo = new MediaCodec.BufferInfo();

    private static void release() {
        if (codec != null) {
            try {
                codec.stop();
            } catch (Throwable ignored) {
            }
            try {
                codec.release();
            } catch (Throwable ignored) {
            }
            codec = null;
        }
        waitKey = true;
    }

    public static synchronized void reset() {
        release();
        rgbOut = null;
    }

    public static synchronized byte[] decode(byte[] chunk, int w, int h, boolean key) {
        if (chunk == null || chunk.length == 0) return null;
        try {
            if (codec == null) {
                width = w > 0 ? w : 1272;
                height = h > 0 ? h : 720;
                MediaFormat format = MediaFormat.createVideoFormat("video/avc", width, height);
                format.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 1024 * 1024);
                codec = MediaCodec.createDecoderByType("video/avc");
                codec.configure(format, null, null, 0);
                codec.start();
                waitKey = true;
                rgbOut = new byte[width * height * 3];
            }
            if (waitKey && !key) return null;
            waitKey = false;

            int inIndex = codec.dequeueInputBuffer(2000);
            if (inIndex < 0) return null;
            ByteBuffer inBuf = codec.getInputBuffer(inIndex);
            if (inBuf == null || inBuf.capacity() < chunk.length) {
                codec.queueInputBuffer(inIndex, 0, 0, 0, 0);
                return null;
            }
            inBuf.clear();
            inBuf.put(chunk);
            codec.queueInputBuffer(inIndex, 0, chunk.length, 0,
                    key ? MediaCodec.BUFFER_FLAG_KEY_FRAME : 0);

            long deadline = System.currentTimeMillis() + 25;
            while (System.currentTimeMillis() < deadline) {
                int outIndex = codec.dequeueOutputBuffer(bufferInfo, 2000);
                if (outIndex == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) continue;
                if (outIndex == MediaCodec.INFO_TRY_AGAIN_LATER) continue;
                if (outIndex < 0) continue;
                if ((bufferInfo.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0) {
                    codec.releaseOutputBuffer(outIndex, false);
                    continue;
                }
                byte[] result = null;
                Image image = codec.getOutputImage(outIndex);
                if (image != null) {
                    try {
                        int cw = image.getWidth();
                        int ch = image.getHeight();
                        if (rgbOut == null || rgbOut.length != cw * ch * 3) {
                            rgbOut = new byte[cw * ch * 3];
                        }
                        Image.Plane[] planes = image.getPlanes();
                        nativeYuv420ToRgb(
                                planes[0].getBuffer(), planes[1].getBuffer(), planes[2].getBuffer(),
                                planes[0].getRowStride(), planes[0].getPixelStride(),
                                planes[1].getRowStride(), planes[1].getPixelStride(),
                                planes[2].getRowStride(), planes[2].getPixelStride(),
                                cw, ch, rgbOut);
                        result = rgbOut;
                    } finally {
                        image.close();
                    }
                }
                codec.releaseOutputBuffer(outIndex, false);
                if (result != null) return result;
            }
            return null;
        } catch (Throwable t) {
            release();
            return null;
        }
    }

    private static native void nativeYuv420ToRgb(
            ByteBuffer y, ByteBuffer u, ByteBuffer v,
            int yRowStride, int yPixelStride,
            int uRowStride, int uPixelStride,
            int vRowStride, int vPixelStride,
            int width, int height, byte[] outRgb);
}
