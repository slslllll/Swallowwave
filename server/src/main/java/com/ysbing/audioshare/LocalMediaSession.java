package com.ysbing.audioshare;

import android.content.Context;
import android.media.AudioAttributes;
import android.media.AudioManager;
import android.media.session.MediaSession;
import android.media.session.PlaybackState;
import android.os.Build;
import android.os.Looper;
import android.util.Log;

final class LocalMediaSession implements AutoCloseable {
    private volatile boolean playing, closed;

    static LocalMediaSession open(boolean diagnostics) {
        LocalMediaSession media = new LocalMediaSession();
        Thread worker = new Thread(() -> media.run(diagnostics), "AudioShare media session");
        worker.setDaemon(true);
        worker.start();
        return media;
    }

    private void run(boolean diagnostics) {
        MediaSession session = null;
        try {
            if (Looper.myLooper() == null) Looper.prepare();
            // app_process has no application Context. Use its actual ADB shell package identity.
            Class<?> thread = Class.forName("android.app.ActivityThread");
            Object current = thread.getMethod("currentActivityThread").invoke(null);
            if (current == null) current = thread.getMethod("systemMain").invoke(null);
            Context system = (Context) thread.getMethod("getSystemContext").invoke(current);
            Context shell = system.createPackageContext("com.android.shell", 0);
            if (Build.VERSION.SDK_INT >= 31) initializeMediaService();
            session = new MediaSession(shell, "AudioShare");
            session.setPlaybackToLocal(new AudioAttributes.Builder()
                    .setLegacyStreamType(AudioManager.STREAM_MUSIC).build());
            session.setPlaybackState(new PlaybackState.Builder()
                    .setState(PlaybackState.STATE_PLAYING, PlaybackState.PLAYBACK_POSITION_UNKNOWN, 1).build());
            if (diagnostics) System.out.println("AUDIOSHARE_MEDIA_SESSION ready");
            boolean active = false;
            while (true) {
                boolean requested;
                synchronized (this) {
                    while (!closed && playing == active) wait();
                    if (closed) break;
                    requested = playing;
                }
                session.setActive(requested);
                active = requested;
            }
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        } catch (Exception | LinkageError e) {
            Log.w("AudioShare", "Media session unavailable", e);
            if (diagnostics) e.printStackTrace(System.out);
        } finally {
            if (session != null) session.release();
        }
    }

    private static void initializeMediaService() throws ReflectiveOperationException {
        // Recent Android initializes this in Zygote for installed apps, but app_process can skip it.
        Class<?> initializer;
        try {
            initializer = Class.forName("android.media.MediaFrameworkPlatformInitializer");
        } catch (ClassNotFoundException ignored) {
            return;
        }
        if (initializer.getMethod("getMediaServiceManager").invoke(null) == null) {
            Class<?> service = Class.forName("android.media.MediaServiceManager");
            initializer.getMethod("setMediaServiceManager", service)
                    .invoke(null, service.getConstructor().newInstance());
        }
    }

    void setPlaying(boolean playing) {
        if (this.playing == playing) return;
        synchronized (this) {
            this.playing = playing;
            notifyAll();
        }
    }

    @Override public synchronized void close() {
        closed = true;
        notifyAll();
    }
}
