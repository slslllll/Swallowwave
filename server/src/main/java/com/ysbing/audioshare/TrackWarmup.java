package com.ysbing.audioshare;

import java.io.IOException;
import java.nio.Buffer;
import java.nio.ByteBuffer;

/** Feeds local silence before the first source frame. All counters here are device frames. */
final class TrackWarmup {
    private static final long TIMEOUT = 3_000_000_000L;
    private static final long START_TIMEOUT = 500_000_000L;
    private final ByteBuffer silence;
    private final int frameBytes, cushion;
    private long expires, startDeadline, inputDeadline, lastAdvance;
    private int zeroFrames, lastHead;
    private boolean attempted, running;
    private String failureReason = "";

    TrackWarmup(int rate, int frameBytes) {
        this.frameBytes = frameBytes;
        // Legacy sinks may consume several bursts before the writer can refill.
        cushion = Math.max(1, rate * 65 / 1000);
        silence = ByteBuffer.allocateDirect(cushion * frameBytes);
    }

    void prepare(PcmOutput output, long now, boolean idle, boolean hasAudio) throws IOException {
        if (!attempted && idle && !hasAudio) {
            attempted = true;
            running = true;
            expires = now + TIMEOUT;
            startDeadline = now + START_TIMEOUT;
            fill(output, output.capacityFrames());
            output.play();
        }
        if (!running) return;
        int head = output.head();
        if (head > lastHead) {
            lastHead = head;
            lastAdvance = now;
        }
        boolean advanced = lastAdvance != 0;
        int pending = Math.max(0, zeroFrames - head);
        // Some legacy tracks report one burst early, then wait for the mixer to start.
        long progressTimeout = pending > cushion && !hasAudio ? 220_000_000L : 120_000_000L;
        boolean ready = advanced && now - lastAdvance <= progressTimeout;
        if (hasAudio) {
            if (!ready || pending == 0 || pending > cushion) cancel(output);
            return;
        }
        if (idle) inputDeadline = 0;
        else if (inputDeadline == 0) inputDeadline = now + 120_000_000L;
        if ((inputDeadline != 0 && now >= inputDeadline) || now >= expires
                || (!advanced && now >= startDeadline) || (advanced && !ready)) {
            failureReason = "head=" + head + " pending=" + pending + " capacity=" + output.capacityFrames();
            cancel(output);
            return;
        }
        fill(output, (advanced ? cushion : output.capacityFrames()) - pending);
    }

    private void fill(PcmOutput output, int frames) throws IOException {
        while (frames > 0) {
            Buffer cursor = silence;
            cursor.clear();
            int count = output.writeAvailable(silence, Math.min(frames, cushion) * frameBytes);
            if (count < 0) throw new IOException("AUDIO_TRACK_WARMUP: " + count);
            if (count == 0) return;
            int written = count / frameBytes;
            if (written == 0) return;
            zeroFrames += written;
            frames -= written;
        }
    }

    void cancel(PcmOutput output) throws IOException {
        output.discardWarmup();
        zeroFrames = 0;
        running = false;
    }

    boolean running() { return running; }
    boolean readyForPcm() {
        int pending = zeroFrames - lastHead;
        return running && lastAdvance != 0 && pending > 0 && pending <= cushion;
    }

    String failureReason() { return failureReason; }
    int padding() { return zeroFrames; }
}
