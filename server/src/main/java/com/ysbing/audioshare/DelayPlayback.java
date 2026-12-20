package com.ysbing.audioshare;

import android.media.AudioTimestamp;
import android.os.Build;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;

import java.io.FileDescriptor;
import java.io.EOFException;
import java.io.IOException;
import java.nio.Buffer;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.locks.LockSupport;

final class DelayPlayback {
    private static final long STATUS_NS = 500_000_000L;
    private static final long IDLE_STATUS_NS = 2_000_000_000L;
    private static final long PREPARE_TIMEOUT_NS = 450_000_000L;
    private static final long STALLED_NS = 2_000_000_000L;
    private final FileDescriptor socket;
    private final int rate, frameBytes;
    private final Options options;
    private final PcmOutput output;
    private final AdaptiveBuffer recovery;
    private final PlaybackSource source;
    private final ArrayBlockingQueue<Block> free, ready;
    private final AtomicInteger received = new AtomicInteger();
    private final SilenceReset timeline;
    private final RecoveryLearning learning = new RecoveryLearning();
    private final QueueTrend queueTrend = new QueueTrend();
    private final DelayLimit delayLimit;
    private final long[] arrivalFrames, arrivalTimes;
    private final long[] submitTimes;
    private int nextArrival, arrivalCount;
    private long lastArrival;
    private volatile long newestCapture100ns;
    private long startupWaitUntil;
    private volatile long firstArrival;
    private java.lang.reflect.Method legacyRoute;
    private volatile boolean ended;
    private volatile IOException readError;

    private static final class Block {
        final ByteBuffer pcm;
        final Buffer cursor;
        long arrived, captured100ns;

        Block(int bytes) {
            pcm = ByteBuffer.allocateDirect(bytes);
            cursor = pcm;
        }
    }

    DelayPlayback(FileDescriptor socket, int rate, int frameBytes, Options options, PcmOutput output,
                  AdaptiveBuffer recovery, PlaybackSource source) {
        this.socket = socket;
        this.rate = rate;
        this.frameBytes = frameBytes;
        this.options = options;
        this.output = output;
        this.recovery = recovery;
        this.source = source;
        delayLimit = new DelayLimit(options.maxDelayMs, options.wireless);
        arrivalFrames = options.learnedDelay() && !options.diagnostics ? null : new long[1024];
        arrivalTimes = arrivalFrames == null ? null : new long[1024];
        submitTimes = options.diagnostics ? new long[1024] : null;
        timeline = new SilenceReset(rate);
        int blocks = options.learnedDelay() ? 100 : Math.max(20, (options.maxDelayMs * 2 + 39) / 10);
        int bytes = Math.max(1, rate / 100) * frameBytes;
        free = new ArrayBlockingQueue<>(blocks);
        ready = new ArrayBlockingQueue<>(blocks);
        for (int i = 0; i < blocks; ++i) free.add(new Block(bytes));
    }

    private int frames(int ms) { return Math.max(1, rate * ms / 1000); }

    private void receive() {
        if (options.timedPcm) {
            receiveTimed();
            return;
        }
        byte[] partial = new byte[frameBytes - 1];
        int pending = 0;
        try {
            while (!Thread.currentThread().isInterrupted()) {
                Block block = free.take();
                block.cursor.clear();
                block.pcm.put(partial, 0, pending);
                while (block.cursor.position() < frameBytes) {
                    if (Os.read(socket, block.pcm) <= 0) return;
                }
                int size = block.cursor.position();
                pending = size % frameBytes;
                int aligned = size - pending;
                for (int i = 0; i < pending; ++i) partial[i] = block.pcm.get(aligned + i);
                block.cursor.position(0);
                block.cursor.limit(aligned);
                enqueue(block, aligned);
            }
        } catch (ErrnoException e) {
            readError = new IOException(e);
        } catch (IOException e) {
            readError = e;
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        } finally {
            ended = true;
            source.wakePlayback();
        }
    }

    private boolean readFully(ByteBuffer bytes) throws IOException, ErrnoException {
        boolean started = bytes.position() != 0;
        while (bytes.hasRemaining()) {
            if (Os.read(socket, bytes) <= 0) {
                if (started) throw new EOFException("INCOMPLETE_PCM_PACKET");
                return false;
            }
            started = true;
        }
        return true;
    }

