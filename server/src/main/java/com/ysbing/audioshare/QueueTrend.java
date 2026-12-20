package com.ysbing.audioshare;

import java.util.Arrays;

/** Measures sustained waiting in the receive queue, separately from the output buffer. */
final class QueueTrend {
    private static final long SAMPLE_NS = 450_000_000L;
    private static final long GAP_NS = 1_750_000_000L;
    private final int[] samples = new int[4];
    private long lastSample;
    private int count, healthyWindows, growingWindows;
    private int floorMs = -1, waitMs;
    private boolean growing;

    void sample(long now, int wait, boolean active) {
        if (!active) {
            settled();
            return;
        }
        if (lastSample != 0 && now - lastSample < SAMPLE_NS) return;
        if (lastSample != 0 && now - lastSample > GAP_NS) settled();
        lastSample = now;
        samples[count++] = Math.max(0, wait);
        if (count != samples.length) return;
        Arrays.sort(samples);
        waitMs = (samples[1] + samples[2]) / 2;
        count = 0;
        if (waitMs <= 30 && floorMs < 0 && ++healthyWindows >= 3) {
            floorMs = waitMs;
        } else if (floorMs < 0 && waitMs > 30) {
            healthyWindows = 0;
        }
        if (floorMs < 0) return;
        floorMs = Math.min(floorMs, waitMs);
        if (waitMs >= Math.max(25, floorMs + 12)) {
            growing = ++growingWindows >= 3;
        } else {
            growingWindows = 0;
            growing = false;
        }
    }

    boolean growing() { return growing; }
    boolean severe() { return growing && waitMs >= Math.max(65, floorMs + 35); }
    int waitMs() { return waitMs; }
    int floorMs() { return floorMs; }

    void settled() {
        lastSample = 0;
        count = growingWindows = healthyWindows = 0;
        waitMs = 0;
        growing = false;
    }
}
