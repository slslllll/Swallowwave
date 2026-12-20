package com.ysbing.audioshare;

import android.annotation.TargetApi;
import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.media.AudioTrack;
import android.media.AudioTimestamp;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.Build;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructPollfd;
import android.util.Log;

import java.io.FileDescriptor;
import java.io.BufferedReader;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.nio.Buffer;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;

public class Main {

    private static final int SOCKET_AUDIO_BUFFER_BYTES = 24 * 1024;
    private static final int HEADER_TIMEOUT_MS = 8000;
    private static final int READ_CHUNK_MS = 10;
    private static final int BACKLOG_CHECK_INTERVAL_MS = 20;
    private static final int MIN_TRACK_BUFFER_MS = 30;
    private static final int PRE_ROLL_MS = 25;
    private static final int MAX_BACKLOG_MS = 80;
    private static final int RETAINED_BACKLOG_MS = 30;
    private static final int WIRELESS_BUFFER_MARGIN_MS = 40;
    private static final int WIRELESS_MAX_BACKLOG_MS = 160;
    private static final int WIRELESS_RETAINED_BACKLOG_MS = 65;
    private static final long PLAYBACK_POLL_MS = 4;
    private static final long PACING_WAIT_LIMIT_NS = 2_000_000_000L;
    private static final int STATUS_INTERVAL_MS = 500;
    private static final long STATUS_INTERVAL_NS = STATUS_INTERVAL_MS * 1_000_000L;
    private static final String TAG = "AudioShare";
    private static final PlaybackSource playbackSource = new PlaybackSource();

    public static void main(String[] args) {
        try {
            Options options = Options.parse(args);
            if (options.clockSync || options.timedPcm || options.maxDelayMs != 0) startClockReplies();
            if (options.listen) {
                try (LocalServerSocket listener = new LocalServerSocket(options.socketName)) {
                    System.out.println("AUDIOSHARE_LISTENING");
                    try (LocalSocket socket = listener.accept()) {
                        int peerUid = socket.getPeerCredentials().getUid();
                        if (peerUid != 0 && peerUid != android.os.Process.myUid()) {
                            throw new IOException("UNEXPECTED_ADB_PEER");
                        }
                        stream(socket, options);
                    }
                }
            } else {
                try (LocalSocket socket = new LocalSocket()) {
                    socket.connect(new LocalSocketAddress(options.socketName));
                    stream(socket, options);
                }
            }
        } catch (Exception e) {
            e.printStackTrace();
        }
    }

    private static void startClockReplies() {
        Thread responder = new Thread(() -> {
            try (BufferedReader input = new BufferedReader(new InputStreamReader(System.in, StandardCharsets.US_ASCII))) {
                for (String line; (line = input.readLine()) != null; ) {
                    long received = System.nanoTime();
                    if (line.startsWith("CLOCK ")) {
                        long id = Long.parseLong(line.substring(6));
                        System.out.println("AUDIOSHARE_CLOCK " + id + " " + received + " " + System.nanoTime());
                    } else if (line.startsWith("SOURCE ")) {
                        playbackSource.accept(line);
                    } else {
                        playbackSource.delayControl(line);
                    }
                }
            } catch (IOException | NumberFormatException ignored) {
                // The playback socket still controls the lifetime of the audio stream.
            }
        }, "AudioShare clock");
        responder.setDaemon(true);
        responder.start();
    }