    private void receiveTimed() {
        ByteBuffer header = ByteBuffer.allocateDirect(20).order(ByteOrder.LITTLE_ENDIAN);
        Buffer cursor = header;
        long expected = 0;
        try {
            while (!Thread.currentThread().isInterrupted()) {
                cursor.clear();
                if (!readFully(header)) return;
                int frames = header.getInt(0);
                long first = header.getLong(4);
                long captured = header.getLong(12);
                if (frames <= 0 || frames > 48000 || first != expected || captured < 0) {
                    throw new IOException("INVALID_PCM_PACKET");
                }
                for (int offset = 0; offset < frames; ) {
                    Block block = free.take();
                    block.cursor.clear();
                    int count = Math.min(frames - offset, block.cursor.remaining() / frameBytes);
                    block.cursor.limit(count * frameBytes);
                    if (!readFully(block.pcm)) throw new EOFException("MISSING_PCM_PAYLOAD");
                    block.cursor.flip();
                    block.captured100ns = captured == 0 ? 0 : captured + offset * 10_000_000L / rate;
                    enqueue(block, count * frameBytes);
                    offset += count;
                }
                expected += frames;
            }
        } catch (ErrnoException e) {
            readError = new IOException(e);
        } catch (IOException e) {
            readError = e;
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        } finally {
            ended = true;
            source.wakePlayback();
        }
    }

    private void enqueue(Block block, int bytes) {
        block.arrived = System.nanoTime();
        if (firstArrival == 0) firstArrival = block.arrived;
        newestCapture100ns = block.captured100ns;
        received.addAndGet(bytes / frameBytes);
        ready.add(block);
        source.wakePlayback();
    }

    private int startupSkip(long now, int targetFrames) {
        Block oldest = ready.peek();
        PlaybackSource.ClockSample clock = source.clock;
        long newest = newestCapture100ns;
        if (!source.running || oldest == null || oldest.captured100ns == 0 || clock == null
                || clock.uncertaintyNs > 20_000_000L || now - clock.receivedNs > 120_000_000_000L) return 0;
        long newestAge = now - (newest + clock.offset100ns) * 100;
        long oldestAge = now - (oldest.captured100ns + clock.offset100ns) * 100 - clock.uncertaintyNs;
        int targetMs = (targetFrames * 1000 + rate - 1) / rate;
        int clearBacklog = options.prepareOutput
                ? Math.max(options.wireless ? 145 : 125, targetMs + 75)
                : Math.max(options.wireless ? 175 : 150, targetMs + 95);
        if (oldestAge < clearBacklog * 1_000_000L) return 0;
        if (newest <= oldest.captured100ns || newestAge < -clock.uncertaintyNs || newestAge > 60_000_000L) {
            if (startupWaitUntil == 0) startupWaitUntil = now + 35_000_000L;
            return now < startupWaitUntil ? -1 : 0;
        }
        // Require a real continuous tail, even if a timestamp jumped across a gap.
        int buffered = received.get();
        if (options.prepareOutput && (buffered < targetFrames + frames(40)
                || newest - oldest.captured100ns > (buffered + frames(15)) * 10_000_000L / rate)) return 0;
        int removable = buffered - targetFrames - frames(20);
        return removable >= frames(20) ? removable : 0;
    }

    private int lateFrames(long now, int queued, int targetFrames) {
        Block oldest = ready.peek();
        PlaybackSource.ClockSample clock = source.clock;
        if (!source.running || oldest == null || oldest.captured100ns == 0 || clock == null
                || clock.uncertaintyNs > 20_000_000L || now - clock.receivedNs > 120_000_000_000L) {
            delayLimit.noSample();
            return 0;
        }
        long captured = (oldest.captured100ns + clock.offset100ns) * 100
                + oldest.cursor.position() / frameBytes * 1_000_000_000L / rate;
        long predicted = now - captured + queued * 1_000_000_000L / rate;
        int reserve = Math.max(frames(10), targetFrames - queued);
        // Only count bytes already visible to the consumer when selecting a cutoff.
        int readyFrames = Math.max(0, received.get() - frames(10));
        boolean healthy = !queueTrend.growing() && now - oldest.arrived <= 40_000_000L
                && readyFrames <= targetFrames + frames(20);
        long newestAge = now - (newestCapture100ns + clock.offset100ns) * 100;
        boolean freshBacklog = !healthy && now - oldest.arrived >= 75_000_000L
                && newestAge >= -clock.uncertaintyNs && newestAge <= 60_000_000L;
        boolean severeTrend = options.learnedDelay() && queueTrend.severe()
                && readyFrames - reserve >= frames(45);
        return delayLimit.skipFrames(now, predicted, clock.uncertaintyNs, rate, readyFrames - reserve,
                (targetFrames * 1000 + rate - 1) / rate, healthy, freshBacklog, severeTrend);
    }

