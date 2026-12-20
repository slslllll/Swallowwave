package com.ysbing.audioshare;

import java.util.Arrays;

final class RecoveryLearning {
    private static final long STABLE_NS = 20_000_000_000L;
    private final int[] gaps = new int[128];
    private long first, previous;
    private int next, count;

    void arrival(long now) {
        if (previous >= now) return;
        if (previous == 0) {
            first = now;
        } else {
            gaps[next] = (int) Math.min(1000, (now - previous + 999_999) / 1_000_000);
            next = (next + 1) % gaps.length;
            count = Math.min(count + 1, gaps.length);
        }
        previous = now;
    }

    boolean stable() { return count >= 64 && previous - first >= STABLE_NS; }

    int suggested(int current) {
        if (!stable()) return current;
        int[] sorted = Arrays.copyOf(gaps, count);
        Arrays.sort(sorted);
        int reserve = sorted[(count * 95 + 99) / 100 - 1] + 10;
        return Math.min(current, Math.max(reserve, current - 10));
    }

    void clear() {
        first = previous = 0;
        next = count = 0;
    }
}
