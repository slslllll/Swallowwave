package com.ysbing.audioshare;

final class AdaptiveBuffer {
    private static final long REPEAT_WINDOW_NS = 5_000_000_000L;
    int maximumMs;
    private int minimumMs;
    int targetMs;
    private final long[] underflows;
    private final int stepMs;
    private int count;

    AdaptiveBuffer(Options options) {
        this(options.minBufferMs != 0 ? options.minBufferMs : (options.wireless ? 50 : 30),
                options.maxBufferMs != 0 ? options.maxBufferMs : (options.wireless ? 150 : 100), 2, 20);
    }

    AdaptiveBuffer(int minimumMs, int maximumMs) {
        this(minimumMs, maximumMs, 3, 5);
    }

    private AdaptiveBuffer(int minimumMs, int maximumMs, int underruns, int stepMs) {
        this.minimumMs = minimumMs;
        targetMs = minimumMs;
        this.maximumMs = maximumMs;
        underflows = new long[underruns];
        this.stepMs = stepMs;
    }

    void reset() {
        targetMs = minimumMs;
        count = 0;
    }

    void setBounds(int baseMs, int ceilingMs) {
        int extra = targetMs - minimumMs;
        minimumMs = baseMs;
        maximumMs = ceilingMs;
        targetMs = Math.min(maximumMs, minimumMs + extra);
    }

    void setCeiling(int ceilingMs) { maximumMs = ceilingMs; }

    void beginLearnedStart(int learnedMs) {
        minimumMs = Math.min(learnedMs, maximumMs);
        reset();
    }

    void onUnderflow(long nowNs) {
        int expired = 0;
        while (expired < count && nowNs - underflows[expired] > REPEAT_WINDOW_NS) ++expired;
        if (expired > 0) {
            count -= expired;
            System.arraycopy(underflows, expired, underflows, 0, count);
        }
        underflows[count++] = nowNs;
        if (count == underflows.length) {
            targetMs = Math.max(targetMs, Math.min(maximumMs, targetMs + stepMs));
            count = 0;
        }
    }
}