    private void consume(Block block, int frames) {
        received.addAndGet(-frames);
        if (!block.cursor.hasRemaining()) {
            ready.remove();
            free.add(block);
        }
    }

    private int skipBefore(long submitted, long sourceFront, long cutoff) {
        int skipped = 0;
        for (Block block; sourceFront + skipped < cutoff && (block = ready.peek()) != null; ) {
            int count = (int) Math.min(block.cursor.remaining() / frameBytes, cutoff - sourceFront - skipped);
            block.cursor.position(block.cursor.position() + count * frameBytes);
            consume(block, count);
            skipped += count;
        }
        if (skipped > 0) timeline.skip(submitted, skipped);
        return skipped;
    }

    private void recordArrival(long submitted, long arrived) {
        if (arrived == lastArrival) return;
        if (options.autoDelay && source.running) {
            if (!options.learnedDelay() || System.nanoTime() - arrived <= 40_000_000L) learning.arrival(arrived);
            else learning.clear();
        }
        lastArrival = arrived;
        if (arrivalFrames == null) return;
        arrivalFrames[nextArrival] = submitted;
        arrivalTimes[nextArrival] = arrived;
        if (submitTimes != null) submitTimes[nextArrival] = System.nanoTime();
        nextArrival = (nextArrival + 1) % arrivalFrames.length;
        arrivalCount = Math.min(arrivalCount + 1, arrivalFrames.length);
    }

    private int submit(long submitted, int maxFrames) throws IOException {
        Block block = ready.peek();
        if (block == null || maxFrames <= 0) return 0;
        int bytes = Math.min(block.cursor.remaining(), maxFrames * frameBytes);
        int written = output.writeAvailable(block.pcm, bytes);
        if (written < 0) throw new IOException("AUDIO_OUTPUT_WRITE: " + written);
        if (written == 0) return 0;
        int frames = written / frameBytes;
        recordArrival(submitted, block.arrived);
        consume(block, frames);
        return frames;
    }

    private int arrivalSlot(long played, long playedNs) {
        if (arrivalFrames == null || played <= 0 || playedNs <= 0) return -1;
        for (int i = 0; i < arrivalCount; ++i) {
            int slot = (nextArrival + arrivalFrames.length - 1 - i) % arrivalFrames.length;
            if (arrivalFrames[slot] < played) {
                return playedNs >= arrivalTimes[slot] ? slot : -1;
            }
        }
        return -1;
    }

