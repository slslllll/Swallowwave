package com.ysbing.audioshare;

final class DelayLimit {
    private static final long MS = 1_000_000L;
    private final int fixedMaximum, startupGuard;
    private long exceededSince, nextCut, windowStart, lastStableSample;
    private int cutBaseline, blockedAt, baseline, windowLow = Integer.MAX_VALUE, windowHigh, lastTarget;
    boolean limited;

    DelayLimit(int maximumMs, boolean wireless) {
        fixedMaximum = maximumMs;
        startupGuard = wireless ? 350 : 250;
    }

    int skipFrames(long now, long predictedNs, long uncertaintyNs, int rate, int removable,
                   int targetMs, boolean queueHealthy, boolean freshBacklog) {
        return skipFrames(now, predictedNs, uncertaintyNs, rate, removable, targetMs, queueHealthy,
                freshBacklog, false);
    }

    int skipFrames(long now, long predictedNs, long uncertaintyNs, int rate, int removable,
                   int targetMs, boolean queueHealthy, boolean freshBacklog, boolean severeTrend) {
        int predicted = (int) Math.min(Integer.MAX_VALUE, (predictedNs - uncertaintyNs) / MS);
        boolean automatic = fixedMaximum == 0;
        if (automatic) observeStableDelay(now, predicted, targetMs, queueHealthy);
        int provisional = freshBacklog ? Math.min(startupGuard, Math.max(100, targetMs + 55)) : startupGuard;
        boolean correctingTrend = automatic && severeTrend && freshBacklog;
        int maximumMs = automatic ? (baseline == 0 ? provisional : baseline + 40) : fixedMaximum;
        if (correctingTrend) maximumMs = Math.min(maximumMs, Math.max(85, targetMs + 45));
        if (predicted <= maximumMs) {
            exceededSince = 0;
            cutBaseline = blockedAt = 0;
            limited = false;
            return 0;
        }
        if (cutBaseline != 0 && now >= nextCut) {
            if (predicted > cutBaseline - 15) blockedAt = cutBaseline;
            cutBaseline = 0;
        }
        if (blockedAt != 0 && (predicted <= blockedAt - 15 || predicted >= blockedAt + 30)) blockedAt = 0;
        int minimumCut = automatic && baseline == 0 ? rate / 25 : rate / 50;
        limited = blockedAt != 0 || removable < minimumCut;
        if (limited || predicted < maximumMs + 20) {
            exceededSince = 0;
            return 0;
        }
        if (exceededSince == 0) exceededSince = now;
        // A single late estimate must never cut a continuous music stream.
        if (automatic && (queueHealthy || now - exceededSince < 40 * MS)) {
            if (queueHealthy) exceededSince = 0;
            return 0;
        }
        int immediate = automatic ? 80 : 50;
        if (now < nextCut || (predicted < maximumMs + immediate
                && now - exceededSince < (automatic ? 500 : 150) * MS)) return 0;
        int landing = Math.max(0, maximumMs - (automatic ? 25 : 15));
        int skip = (int) Math.min(removable, (long) (predicted - landing) * rate / 1000);
        cutBaseline = predicted;
        nextCut = now + (correctingTrend ? 10_000 : automatic ? 1800 : 650) * MS;
        exceededSince = 0;
        clearWindow();
        return skip;
    }

    private void observeStableDelay(long now, int predicted, int targetMs, boolean queueHealthy) {
        if (lastTarget != 0 && targetMs > lastTarget) {
            if (baseline != 0) baseline += targetMs - lastTarget;
            clearWindow();
        }
        lastTarget = targetMs;
        if (!queueHealthy || now < nextCut || predicted < 0 || (baseline != 0 && predicted > baseline + 40)) {
            clearWindow();
            return;
        }
        if (now - lastStableSample > 250 * MS) clearWindow();
        lastStableSample = now;
        if (windowStart == 0) windowStart = now;
        windowLow = Math.min(windowLow, predicted);
        windowHigh = Math.max(windowHigh, predicted);
        if (now - windowStart < 2_000 * MS) return;
        if (windowHigh - windowLow <= 50) {
            int candidate = Math.max(targetMs, windowLow);
            if (baseline == 0 || candidate < baseline) baseline = candidate;
        }
        clearWindow();
    }

    private void clearWindow() {
        windowStart = 0;
        windowLow = Integer.MAX_VALUE;
        windowHigh = 0;
    }

    void reset() {
        exceededSince = nextCut = 0;
        cutBaseline = blockedAt = 0;
        limited = false;
        clearWindow();
    }

    void noSample() {
        exceededSince = 0;
        limited = false;
    }

    void startupTrim(long now) {
        nextCut = now + 1800 * MS;
        clearWindow();
    }
}
