package com.ysbing.audioshare;

import android.media.AudioTimestamp;

import java.io.IOException;
import java.nio.ByteBuffer;

interface PcmOutput {
    default boolean timestamp(AudioTimestamp timestamp) { return false; }
    default void playbackPosition(AudioTimestamp position, int head) {
        position.framePosition = head & 0xffffffffL;
        position.nanoTime = System.nanoTime();
    }
    int capacityFrames();
    int head();
    default int prepareStart(int frames) { return 0; }
    default int route() { return 0; }
    default void discardWarmup() throws IOException { pause(); }
    int write(ByteBuffer pcm, int bytes) throws IOException;
    int writeAvailable(ByteBuffer pcm, int bytes) throws IOException;
    void play() throws IOException;
    void pause() throws IOException;
    void release();
}
