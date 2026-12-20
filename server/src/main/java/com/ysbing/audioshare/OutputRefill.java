package com.ysbing.audioshare;

final class OutputRefill {
    private static final long STABLE_NS = 20_000_000_000L;
    private final int step, ceiling;
    private int demand, shortages;
    private long stableFrom, nextGrowth, lastShortage;
    int target;

    OutputRefill(int initial, int capacity, int rate) {
        target = Math.min(initial, capacity);
        step = Math.max(1, rate / 200);
        ceiling = Math.min(capacity, target + 8 * step);
    }

    void shortage(long now) {
        stableFrom = 0;
        if (now - lastShortage > 1_000_000_000L) shortages = 0;
        lastShortage = now;
        if (++shortages >= 2 && now >= nextGrowth) {
            target = Math.min(ceiling, target + step);
            shortages = 0;
            nextGrowth = now + 1_000_000_000L;
        }
    }

    void sample(long now, int observed, boolean active) {
        if (!active || observed <= 0) {
            stableFrom = 0;
            demand = shortages = 0;
            return;
        }
        if (stableFrom == 0) {
            stableFrom = now;
            demand = 0;
        }
        demand = Math.max(demand, observed);
        if (now - stableFrom >= STABLE_NS) {
            int required = Math.min(ceiling, demand + 2 * step);
            if (required > target) target = Math.min(required, target + step);
            else target = Math.max(required, target - step);
            stableFrom = now;
            demand = shortages = 0;
        }
    }
}
