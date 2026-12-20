#include <jni.h>
#include <oboe/Oboe.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <time.h>
#include <vector>

namespace {
class PcmRing final : public oboe::AudioStreamDataCallback {
public:
    explicit PcmRing(int channels) : frameBytes_(channels * sizeof(int16_t)) {}

    void allocate(uint32_t frames) {
        capacity_ = 1;
        while (capacity_ < frames) capacity_ *= 2;
        pcm_.resize(capacity_ * frameBytes_);
    }

    uint32_t capacity() const { return capacity_; }
    uint32_t head() const { return read_.load(std::memory_order_acquire); }
    uint32_t underruns() const { return underruns_.load(std::memory_order_relaxed); }
    int takeCallbackDemand() { return callbackDemand_.exchange(0, std::memory_order_relaxed); }
    void setExternalRecovery() { externalRecovery_.store(true, std::memory_order_relaxed); }
    void playbackPosition(jlong (&position)[2]) const {
        for (int attempt = 0; attempt < 8; ++attempt) {
            auto sequence = positionSequence_.load();
            if (sequence & 1) continue;
            position[0] = timedHead_.load();
            position[1] = playedNs_.load();
            if (positionSequence_.load() == sequence) return;
        }
        position[0] = 0;
        position[1] = 0;
    }
    void setTarget(uint32_t target) {
        target_.store(std::min(target, capacity_), std::memory_order_release);
    }

    uint32_t enqueue(const uint8_t* source, uint32_t frames) {
        const uint32_t limit = target_.load(std::memory_order_relaxed);
        const uint32_t written = written_.load(std::memory_order_relaxed);
        const uint32_t queued = written - head();
        if (queued >= limit) return 0;
        const uint32_t accepted = std::min(frames, limit - queued);
        const uint32_t position = written & (capacity_ - 1);
        const uint32_t contiguous = std::min(accepted, capacity_ - position);
        const size_t first = contiguous * frameBytes_;
        std::memcpy(pcm_.data() + position * frameBytes_, source, first);
        std::memcpy(pcm_.data(), source + first, (accepted - contiguous) * frameBytes_);
        written_.store(written + accepted, std::memory_order_release);
        return accepted;
    }

    oboe::DataCallbackResult onAudioReady(oboe::AudioStream* stream, void* output, int32_t frames) override {
        auto* destination = static_cast<uint8_t*>(output);
        const uint32_t read = read_.load(std::memory_order_relaxed);
        const uint32_t available = written_.load(std::memory_order_acquire) - read;
        const bool external = externalRecovery_.load(std::memory_order_relaxed);
        if (!external && refilling_
                && available < target_.load(std::memory_order_acquire)) {
            std::memset(destination, 0, frames * frameBytes_);
            return oboe::DataCallbackResult::Continue;
        }
        const uint32_t copied = std::min(static_cast<uint32_t>(frames), available);
        const uint32_t position = read & (capacity_ - 1);
        const uint32_t contiguous = std::min(copied, capacity_ - position);
        const size_t first = contiguous * frameBytes_;
        std::memcpy(destination, pcm_.data() + position * frameBytes_, first);
        std::memcpy(destination + first, pcm_.data(), (copied - contiguous) * frameBytes_);
        timespec time{};
        if ((external || copied != 0) && clock_gettime(CLOCK_MONOTONIC, &time) == 0) {
            const int64_t now = static_cast<int64_t>(time.tv_sec) * 1000000000 + time.tv_nsec;
            if (external) {
                const auto gap = std::max<int64_t>(4000000, frames * 500000000LL / stream->getSampleRate());
                recentFrames_ = recentCallback_ > 0 && now - recentCallback_ < gap
                        ? std::min<int>(capacity_, recentFrames_ + frames) : frames;
                recentCallback_ = now;
                const int recorded = callbackDemand_.load(std::memory_order_relaxed);
                if (recentFrames_ > recorded) callbackDemand_.store(recentFrames_, std::memory_order_relaxed);
            }
            if (copied != 0) {
                positionSequence_.fetch_add(1);
                timedHead_.store(read + copied);
                playedNs_.store(now);
                positionSequence_.fetch_add(1);
            }
        }
        read_.store(read + copied, std::memory_order_release);
        // The audio thread must never wait for ADB or emit uninitialized output.
        refilling_ = copied < static_cast<uint32_t>(frames);
        if (refilling_) underruns_.fetch_add(1, std::memory_order_relaxed);
        std::memset(destination + copied * frameBytes_, 0, (frames - copied) * frameBytes_);
        return oboe::DataCallbackResult::Continue;
    }

private:
    const size_t frameBytes_;
    uint32_t capacity_ = 0;
    bool refilling_ = false; // Audio callback thread only.
    int recentFrames_ = 0;
    int64_t recentCallback_ = 0;
    std::atomic<int> callbackDemand_{0};
    std::vector<uint8_t> pcm_;
    std::atomic<uint32_t> read_{0};
    std::atomic<uint32_t> positionSequence_{0};
    std::atomic<uint32_t> timedHead_{0};
    std::atomic<int64_t> playedNs_{0};
    std::atomic<uint32_t> written_{0};
    std::atomic<uint32_t> underruns_{0};
    std::atomic<bool> externalRecovery_{false};
    std::atomic<uint32_t> target_{0};
};

struct Playback {
    explicit Playback(int channels) : ring(std::make_shared<PcmRing>(channels)) {}
    ~Playback() {
        if (stream) stream->close();
    }
    std::shared_ptr<PcmRing> ring;
    std::shared_ptr<oboe::AudioStream> stream;
};

Playback* playback(jlong handle) {
    return reinterpret_cast<Playback*>(static_cast<intptr_t>(handle));
}
}  // namespace

