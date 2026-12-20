package com.ysbing.audioshare;

import android.os.Build;
import android.media.AudioTimestamp;
import android.util.Log;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.Buffer;
import java.nio.ByteBuffer;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;

final class OboeOutput implements PcmOutput {
    private final long handle;
    private final int frameBytes;
    private final int capacityFrames;
    private final String backend;
    private final long[] playbackPosition = new long[2];

    OboeOutput(int sampleRate, int frameBytes, int targetFrames, int maximumFrames) throws IOException {
        loadFromServerApk();
        this.frameBytes = frameBytes;
        int burst = legacyFramesPerBurst();
        handle = open(sampleRate, frameBytes / 2, maximumFrames, burst);
        if (handle == 0) throw new IOException("OBOE_OPEN_FAILED");
        capacityFrames = capacity(handle);
        setQueueTarget(handle, targetFrames);
        backend = usesAAudio(handle) ? "oboe-aaudio" : "oboe-opensl";
        Log.i("AudioShare", "Oboe output=" + backend + " legacyFramesPerBurst=" + burst
                + " queueCapacityFrames=" + capacityFrames);
    }

    String backend() { return backend; }
    int minimumRefillFrames() { return refillFrames(handle); }
    int callbackDemand() { return takeCallbackDemand(handle); }
    boolean warm() { return requestStart(handle) == 0; }
    @Override public int capacityFrames() { return capacityFrames; }
    @Override public int head() { return playbackHead(handle); }
    @Override public int route() { return deviceId(handle); }
    @Override public void playbackPosition(AudioTimestamp position, int head) {
        readPlaybackPosition(handle, playbackPosition);
        position.framePosition = playbackPosition[0];
        position.nanoTime = playbackPosition[1];
    }
    int underruns() { return underrunCount(handle); }

    void updateQueueLimit(int targetFrames) { setQueueTarget(handle, targetFrames); }
    void manageRecoveryExternally() { setExternalRecovery(handle); }

    @Override public int writeAvailable(ByteBuffer pcm, int bytes) {
        Buffer cursor = pcm;
        int offset = cursor.position();
        int accepted = enqueue(handle, pcm, offset, bytes / frameBytes) * frameBytes;
        cursor.position(offset + accepted);
        return accepted;
    }

    @Override
    public int write(ByteBuffer pcm, int bytes) throws IOException {
        long started = System.nanoTime();
        do {
            int accepted = writeAvailable(pcm, bytes);
            if (accepted > 0) return accepted;
            try {
                Thread.sleep(2);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                throw new IOException(e);
            }
        } while (System.nanoTime() - started < 2_000_000_000L);
        throw new IOException("OBOE_OUTPUT_STALLED");
    }

    @Override public void play() throws IOException { changeState(true); }
    @Override public void pause() throws IOException { changeState(false); }
    @Override public void release() { close(handle); }

    private void changeState(boolean playing) throws IOException {
        int result = setPlaying(handle, playing);
        if (result != 0) throw new IOException("OBOE_PLAYBACK_STATE: " + result);
    }

    private static int legacyFramesPerBurst() {
        if (Build.VERSION.SDK_INT >= 27) return 0;
        try {
            // On old Android this is what AudioManager's public output-frames property queries.
            // app_process has no application Context to obtain an AudioManager.
            Object frames = Class.forName("android.media.AudioSystem")
                    .getMethod("getPrimaryOutputFrameCount").invoke(null);
            if (frames instanceof Integer) return (Integer) frames;
        } catch (ReflectiveOperationException | SecurityException ignored) {
            // Oboe uses its own default when the device does not expose this value.
        }
        return 0;
    }

    private static void loadFromServerApk() throws IOException {
        // app_process loads classes from the APK without installing or extracting its libraries.
        String apk = System.getenv("CLASSPATH");
        if (apk == null || apk.isEmpty()) throw new IOException("SERVER_APK_NOT_FOUND");
        File source = new File(apk);
        // Use a private file with a unique name so overlapping ADB sessions cannot replace it.
        try (ZipFile zip = new ZipFile(source)) {
            UnsatisfiedLinkError lastError = null;
            for (String abi : Build.SUPPORTED_ABIS) {
                ZipEntry entry = zip.getEntry("lib/" + abi + "/libaudioshare_oboe.so");
                if (entry == null) continue;
                File library = File.createTempFile("audioshare-oboe-", ".so", source.getParentFile());
                try {
                    try (InputStream input = zip.getInputStream(entry);
                         FileOutputStream output = new FileOutputStream(library)) {
                        byte[] block = new byte[8192];
                        for (int size; (size = input.read(block)) != -1; ) output.write(block, 0, size);
                    }
                    try {
                        System.load(library.getAbsolutePath());
                        return;
                    } catch (UnsatisfiedLinkError e) {
                        lastError = e;
                    }
                } finally {
                    library.delete();
                }
            }
            throw new IOException("OBOE_LIBRARY_UNAVAILABLE", lastError);
        }
    }

    private static native long open(int sampleRate, int channels, int requestedFrames, int framesPerBurst);
    private static native int capacity(long handle);
    private static native int refillFrames(long handle);
    private static native int takeCallbackDemand(long handle);
    private static native int requestStart(long handle);
    private static native boolean usesAAudio(long handle);
    private static native int playbackHead(long handle);
    private static native int deviceId(long handle);
    private static native void readPlaybackPosition(long handle, long[] position);
    private static native int underrunCount(long handle);
    private static native void setQueueTarget(long handle, int targetFrames);
    private static native void setExternalRecovery(long handle);
    private static native int enqueue(long handle, ByteBuffer pcm, int byteOffset, int frames);
    private static native int setPlaying(long handle, boolean playing);
    private static native void close(long handle);
}
