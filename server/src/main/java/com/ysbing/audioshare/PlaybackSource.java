package com.ysbing.audioshare;

import java.util.concurrent.ConcurrentLinkedQueue;
import java.util.concurrent.locks.LockSupport;

final class PlaybackSource {
    final ConcurrentLinkedQueue<Long> boundaries = new ConcurrentLinkedQueue<>();
    volatile boolean running;
    volatile boolean stopped;
    volatile long soundGuardUntil;
    volatile long catchUpFrame;
    volatile int recoveryBounds;
    volatile int recoveryCeiling;
    volatile ClockSample clock;
    volatile Thread playbackThread;
    private String state = "unknown";

    static final class ClockSample {
        final long offset100ns, uncertaintyNs, receivedNs;

        ClockSample(long offset100ns, long uncertaintyNs, long receivedNs) {
            this.offset100ns = offset100ns;
            this.uncertaintyNs = uncertaintyNs;
            this.receivedNs = receivedNs;
        }
    }

    void accept(String line) {
        String[] fields = line.split(" ");
        if (fields.length != 3) return;
        long frame;
        try {
            frame = Long.parseLong(fields[2]);
        } catch (NumberFormatException ignored) {
            return;
        }
        if (frame < 0) return;
        switch (fields[1]) {
            case "running":
                stopped = false;
                running = true;
                break;
            case "stopped":
                running = false;
                stopped = true;
                catchUpFrame = 0;
                if (!state.equals("stopped")) boundaries.add(frame);
                break;
            case "changed":
                catchUpFrame = 0;
                boundaries.add(frame);
                wakePlayback();
                return;
            default:
                running = false;
                stopped = false;
                break;
        }
        state = fields[1];
        wakePlayback();
    }

    void wakePlayback() {
        LockSupport.unpark(playbackThread);
    }

    void delayControl(String line) {
        String[] fields = line.split(" ");
        try {
            if (fields.length == 2 && fields[0].equals("SYSTEM_SOUND")) {
                soundGuardUntil = System.nanoTime() + (fields[1].equals("1") ? 2_000_000_000L : 750_000_000L);
            } else if (fields.length == 2 && fields[0].equals("CATCH_UP")) {
                catchUpFrame = Math.max(catchUpFrame, Long.parseLong(fields[1]));
            } else if (fields.length == 2 && fields[0].equals("RECOVERY_CAP")) {
                int maximum = Integer.parseInt(fields[1]);
                if (maximum >= 10 && maximum <= 1000) recoveryCeiling = maximum;
            } else if (fields.length == 3 && fields[0].equals("CLOCK_OFFSET")) {
                long offset = Long.parseLong(fields[1]);
                long error = Long.parseLong(fields[2]);
                if (error >= 0 && error <= 500_000) clock = new ClockSample(offset, error * 100, System.nanoTime());
            } else if (fields.length == 3 && fields[0].equals("RECOVERY")) {
                int base = Integer.parseInt(fields[1]);
                int maximum = Integer.parseInt(fields[2]);
                if (base >= 10 && base <= maximum && maximum <= 1000) {
                    recoveryBounds = base << 16 | maximum;
                }
            }
        } catch (NumberFormatException ignored) {
            // Ignore an incomplete command and keep the last valid policy.
        }
    }
}
