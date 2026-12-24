/*
 * safewatch/audio_output.h -- Lightweight cross-platform low-latency PCM audio
 * output sink (48 kHz, 16-bit signed interleaved stereo) for live RTSP camera audio.
 *
 * Backends:
 *   Linux      : libpulse-simple.so.0 via dlopen (works on PipeWire & PulseAudio)
 *   Windows 11 : Win32 waveOut (winmm)
 *
 * Uses a single shared output device with an active `owner_id` so switching
 * rooms immediately flushes stale audio and only plays the selected stream.
 */
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace safewatch {

class AudioOutput {
public:
    static constexpr int kSampleRate = 48000;
    static constexpr int kChannels   = 2;

    static AudioOutput &instance();

    /// Set which stream owner (e.g. room ID, or 0 for all muted) is allowed to play.
    /// Immediately flushes any queued audio from a previously active stream.
    void set_active_owner(uint64_t owner_id);
    uint64_t active_owner() const { return m_active_owner.load(std::memory_order_acquire); }

    /// Enqueue interleaved 48 kHz S16 stereo PCM samples from `owner_id`.
    /// Silently dropped if `owner_id != active_owner()` or queue exceeds latency cap.
    /// Never blocks the RTSP decode thread.
    void push_pcm(uint64_t owner_id, const int16_t *samples, size_t sample_count);

    /// Shut down the background playback thread and close the OS audio device.
    void shutdown();

private:
    AudioOutput() = default;
    ~AudioOutput();

    AudioOutput(const AudioOutput &) = delete;
    AudioOutput &operator=(const AudioOutput &) = delete;

    void ensure_started();
    void playback_loop();

    std::atomic<uint64_t> m_active_owner{0};
    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_flush_requested{false};

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<std::vector<int16_t>> m_queue;
    size_t m_queued_samples = 0;

    std::thread m_thread;
    bool m_started = false;
};

} // namespace safewatch