    private static void stream(LocalSocket socket, Options options) throws IOException {
        if (options.bufferMs == 0) {
            setReceiveBufferSize(socket, options.wireless ? SOCKET_AUDIO_BUFFER_BYTES * 2 : SOCKET_AUDIO_BUFFER_BYTES);
        }
        sendConnectCode(socket, options.connectCode);
        InputStream inputStream = socket.getInputStream();

        // 8-byte format header: [uint32 sampleRate LE][uint16 channels LE][uint16 bitsPerSample LE]
        socket.setSoTimeout(HEADER_TIMEOUT_MS);
        byte[] header = readFully(inputStream, 8);
        socket.setSoTimeout(0);
        int sampleRate = readInt32LE(header, 0);
        int channels = readInt16LE(header, 4);
        int bitsPerSample = readInt16LE(header, 6);
        if (sampleRate <= 0 || (channels != 1 && channels != 2) || bitsPerSample != 16) {
            throw new IOException("UNSUPPORTED_AUDIO_FORMAT");
        }
        int channelMask = channels == 1 ? AudioFormat.CHANNEL_OUT_MONO : AudioFormat.CHANNEL_OUT_STEREO;
        int frameBytes = channels * (bitsPerSample / 8);
        if (options.bufferMs > 0) {
            setReceiveBufferSize(socket, Math.max(frameBytes, sampleRate * options.bufferMs / 1000 * frameBytes));
        }
        if (options.maxDelayMs != 0 || options.learnedDelay()) {
            // Reserve headroom for recovery without filling it as part of startup.
            // The PC refines the Android recovery range when synchronized samples are available.
            int base = options.learnedDelay() ? (options.learnedRecoveryMs != 0
                    ? Math.min(options.learnedRecoveryMs, options.autoRecoveryMax()) : (options.wireless ? 50 : 30))
                    : options.initialRecoveryBaseMs != 0 ? options.initialRecoveryBaseMs
                    : Math.min(options.autoDelay ? options.maxDelayMs : options.targetDelayMs,
                               options.wireless ? 50 : 30);
            int recoveryMax = options.learnedDelay() ? options.autoRecoveryMax() : options.maxDelayMs;
            AdaptiveBuffer buffer = new AdaptiveBuffer(base, recoveryMax);
            if (options.initialRecoveryMs != 0) buffer.targetMs = options.initialRecoveryMs;
            PcmOutput output = createOutput(sampleRate, channelMask, frameBytes, options, buffer);
            new DelayPlayback(socket.getFileDescriptor(), sampleRate, frameBytes, options, output, buffer,
                    playbackSource).play();
        } else {
            play(socket.getFileDescriptor(), inputStream, sampleRate, channelMask, frameBytes, options);
        }
    }

    private static void setReceiveBufferSize(LocalSocket socket, int bytes) {
        try {
            socket.setReceiveBufferSize(bytes);
        } catch (IOException ignored) {
            // Buffer tuning is optional and must not prevent the audio connection.
        }
    }

    private static void sendConnectCode(LocalSocket localSocket, String connectCode) throws IOException {
        OutputStream outputStream = localSocket.getOutputStream();
        outputStream.write(connectCode.getBytes(StandardCharsets.UTF_8));
        outputStream.flush();
    }

    private static byte[] readFully(InputStream in, int len) throws IOException {
        byte[] buf = new byte[len];
        int offset = 0;
        while (offset < len) {
            int n = in.read(buf, offset, len - offset);
            if (n == -1) throw new IOException("FORMAT_HEADER_INCOMPLETE");
            offset += n;
        }
        return buf;
    }

    private static int readInt32LE(byte[] buf, int offset) {
        return (buf[offset] & 0xFF)
                | ((buf[offset + 1] & 0xFF) << 8)
                | ((buf[offset + 2] & 0xFF) << 16)
                | ((buf[offset + 3] & 0xFF) << 24);
    }

    private static int readInt16LE(byte[] buf, int offset) {
        return (buf[offset] & 0xFF) | ((buf[offset + 1] & 0xFF) << 8);
    }