    void play() throws IOException {
        Thread receiver = new Thread(this::receive, "AudioShare receiver");
        receiver.setDaemon(true);
        long readyAt = 0, firstPrime = 0, learnAfter = 0;
        final AdaptiveBuffer persistent = new AdaptiveBuffer(recovery.targetMs, recovery.maximumMs);
        long submitted = 0;
        long discarded = 0;
        long reportedSource = 0;
        long pendingReset = -1;
        boolean started = false;
        boolean everStarted = false;
        boolean startupTrimmed = false;
        boolean warmAttempted = false;
        long warmUntil = 0;
        boolean advanced = false;
        boolean outputRunning = false;
        int headAtStart = 0;
        long nextStatus = 0;
        boolean wasIdle = false;
        long nextRecommendation = 0;
        long lastProgress = System.nanoTime();
        int previousHead = 0;
        int appliedBounds = 0;
        int outputRefillFrames = 0;
        int hardwareStart = 0;
        int paddingFrames = 0;
        final OboeOutput oboe = output instanceof OboeOutput ? (OboeOutput) output : null;
        final boolean legacyOboe = oboe != null && "oboe-opensl".equals(oboe.backend());
        final TrackWarmup trackWarmup = options.learnedDelay() && oboe == null && Build.VERSION.SDK_INT < 31
                ? new TrackWarmup(rate, frameBytes) : null;
        OutputRefill refill = null;
        int outputMisses = 0;
        long nextOutputCheck = 0;
        long routeCheck = 0, transitionQuietUntil = 0;
        int publishedRoute = 0;
        AudioTimestamp playbackTime = new AudioTimestamp();
        try (LocalMediaSession media = LocalMediaSession.open(options.diagnostics)) {
            source.playbackThread = Thread.currentThread();
            receiver.start();
            android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_AUDIO);
            if (oboe != null) {
                oboe.manageRecoveryExternally();
                oboe.updateQueueLimit(output.capacityFrames());
                if (options.autoDelay) {
                    refill = new OutputRefill(oboe.minimumRefillFrames() + frames(10), output.capacityFrames(), rate);
                    outputRefillFrames = refill.target;
                }
            }
            try {
                legacyRoute = Class.forName("android.media.AudioSystem")
                        .getMethod("getDevicesForStream", int.class);
            } catch (Exception | LinkageError ignored) {
                // The public route API remains available where the framework supports it.
            }
            if (options.prepareOutput) {
                long prepareStart = System.nanoTime();
                long prepareUntil = prepareStart + PREPARE_TIMEOUT_NS;
                if (trackWarmup != null) {
                    try {
                        do {
                            trackWarmup.prepare(output, System.nanoTime(), true, false);
                            if (trackWarmup.readyForPcm() || !trackWarmup.running()) break;
                            Thread.sleep(2);
                        } while (!ended && System.nanoTime() < prepareUntil);
                        if (trackWarmup.running() && !trackWarmup.readyForPcm()) {
                            trackWarmup.cancel(output);
                            if (options.diagnostics) System.out.println("AUDIOSHARE_TRACK_WARMUP_TIMEOUT");
                        }
                    } catch (IOException | RuntimeException failure) {
                        trackWarmup.cancel(output);
                        if (options.diagnostics) System.out.println("AUDIOSHARE_TRACK_WARMUP_FALLBACK " + failure);
                    }
                    if (options.diagnostics && !trackWarmup.failureReason().isEmpty()) {
                        System.out.println("AUDIOSHARE_TRACK_WARMUP_STALLED " + trackWarmup.failureReason());
                    }
                    outputRunning = trackWarmup.running();
                    paddingFrames = trackWarmup.padding();
                } else if (oboe != null) {
                    warmAttempted = true;
                    outputRunning = oboe.warm();
                    if (outputRunning) {
                        while (!ended && System.nanoTime() < prepareUntil && oboe.callbackDemand() == 0) {
                            Thread.sleep(2);
                        }
                        warmUntil = System.nanoTime() + 500_000_000L;
                    }
                }
                if (options.diagnostics) System.out.println("AUDIOSHARE_PREPARE elapsed_ms="
                        + (System.nanoTime() - prepareStart) / 1_000_000L + " warm=" + (outputRunning ? 1 : 0));
                readyAt = System.nanoTime();
                System.out.println("AUDIOSHARE_READY");
            }
            while (!Thread.currentThread().isInterrupted()) {
                long now = System.nanoTime();
                if (!everStarted && trackWarmup != null && !ended) {
                    try {
                        trackWarmup.prepare(output, now,
                                source.stopped || options.prepareOutput && !source.running, received.get() > 0);
                    } catch (IOException | RuntimeException failure) {
                        trackWarmup.cancel(output);
                        if (options.diagnostics) System.out.println("AUDIOSHARE_TRACK_WARMUP_FALLBACK");
                    }
                    outputRunning = trackWarmup.running();
                    paddingFrames = trackWarmup.padding();
                }
                int deviceHead = output.head();
                int head = mediaHead(deviceHead, submitted, paddingFrames);
                int queued = (int) (submitted - head);
                long played = submitted - (queued & 0xffffffffL);
                if (head != previousHead) {
                    previousHead = head;
                    lastProgress = now;
                }
                if (started && !advanced && head != headAtStart) {
                    advanced = true;
                    if (firstPrime != 0) {
                        if (options.diagnostics) System.out.println("AUDIOSHARE_FIRST_PROGRESS ready_to_pcm_ms="
                                + (readyAt == 0 ? -1 : (firstArrival - readyAt) / 1_000_000L)
                                + " pcm_to_prime_ms=" + (firstPrime - firstArrival) / 1_000_000L
                                + " prime_to_head_ms=" + (now - firstPrime) / 1_000_000L
                                + " pending_ms=" + received.get() * 1000L / rate);
                        firstPrime = 0;
                        learnAfter = now + 1_000_000_000L;
                    }
                    nextStatus = 0;
                }
                if (refill != null && now >= nextOutputCheck) {
                    nextOutputCheck = now + 8_000_000L;
                    int missed = oboe.underruns();
                    if (missed != outputMisses && started && advanced && source.running
                            && received.get() >= frames(5)) {
                        refill.shortage(now);
                        outputRefillFrames = refill.target;
                        if (options.diagnostics) System.out.println("AUDIOSHARE_UNDERRUN output " + missed);
                    }
                    outputMisses = missed;
                }
                int limits = source.recoveryBounds;
                if (options.autoDelay && source.recoveryCeiling != 0) {
                    recovery.setCeiling(Math.min(options.maxDelayMs, source.recoveryCeiling));
                } else if (!options.autoDelay && limits != 0 && appliedBounds != limits) {
                    recovery.setBounds(limits >>> 16, limits & 0xffff);
                    appliedBounds = limits;
                    nextStatus = 0;
                }
                for (Long boundary; (boundary = source.boundaries.poll()) != null; ) {
                    pendingReset = boundary;
                    delayLimit.reset();
                    if (options.diagnostics && queueTrend.growing()) {
                        System.out.println("AUDIOSHARE_QUEUE_TREND source_boundary");
                    }
                    queueTrend.settled();
                    transitionQuietUntil = now + 700_000_000L;
                    persistent.reset();
                }
                // A boundary applies only after old source frames have reached the output.
                if (pendingReset >= 0 && (reportedSource >= pendingReset
                        || queued == 0 && received.get() == 0 && submitted + discarded >= pendingReset)) {
                    if (options.autoDelay) {
                        recovery.beginLearnedStart(learning.suggested(Math.min(recovery.targetMs, persistent.targetMs)));
                        persistent.beginLearnedStart(recovery.targetMs);
                        learning.clear();
                    } else {
                        recovery.reset();
                    }
                    pendingReset = -1;
                    nextStatus = 0;
                }
                int targetFrames = Math.max(frames(recovery.targetMs), outputRefillFrames);
                if (options.learnedDelay() && !warmAttempted && !everStarted && oboe != null && !legacyOboe
                        && received.get() > 0) {
                    warmAttempted = true;
                    outputRunning = oboe.warm();
                    if (outputRunning) warmUntil = now + 500_000_000L;
                    if (outputRunning && options.diagnostics) System.out.println("AUDIOSHARE_WARM");
                }
                if (!everStarted && warmUntil != 0 && now >= warmUntil && received.get() < targetFrames) {
                    output.pause();
                    outputRunning = false;
                    warmUntil = 0;
                }
                long cutoff = source.catchUpFrame;
                boolean waitForFreshStart = false;
                if (options.timedPcm && started && advanced && pendingReset < 0 && now >= transitionQuietUntil
                        && now >= source.soundGuardUntil) {
                    cutoff = Math.max(cutoff, submitted + discarded + lateFrames(now, queued, targetFrames));
                } else if (options.learnedDelay() && !everStarted && !startupTrimmed) {
                    int skip = startupSkip(now, targetFrames);
                    waitForFreshStart = skip < 0;
                    cutoff = Math.max(cutoff, submitted + discarded + Math.max(0, skip));
                }
                boolean pursuing = cutoff > submitted + discarded;
                int skipped = skipBefore(submitted, submitted + discarded, cutoff);
                if (skipped != 0) {
                    if (options.diagnostics && queueTrend.severe()) {
                        System.out.println("AUDIOSHARE_QUEUE_TREND severe_catch_up wait_ms=" + queueTrend.waitMs());
                    }
                    queueTrend.settled();
                    if (!everStarted && options.learnedDelay()) {
                        startupTrimmed = true;
                        delayLimit.startupTrim(now);
                    }
                    learning.clear();
                    learnAfter = now + 1_000_000_000L;
                    discarded += skipped;
                    if (options.diagnostics) System.out.println("AUDIOSHARE_CATCH_UP " + skipped);
                    nextStatus = 0;
                }
                if (started && advanced && queued == 0 && received.get() == 0) {
                    queueTrend.settled();
                    started = false;
                    if (!(output instanceof OboeOutput)) {
                        output.pause();
                        outputRunning = false;
                    }
                    if (source.running && !pursuing) {
                        if (options.diagnostics) System.out.println("AUDIOSHARE_UNDERRUN transport");
                        learning.clear();
                        int before = recovery.targetMs;
                        recovery.onUnderflow(now);
                        if (now >= learnAfter && now >= transitionQuietUntil && now >= source.soundGuardUntil
                                && pendingReset < 0) persistent.onUnderflow(now);
                        if (options.diagnostics && before != recovery.targetMs) {
                            System.out.println("AUDIOSHARE_RECOVERY " + recovery.targetMs);
                        }
                    }
                    targetFrames = Math.max(frames(recovery.targetMs), outputRefillFrames);
                    nextStatus = 0;
                }
                boolean finalAudio = ended || source.stopped;
                int available = received.get() + queued;
                int startupTarget = options.learnedDelay() && legacyOboe && !everStarted
                        ? Math.max(frames(recovery.targetMs), outputRefillFrames - frames(10)) : targetFrames;
                if (!everStarted && trackWarmup != null && trackWarmup.running()) {
                    startupTarget = Math.min(startupTarget, frames(10));
                }
                if (!started && (available >= startupTarget && !waitForFreshStart || finalAudio && available > 0)) {
                    int prime = Math.min(startupTarget, available);
                    if (options.learnedDelay() && oboe == null) {
                        hardwareStart = outputRunning ? prime : output.prepareStart(prime);
                        if (outputRunning && options.diagnostics) System.out.println("AUDIOSHARE_TRACK_WARM " + paddingFrames);
                    }
                    prime = Math.max(prime, hardwareStart);
                    while (queued < prime) {
                        int count = submit(submitted, prime - queued);
                        if (count == 0) break;
                        submitted += count;
                        queued += count;
                    }
                    started = true;
                    if (!everStarted) firstPrime = System.nanoTime();
                    everStarted = true;
                    if (options.diagnostics) System.out.println("AUDIOSHARE_PRIME " + queued * 1000L / rate);
                    advanced = false;
                    headAtStart = head;
                    lastProgress = now;
                    if (!outputRunning) {
                        if (oboe == null || !options.learnedDelay() || !oboe.warm()) output.play();
                        outputRunning = true;
                    }
                }
                media.setPlaying(!source.stopped && everStarted && outputRunning && (started || source.running));
                if (started && advanced && now >= routeCheck) {
                    routeCheck = now + 1_000_000_000L;
                    int route = route();
                    if (route != 0 && route != publishedRoute) {
                        System.out.println("AUDIOSHARE_ROUTE " + route);
                        publishedRoute = route;
                    }
                }
                boolean idle = source.stopped && queued == 0 && received.get() == 0;
                if (idle != wasIdle) nextStatus = 0;
                wasIdle = idle;
                if (now >= nextStatus) {
                    Block oldest = ready.peek();
                    long age = oldest == null ? 0 : (now - oldest.arrived) / 1_000_000L;
                    boolean previousTrend = queueTrend.growing();
                    if (options.learnedDelay()) {
                        int queueAge = (int) Math.min(Math.max(0, age), received.get() * 1000L / rate);
                        queueTrend.sample(now, queueAge,
                                started && advanced && source.running && pendingReset < 0
                                        && now >= transitionQuietUntil);
                    }
                    if (options.diagnostics && previousTrend != queueTrend.growing()) {
                        System.out.println("AUDIOSHARE_QUEUE_TREND "
                                + (queueTrend.growing() ? "growing" : "settled") + " wait_ms="
                                + queueTrend.waitMs() + " baseline_ms=" + queueTrend.floorMs());
                    }
                    if (refill != null) {
                        refill.sample(now, oboe.callbackDemand(), started && advanced && source.running);
                        outputRefillFrames = refill.target;
                    }
                    if (options.learnedDelay() && source.running && started && advanced && pendingReset < 0
                            && now >= source.soundGuardUntil && now >= learnAfter
                            && learning.stable() && now >= nextRecommendation) {
                        System.out.println("AUDIOSHARE_START_PROFILE " + learning.suggested(Math.min(recovery.targetMs, persistent.targetMs)));
                        nextRecommendation = now + 20_000_000_000L;
                    }
                    output.playbackPosition(playbackTime, deviceHead);
                    int mediaPosition = mediaHead((int) playbackTime.framePosition, submitted, paddingFrames);
                    long mapped = submitted - ((submitted - mediaPosition) & 0xffffffffL);
                    long ns = started && advanced && mapped > 0 && mapped <= submitted ? playbackTime.nanoTime : 0;
                    reportedSource = timeline.sourceFrames(Math.max(0, ns == 0 ? played : mapped));
                    int slot = arrivalSlot(mapped, ns);
                    long local = slot < 0 ? -1 : (ns - arrivalTimes[slot]) / 1_000_000L;
                    long receiveWait = slot < 0 || submitTimes == null ? -1
                            : (submitTimes[slot] - arrivalTimes[slot]) / 1_000_000L;
                    System.out.println("AUDIOSHARE_STATUS " + (queued + received.get()) * 1000L / rate
                            + " " + Math.max(recovery.targetMs, (outputRefillFrames * 1000 + rate - 1) / rate)
                            + " " + (started ? 0 : 1)
                            + " " + queued * 1000L / rate + " " + received.get() * 1000L / rate
                            + " " + reportedSource + " " + ns + " " + Math.max(0, age)
                            + " " + local + " " + (delayLimit.limited ? 1 : 0) + " " + receiveWait);
                    if (options.diagnostics) System.out.println("AUDIOSHARE_FRAMES received="
                            + (submitted + discarded + received.get()) + " submitted=" + submitted
                            + " played=" + reportedSource + " dropped=" + discarded);
                    nextStatus = now + (idle ? IDLE_STATUS_NS : STATUS_NS);
                }
                boolean waitingForPcm = ready.peek() == null;
                if (started && !waitingForPcm) {
                    int outputLimit = advanced || oboe != null ? targetFrames : Math.max(targetFrames,
                            hardwareStart == 0 ? output.capacityFrames() : hardwareStart);
                    int written = submit(submitted, outputLimit - queued);
                    if (written > 0) {
                        submitted += written;
                        continue;
                    }
                }
                if (ended && received.get() == 0 && queued == 0) {
                    if (readError != null) throw readError;
                    break;
                }
                if (started && queued > 0 && now - lastProgress > STALLED_NS) {
                    throw new IOException("AUDIO_OUTPUT_STALLED");
                }
                boolean warmingTrack = !everStarted && trackWarmup != null && trackWarmup.running();
                if (waitingForPcm && queued == 0 && !warmingTrack) {
                    LockSupport.parkNanos(idle ? 200_000_000L : 10_000_000L);
                } else {
                    // The device read position advances independently of receiver notifications.
                    Thread.sleep(2);
                }
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        } finally {
            source.playbackThread = null;
            receiver.interrupt();
            try {
                Os.shutdown(socket, OsConstants.SHUT_RD);
            } catch (ErrnoException ignored) {
                // The socket might already be closed.
            }
            output.release();
        }
    }

    private int route() {
        // The system mask also catches routes that OpenSL reports as unspecified.
        if (legacyRoute != null) {
            try {
                int mask = (int) legacyRoute.invoke(null, android.media.AudioManager.STREAM_MUSIC);
                if (mask > 0) return mask;
            } catch (Exception | LinkageError ignored) {
                legacyRoute = null;
            }
        }
        return -output.route();
    }

    private static int mediaHead(int deviceHead, long submitted, int padding) {
        long raw = deviceHead & 0xffffffffL;
        if (submitted == 0 || (submitted < 0x100000000L - padding && raw < padding)) return 0;
        return deviceHead - padding;
    }
}
