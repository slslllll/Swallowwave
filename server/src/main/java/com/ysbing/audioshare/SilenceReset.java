package com.ysbing.audioshare;

import java.nio.ByteBuffer;
import java.util.ArrayDeque;

final class SilenceReset {
    static final int QUIET_MS = 50;
    // A paused Windows loopback can still carry PCM dither. PCM16 values within
    // this range are at least 66 dB below full scale.
    private static final int QUIET_PEAK = 16;
    private static final class Skip {
        final long boundary;
        long frames;

        Skip(long boundary, int frames) {
            this.boundary = boundary;
            this.frames = frames;
        }
    }

    private final int thresholdFrames;
    private final ArrayDeque<Skip> pending = new ArrayDeque<>();
    private int silentFrames;
    private long skippedFrames;

    SilenceReset(int sampleRate) {
        thresholdFrames = Math.max(1, sampleRate * QUIET_MS / 1000);
    }

    boolean observe(ByteBuffer pcm, int start, int bytes, int frameBytes) {
        int quietEnd = start + leadingZeroBytes(pcm, start, bytes, frameBytes);
        while (quietEnd < bytes && quietFrame(pcm, quietEnd, frameBytes)) quietEnd += frameBytes;
        boolean wasQuiet = isConfirmed();
        silentFrames = Math.min(thresholdFrames, silentFrames + (quietEnd - start) / frameBytes);
        boolean confirmed = !wasQuiet && isConfirmed();
        if (quietEnd < bytes) {
            int tail = bytes;
            while (tail > quietEnd && quietFrame(pcm, tail - frameBytes, frameBytes)) {
                tail -= frameBytes;
            }
            silentFrames = (bytes - tail) / frameBytes;
        }
        return confirmed;
    }

    boolean observeGap() {
        boolean wasQuiet = isConfirmed();
        silentFrames = thresholdFrames;
        return !wasQuiet;
    }

    static int leadingZeroBytes(ByteBuffer pcm, int start, int bytes, int frameBytes) {
        int offset = start;
        while (offset + 8 <= bytes && pcm.getLong(offset) == 0) offset += 8;
        while (offset < bytes && zeroFrame(pcm, offset, frameBytes)) offset += frameBytes;
        return offset - start;
    }

    private static boolean zeroFrame(ByteBuffer pcm, int offset, int frameBytes) {
        return frameBytes == 4 ? pcm.getInt(offset) == 0 : pcm.getShort(offset) == 0;
    }

    private static boolean quietFrame(ByteBuffer pcm, int offset, int frameBytes) {
        return Math.abs((int) pcm.getShort(offset)) <= QUIET_PEAK
                && (frameBytes == 2 || Math.abs((int) pcm.getShort(offset + 2)) <= QUIET_PEAK);
    }

    boolean isConfirmed() { return silentFrames >= thresholdFrames; }

    void skip(long submittedFrames, int frames) {
        Skip last = pending.peekLast();
        if (last != null && last.boundary == submittedFrames) last.frames += frames;
        else pending.addLast(new Skip(submittedFrames, frames));
    }

    long sourceFrames(long playedFrames) {
        while (!pending.isEmpty() && pending.peekFirst().boundary < playedFrames) {
            skippedFrames += pending.removeFirst().frames;
        }
        return playedFrames + skippedFrames;
    }
}