    private static AudioTrack createAudioTrack(int sampleRate, int channelMask, int trackBuffer) {
        AudioAttributes attributes = new AudioAttributes.Builder()
                .setUsage(AudioAttributes.USAGE_MEDIA)
                .setContentType(AudioAttributes.CONTENT_TYPE_MUSIC)
                .build();
        AudioFormat format = new AudioFormat.Builder()
                .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                .setSampleRate(sampleRate)
                .setChannelMask(channelMask)
                .build();
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
            return Api23.createAudioTrack(attributes, format, trackBuffer);
        }
        return new AudioTrack(attributes, format, trackBuffer, AudioTrack.MODE_STREAM,
                AudioManager.AUDIO_SESSION_ID_GENERATE);
    }

    // Keep the API 23 builder out of the code loaded on API 22.
    @TargetApi(Build.VERSION_CODES.M)
    private static class Api23 {
        private static AudioTrack createAudioTrack(AudioAttributes attributes, AudioFormat format,
                                                    int trackBuffer) {
            AudioTrack.Builder audioTrackBuilder = new AudioTrack.Builder()
                    .setAudioAttributes(attributes)
                    .setAudioFormat(format)
                    .setBufferSizeInBytes(trackBuffer)
                    .setTransferMode(AudioTrack.MODE_STREAM);
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                audioTrackBuilder.setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY);
            }
            return audioTrackBuilder.build();
        }
    }

    private static PcmOutput createOutput(int sampleRate, int channelMask, int frameBytes,
                                          Options options, AdaptiveBuffer adaptive) throws IOException {
        int marginMs = options.wireless ? WIRELESS_BUFFER_MARGIN_MS : 0;
        if (options.oboe) {
            try {
                int targetMs = adaptive != null ? adaptive.targetMs
                        : options.bufferMs > 0 ? options.bufferMs : 40 + marginMs;
                int maximumMs = adaptive == null ? targetMs : adaptive.maximumMs;
                OboeOutput output = new OboeOutput(sampleRate, frameBytes,
                        Math.max(1, sampleRate * targetMs / 1000), Math.max(1, sampleRate * maximumMs / 1000));
                System.out.println("AUDIOSHARE_OUTPUT " + output.backend());
                return output;
            } catch (IOException | LinkageError e) {
                Log.w(TAG, "Oboe could not open; falling back to AudioTrack", e);
            }
        }
        int minBuffer = AudioTrack.getMinBufferSize(sampleRate, channelMask, AudioFormat.ENCODING_PCM_16BIT);
        if (minBuffer <= 0) throw new IOException("AUDIO_TRACK_MIN_BUFFER: " + minBuffer);
        int minimumFrames = (minBuffer + frameBytes - 1) / frameBytes;
        int defaultTrackFrames = Math.max(minimumFrames, sampleRate * MIN_TRACK_BUFFER_MS / 1000)
                + sampleRate * marginMs / 1000;
        int requestedFrames = sampleRate * options.bufferMs / 1000;
        int trackFrames = adaptive != null ? minimumFrames
                : requestedFrames == 0 ? defaultTrackFrames : Math.max(minimumFrames, requestedFrames);
        AudioTrack track = createAudioTrack(sampleRate, channelMask, trackFrames * frameBytes);
        if (track.getState() != AudioTrack.STATE_INITIALIZED) {
            track.release();
            throw new IOException("AUDIO_TRACK_NOT_INITIALIZED");
        }
        System.out.println("AUDIOSHARE_OUTPUT " + (options.oboe ? "audiotrack-fallback" : "audiotrack"));
        return new PcmOutput() {
            @Override public boolean timestamp(AudioTimestamp timestamp) { return track.getTimestamp(timestamp); }
            @Override public void playbackPosition(AudioTimestamp position, int head) {
                if (track.getTimestamp(position)) {
                    long age = System.nanoTime() - position.nanoTime;
                    long behind = (head - position.framePosition) & 0xffffffffL;
                    if (age >= 0 && age < 250_000_000L && behind <= sampleRate / 4) return;
                }
                PcmOutput.super.playbackPosition(position, head);
            }
            @Override public int capacityFrames() { return trackFrames; }
            @Override public int head() { return track.getPlaybackHeadPosition(); }
            @Override public int prepareStart(int frames) {
                return Build.VERSION.SDK_INT >= 31 ? track.setStartThresholdInFrames(frames) : 0;
            }
            @Override public int route() {
                if (Build.VERSION.SDK_INT < 23) return 0;
                android.media.AudioDeviceInfo device = track.getRoutedDevice();
                return device == null ? 0 : device.getId();
            }
            @Override public void discardWarmup() {
                track.pause();
                track.flush();
            }
            @Override public int write(ByteBuffer pcm, int bytes) {
                return track.write(pcm, bytes, AudioTrack.WRITE_BLOCKING);
            }
            @Override public int writeAvailable(ByteBuffer pcm, int bytes) {
                return track.write(pcm, bytes, AudioTrack.WRITE_NON_BLOCKING);
            }
            @Override public void play() { track.play(); }
            @Override public void pause() { track.pause(); }
            @Override public void release() { track.release(); }
        };
    }

    private static void play(FileDescriptor socket, InputStream inputStream, int sampleRate,
                             int channelMask, int frameBytes, Options options) throws IOException {
        android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_AUDIO);
        int marginMs = options.wireless ? WIRELESS_BUFFER_MARGIN_MS : 0;
        int requestedFrames = sampleRate * options.bufferMs / 1000;
        AdaptiveBuffer adaptive = options.adaptive ? new AdaptiveBuffer(options) : null;
        SilenceReset silence = adaptive == null ? null : new SilenceReset(sampleRate);
        PcmOutput output = createOutput(sampleRate, channelMask, frameBytes, options, adaptive);
        OboeOutput oboe = output instanceof OboeOutput ? (OboeOutput) output : null;
        int trackFrames = output.capacityFrames();
        int trackBuffer = trackFrames * frameBytes;
        long discardedFrames = 0;
        long trimmedSilenceFrames = 0;
        int discardEvents = 0;
        try {
            // Both the socket and AudioTrack can use the same native PCM storage.
            int chunkBytes = Math.max(1, sampleRate * READ_CHUNK_MS / 1000) * frameBytes;
            int recoveryBytes = adaptive == null ? 0 : sampleRate * adaptive.maximumMs / 1000 * frameBytes;
            ByteBuffer pcm = ByteBuffer.allocateDirect(Math.max(chunkBytes, recoveryBytes)).order(ByteOrder.LITTLE_ENDIAN);
            // Call the Buffer signatures, which are also available on Android 5.1.
            Buffer cursor = pcm;
            int maxBacklogMs = options.bufferMs > 0 ? options.bufferMs
                    : options.wireless ? WIRELESS_MAX_BACKLOG_MS : MAX_BACKLOG_MS;
            int retainedBacklogMs = options.bufferMs > 0 ? options.bufferMs
                    : options.wireless ? WIRELESS_RETAINED_BACKLOG_MS : RETAINED_BACKLOG_MS;
            int maxBacklog = sampleRate * maxBacklogMs / 1000 * frameBytes;
            int retainedBacklog = sampleRate * retainedBacklogMs / 1000 * frameBytes;
            int preRollFrames = requestedFrames == 0 ? sampleRate * (PRE_ROLL_MS + marginMs) / 1000
                    : requestedFrames;
            if (adaptive != null) {
                preRollFrames = sampleRate * adaptive.targetMs / 1000;
            }
            int startupBytes = Math.max(1, preRollFrames) * frameBytes;
            int preRoll = Math.min(trackBuffer, startupBytes);
            int stagingBytes = adaptive != null && startupBytes > trackBuffer ? startupBytes : 0;
            StructPollfd[] audioPoll = adaptive == null ? null : pollAudio(socket);
            long lastInput = System.nanoTime();
            boolean noFrames = false;
            long checkIntervalNs = Math.min(BACKLOG_CHECK_INTERVAL_MS, maxBacklogMs) * 1_000_000L;
            long nextBacklogCheck = System.nanoTime();
            int pending = 0;
            long submittedFrames = 0;
            int resumedAtHead = 0;
            long nextStatus = System.nanoTime();
            long firstPcmTime = 0;
            boolean firstMixReported = !options.diagnostics;
            int previousOboeUnderruns = 0;
            AudioTimestamp timestamp = options.diagnostics && oboe == null ? new AudioTimestamp() : null;
            AudioTimestamp playbackPosition = options.clockSync ? new AudioTimestamp() : null;
            long nextTimestamp = 0;
            long previousTimestampFrames = -1;
            while (!Thread.currentThread().isInterrupted()) {
                cursor.clear();
                cursor.limit(stagingBytes == 0 ? chunkBytes
                        : Math.min(stagingBytes, pending - pending % frameBytes + chunkBytes));
                cursor.position(pending);
                boolean timedOut = audioPoll != null && !awaitInput(audioPoll, noFrames
                        ? STATUS_INTERVAL_MS : quietWaitMs(lastInput));
                int bytesRead = timedOut ? 0 : readPcm(socket, pcm);
                if (!timedOut && bytesRead <= 0) break;
                int total = pending + bytesRead;
                long now = System.nanoTime();
                int aligned = total - total % frameBytes;
                int previouslyAligned = pending - pending % frameBytes;
                if (aligned > previouslyAligned) lastInput = now;
                noFrames = timedOut;
                if (bytesRead > 0 && !firstMixReported && firstPcmTime == 0) firstPcmTime = now;
                // An underrun reported as PCM resumes may have occurred during deliberate silence.
                boolean wasQuiet = silence != null && silence.isConfirmed();
                boolean resetQuiet = silence != null && (timedOut ? silence.observeGap()
                        : silence.observe(pcm, previouslyAligned, aligned, frameBytes));
                if (resetQuiet) {
                    adaptive.reset();
                    int targetFrames = Math.max(1, sampleRate * adaptive.targetMs / 1000);
                    if (oboe != null) oboe.updateQueueLimit(targetFrames);
                    else preRoll = Math.min(preRoll, targetFrames * frameBytes);
                    if (stagingBytes > 0) stagingBytes = Math.min(stagingBytes, targetFrames * frameBytes);
                    nextStatus = now;
                    if (options.diagnostics) {
                        System.out.println("AUDIOSHARE_SILENCE_RESET " + adaptive.targetMs
                                + (timedOut ? " idle" : " pcm"));
                    }
                }
                boolean quiet = resetQuiet || wasQuiet || (silence != null && silence.isConfirmed());
                if (adaptive != null && oboe != null && preRoll == 0) {
                    int underruns = oboe.underruns();
                    if (underruns != previousOboeUnderruns) {
                        previousOboeUnderruns = underruns;
                        int previousTarget = adaptive.targetMs;
                        if (!quiet) adaptive.onUnderflow(now);
                        if (options.diagnostics && previousTarget != adaptive.targetMs) {
                            System.out.println("AUDIOSHARE_OBOE_ADAPT " + (now - firstPcmTime) / 1_000_000L
                                    + " " + previousTarget + " " + adaptive.targetMs + " " + underruns);
                        }
                        oboe.updateQueueLimit(Math.max(1, sampleRate * adaptive.targetMs / 1000));
                    }
                }
                if (adaptive != null && oboe == null && preRoll == 0 && aligned > 0) {
                    int head = output.head();
                    if (head != resumedAtHead && ((submittedFrames - head) & 0xffffffffL) == 0) {
                        output.pause();
                        if (!quiet) adaptive.onUnderflow(now);
                        int targetBytes = Math.max(1, sampleRate * adaptive.targetMs / 1000) * frameBytes;
                        preRoll = Math.min(trackBuffer, targetBytes);
                        if (options.diagnostics) {
                            Log.i(TAG, "adaptiveRebufferMs=" + adaptive.targetMs);
                        }
                        if (targetBytes > trackBuffer) stagingBytes = targetBytes;
                        nextStatus = now;
                    }
                }
                if (adaptive != null && (resetQuiet || silence.isConfirmed()) && now - nextStatus >= 0) {
                    int head = output.head();
                    reportStatus(inputStream, sampleRate, frameBytes, adaptive, silence, submittedFrames,
                            head, total, preRoll > 0 || head == resumedAtHead, output, playbackPosition);
                    nextStatus = now + STATUS_INTERVAL_NS;
                }
                // Stage a large refill in small reads so quiet detection stays active during refill.
                if (!timedOut && total < stagingBytes) {
                    pending = total;
                    continue;
                }
                stagingBytes = 0;
                pending = total % frameBytes;
                aligned = total - pending;
                int offset = 0;
                if (silence != null && silence.isConfirmed() && preRoll == 0 && aligned > 0) {
                    long outputQueue = (submittedFrames - output.head()) & 0xffffffffL;
                    int targetFrames = Math.max(1, sampleRate * adaptive.targetMs / 1000);
                    long excess = outputQueue + (inputStream.available() + aligned) / frameBytes - targetFrames;
                    // A low noise floor can trigger a reset, but only exact zero PCM can be skipped.
                    int zeroFrames = SilenceReset.leadingZeroBytes(pcm, 0, aligned, frameBytes) / frameBytes;
                    int skipped = (int) Math.min(zeroFrames, Math.max(0, excess));
                    if (skipped > 0) {
                        silence.skip(submittedFrames, skipped);
                        trimmedSilenceFrames += skipped;
                        offset = skipped * frameBytes;
                    }
                }
                if (adaptive == null && pending == 0 && now - nextBacklogCheck >= 0) {
                    nextBacklogCheck = now + checkIntervalNs;
                    int queued = inputStream.available();
                    if (queued - queued % frameBytes > maxBacklog) {
                        // Discard the oldest frames first, including any already read but not queued.
                        int discardBytes = (queued - retainedBacklog) / frameBytes * frameBytes;
                        offset = Math.min(aligned, discardBytes);
                        discardPcm(socket, pcm, cursor, discardBytes - offset);
                        if (options.diagnostics) {
                            int discarded = discardBytes / frameBytes;
                            discardedFrames += discarded;
                            discardEvents++;
                            Log.i(TAG, "droppedFrames=" + discarded + " total=" + discardedFrames);
                        }
                        if (offset == aligned) continue;
                    }
                }
                cursor.position(offset);
                cursor.limit(aligned);
                while (cursor.hasRemaining()) {
                    int remaining = Math.min(chunkBytes, cursor.remaining());
                    if (adaptive != null) {
                        int head = output.head();
                        long queuedFrames = (submittedFrames - head) & 0xffffffffL;
                        now = System.nanoTime();
                        boolean priming = preRoll > 0 || head == resumedAtHead;
                        // The track can run dry between partial writes even when PCM is ready.
                        if (oboe == null && !priming && queuedFrames == 0 && !quiet) {
                            adaptive.onUnderflow(now);
                        }
                        if (!firstMixReported && head != 0) {
                            System.out.println("AUDIOSHARE_FIRST_HEAD " + (now - firstPcmTime) / 1_000_000L);
                            firstMixReported = true;
                        }
                        if (timestamp != null && preRoll == 0 && now - nextTimestamp >= 0) {
                            if (output.timestamp(timestamp)) {
                                long frames = timestamp.framePosition & 0xffffffffL;
                                System.out.println("AUDIOSHARE_TIMESTAMP " + frames + " " + timestamp.nanoTime
                                        + " " + now + " " + (head & 0xffffffffL));
                                nextTimestamp = now + (previousTimestampFrames >= 0 && frames != previousTimestampFrames
                                        ? 10_000_000_000L : 500_000_000L);
                                previousTimestampFrames = frames;
                            } else {
                                System.out.println("AUDIOSHARE_TIMESTAMP unavailable");
                                nextTimestamp = now + 1_000_000_000L;
                            }
                        }
                        if (now - nextStatus >= 0) {
                            reportStatus(inputStream, sampleRate, frameBytes, adaptive, silence, submittedFrames,
                                    head, cursor.remaining() + pending, priming, output, playbackPosition);
                            nextStatus = now + STATUS_INTERVAL_NS;
                        }
                        // Older AudioTrack implementations can require their device buffer to
                        // fill before the head advances, both at start and after a pause.
                        int targetFrames = Math.max(1, sampleRate * adaptive.targetMs / 1000);
                        if (oboe == null && !priming && targetFrames < trackFrames) {
                            long writeBudget = Math.max(0, targetFrames - queuedFrames);
                            if (writeBudget == 0) {
                                awaitPlaybackProgress(output, head);
                                continue;
                            } else {
                                remaining = (int) Math.min(remaining, writeBudget * frameBytes);
                            }
                        }
                    }
                    if (preRoll > 0) remaining = Math.min(remaining, preRoll);
                    int written = output.write(pcm, remaining);
                    if (written <= 0) throw new IOException("AUDIO_OUTPUT_WRITE: " + written);
                    submittedFrames += written / frameBytes;
                    if (preRoll > 0) {
                        preRoll -= written;
                        if (preRoll == 0) {
                            if (adaptive != null) resumedAtHead = output.head();
                            output.play();
                        }
                    }
                }
                if (pending != 0) {
                    cursor.limit(total);
                    pcm.compact();
                }
            }
        } finally {
            int oboeUnderruns = options.diagnostics && oboe != null ? oboe.underruns() : 0;
            output.release();
            if (options.diagnostics) {
                if (oboe != null) Log.i(TAG, "oboeUnderrunCallbacks=" + oboeUnderruns);
                Log.i(TAG, "streamEnd discardedFrames=" + discardedFrames + " discardEvents=" + discardEvents
                        + " trimmedSilenceFrames=" + trimmedSilenceFrames);
            }
        }
    }

    private static void awaitPlaybackProgress(PcmOutput output, int head) throws IOException {
        long started = System.nanoTime();
        try {
            do {
                Thread.sleep(PLAYBACK_POLL_MS);
            } while (output.head() == head && System.nanoTime() - started < PACING_WAIT_LIMIT_NS);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            throw new IOException(e);
        }
        if (output.head() == head) throw new IOException("AUDIO_OUTPUT_STALLED_WITHIN_BUFFER_LIMIT");
    }

    private static void reportStatus(InputStream input, int sampleRate, int frameBytes,
                                     AdaptiveBuffer adaptive, SilenceReset silence, long submittedFrames,
                                     int head, int localBytes, boolean priming,
                                     PcmOutput output, AudioTimestamp playbackPosition) throws IOException {
        long queuedFrames = (submittedFrames - head) & 0xffffffffL;
        long trackBytes = queuedFrames * frameBytes;
        long receiveBytes = (long) input.available() + localBytes;
        long bytesPerSecond = (long) sampleRate * frameBytes;
        long played = submittedFrames - queuedFrames;
        long playedNs = 0;
        if (playbackPosition != null) {
            output.playbackPosition(playbackPosition, head);
            long timedFrames = submittedFrames - ((submittedFrames - playbackPosition.framePosition) & 0xffffffffL);
            if (timedFrames > 0 && timedFrames <= submittedFrames && playbackPosition.nanoTime > 0) {
                played = timedFrames;
                playedNs = playbackPosition.nanoTime;
            }
        }
        System.out.println("AUDIOSHARE_STATUS " + (trackBytes + receiveBytes) * 1000 / bytesPerSecond
                + " " + adaptive.targetMs + " " + (priming ? 1 : 0)
                + " " + trackBytes * 1000 / bytesPerSecond
                + " " + receiveBytes * 1000 / bytesPerSecond
                + " " + silence.sourceFrames(Math.max(0, played)) + (playbackPosition != null ? " " + playedNs : ""));
    }

    private static StructPollfd[] pollAudio(FileDescriptor socket) {
        StructPollfd descriptor = new StructPollfd();
        descriptor.fd = socket;
        descriptor.events = (short) OsConstants.POLLIN;
        return new StructPollfd[] {descriptor};
    }

    private static int quietWaitMs(long lastInput) {
        long remaining = SilenceReset.QUIET_MS * 1_000_000L - (System.nanoTime() - lastInput);
        return (int) Math.max(0, (remaining + 999_999L) / 1_000_000L);
    }

    private static boolean awaitInput(StructPollfd[] audio, int timeoutMs) throws IOException {
        long deadline = System.nanoTime() + timeoutMs * 1_000_000L;
        while (true) {
            try {
                return Os.poll(audio, timeoutMs) > 0;
            } catch (ErrnoException e) {
                if (e.errno != OsConstants.EINTR) throw new IOException(e);
                long remaining = deadline - System.nanoTime();
                if (remaining <= 0) return false;
                timeoutMs = (int) ((remaining + 999_999L) / 1_000_000L);
            }
        }
    }

    private static void discardPcm(FileDescriptor socket, ByteBuffer pcm, Buffer cursor, int remaining)
            throws IOException {
        while (remaining > 0) {
            cursor.clear();
            cursor.limit(Math.min(remaining, cursor.capacity()));
            int count = readPcm(socket, pcm);
            if (count <= 0) throw new IOException("AUDIO_STREAM_ENDED");
            remaining -= count;
        }
    }

    private static int readPcm(FileDescriptor socket, ByteBuffer pcm) throws IOException {
        try {
            return Os.read(socket, pcm);
        } catch (ErrnoException e) {
            throw new IOException(e);
        }
    }
}