extern "C" JNIEXPORT jlong JNICALL
Java_com_ysbing_audioshare_OboeOutput_open(JNIEnv*, jclass, jint rate, jint channels, jint frames,
                                         jint framesPerBurst) {
    if (rate < 8000 || rate > 384000 || (channels != 1 && channels != 2) || frames <= 0) return 0;
    if (framesPerBurst > 0 && framesPerBurst <= 8192) {
        oboe::DefaultStreamValues::FramesPerBurst = framesPerBurst;
    }
    auto player = std::make_unique<Playback>(channels);
    oboe::AudioStreamBuilder builder;
    builder.setDirection(oboe::Direction::Output);
    builder.setUsage(oboe::Usage::Media);
    builder.setPerformanceMode(oboe::PerformanceMode::LowLatency);
    builder.setFormat(oboe::AudioFormat::I16);
    builder.setSampleRate(rate);
    builder.setChannelCount(channels);
    builder.setDataCallback(player->ring);
    if (builder.openStream(player->stream) != oboe::Result::OK ||
            player->stream->getFormat() != oboe::AudioFormat::I16 ||
            player->stream->getSampleRate() != rate || player->stream->getChannelCount() != channels) {
        return 0;
    }
    const int burst = player->stream->getFramesPerBurst();
    player->ring->allocate(std::max(frames, burst * 2));
    return reinterpret_cast<intptr_t>(player.release());
}

extern "C" JNIEXPORT jint JNICALL
Java_com_ysbing_audioshare_OboeOutput_capacity(JNIEnv*, jclass, jlong handle) {
    return playback(handle)->ring->capacity();
}

extern "C" JNIEXPORT jint JNICALL
Java_com_ysbing_audioshare_OboeOutput_refillFrames(JNIEnv*, jclass, jlong handle) {
    const auto& stream = playback(handle)->stream;
    const int burst = std::max(stream->getFramesPerBurst(), stream->getFramesPerDataCallback());
    // OpenSL ES can request several buffers back to back on older Android devices.
    return std::max(0, burst) * (stream->getAudioApi() == oboe::AudioApi::OpenSLES ? 3 : 1);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_ysbing_audioshare_OboeOutput_takeCallbackDemand(JNIEnv*, jclass, jlong handle) {
    return playback(handle)->ring->takeCallbackDemand();
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_ysbing_audioshare_OboeOutput_usesAAudio(JNIEnv*, jclass, jlong handle) {
    return playback(handle)->stream->getAudioApi() == oboe::AudioApi::AAudio;
}

extern "C" JNIEXPORT jint JNICALL
Java_com_ysbing_audioshare_OboeOutput_playbackHead(JNIEnv*, jclass, jlong handle) {
    return static_cast<jint>(playback(handle)->ring->head());
}

extern "C" JNIEXPORT jint JNICALL
Java_com_ysbing_audioshare_OboeOutput_deviceId(JNIEnv*, jclass, jlong handle) {
    return playback(handle)->stream->getDeviceId();
}

extern "C" JNIEXPORT void JNICALL
Java_com_ysbing_audioshare_OboeOutput_readPlaybackPosition(JNIEnv* env, jclass, jlong handle, jlongArray result) {
    jlong position[2];
    playback(handle)->ring->playbackPosition(position);
    env->SetLongArrayRegion(result, 0, 2, position);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_ysbing_audioshare_OboeOutput_underrunCount(JNIEnv*, jclass, jlong handle) {
    return static_cast<jint>(playback(handle)->ring->underruns());
}

extern "C" JNIEXPORT void JNICALL
Java_com_ysbing_audioshare_OboeOutput_setQueueTarget(JNIEnv*, jclass, jlong handle, jint frames) {
    playback(handle)->ring->setTarget(frames);
}

extern "C" JNIEXPORT void JNICALL
Java_com_ysbing_audioshare_OboeOutput_setExternalRecovery(JNIEnv*, jclass, jlong handle) {
    playback(handle)->ring->setExternalRecovery();
}

extern "C" JNIEXPORT jint JNICALL
Java_com_ysbing_audioshare_OboeOutput_enqueue(JNIEnv* env, jclass, jlong handle, jobject pcm,
                                           jint offset, jint frames) {
    const auto* bytes = static_cast<const uint8_t*>(env->GetDirectBufferAddress(pcm));
    if (!bytes) return 0;
    const auto& ring = playback(handle)->ring;
    return ring->enqueue(bytes + offset, frames);
}

extern "C" JNIEXPORT jint JNICALL
Java_com_ysbing_audioshare_OboeOutput_requestStart(JNIEnv*, jclass, jlong handle) {
    return static_cast<jint>(playback(handle)->stream->requestStart());
}

extern "C" JNIEXPORT jint JNICALL
Java_com_ysbing_audioshare_OboeOutput_setPlaying(JNIEnv*, jclass, jlong handle, jboolean playing) {
    auto& stream = playback(handle)->stream;
    return static_cast<jint>(playing ? stream->start(500000000) : stream->pause(500000000));
}

extern "C" JNIEXPORT void JNICALL
Java_com_ysbing_audioshare_OboeOutput_close(JNIEnv*, jclass, jlong handle) {
    delete playback(handle);
}
