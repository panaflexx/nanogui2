/*
 * safewatch/audio_output.cpp -- Cross-platform low-latency PCM audio playback
 * (Linux PulseAudio/PipeWire via dlopen libpulse-simple; Windows 11 waveOut).
 */
#include "audio_output.h"

#include <algorithm>
#include <chrono>
#include <cstring>

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <mmsystem.h>
#elif defined(__linux__)
#  include <dlfcn.h>
#endif

namespace safewatch {

namespace {

// Cap queued PCM at ~150 ms so live RTSP audio never accumulates lag.
constexpr size_t kMaxQueuedSamples =
    static_cast<size_t>(AudioOutput::kSampleRate) * AudioOutput::kChannels * 150 / 1000;

#if defined(__linux__)
// Stable PulseAudio Simple ABI (works on PipeWire-Pulse and PulseAudio).
constexpr int kPaStreamPlayback = 1;
constexpr int kPaSampleS16LE    = 3;

struct PaSampleSpec {
    int format;
    uint32_t rate;
    uint8_t channels;
};

struct PaBufferAttr {
    uint32_t maxlength;
    uint32_t tlength;
    uint32_t prebuf;
    uint32_t minreq;
    uint32_t fragsize;
};

struct PulseSimpleApi {
    bool tried = false;
    bool ok = false;
    void *(*pa_new)(const char *server, const char *name, int dir, const char *dev,
                    const char *stream_name, const PaSampleSpec *ss,
                    const void *map, const PaBufferAttr *attr, int *error) = nullptr;
    void (*pa_free)(void *s) = nullptr;
    int (*pa_write)(void *s, const void *data, size_t bytes, int *error) = nullptr;
    int (*pa_flush)(void *s, int *error) = nullptr;

    bool ensure_loaded() {
        if (tried) return ok;
        tried = true;
        void *lib = dlopen("libpulse-simple.so.0", RTLD_LAZY | RTLD_LOCAL);
        if (!lib)
            return false;
        pa_new   = reinterpret_cast<decltype(pa_new)>(dlsym(lib, "pa_simple_new"));
        pa_free  = reinterpret_cast<decltype(pa_free)>(dlsym(lib, "pa_simple_free"));
        pa_write = reinterpret_cast<decltype(pa_write)>(dlsym(lib, "pa_simple_write"));
        pa_flush = reinterpret_cast<decltype(pa_flush)>(dlsym(lib, "pa_simple_flush"));
        ok = (pa_new && pa_free && pa_write && pa_flush);
        return ok;
    }
};

PulseSimpleApi &pulse_api() {
    static PulseSimpleApi api;
    return api;
}
#endif

} // namespace

AudioOutput &AudioOutput::instance() {
    static AudioOutput inst;
    return inst;
}

AudioOutput::~AudioOutput() {
    shutdown();
}

void AudioOutput::ensure_started() {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_started)
        return;
    m_stop.store(false, std::memory_order_release);
    m_started = true;
    m_thread = std::thread(&AudioOutput::playback_loop, this);
}

void AudioOutput::set_active_owner(uint64_t owner_id) {
    uint64_t prev = m_active_owner.exchange(owner_id, std::memory_order_acq_rel);
    if (prev != owner_id) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_queue.clear();
            m_queued_samples = 0;
            m_flush_requested.store(true, std::memory_order_release);
        }
        m_cv.notify_one();
    }
}

void AudioOutput::push_pcm(uint64_t owner_id, const int16_t *samples, size_t sample_count) {
    if (owner_id == 0 || !samples || sample_count == 0)
        return;
    if (m_active_owner.load(std::memory_order_acquire) != owner_id)
        return;

    ensure_started();

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_active_owner.load(std::memory_order_acquire) != owner_id)
            return;
        // Drop oldest chunks if playback falls behind so live audio stays low-latency.
        while (!m_queue.empty() && m_queued_samples + sample_count > kMaxQueuedSamples) {
            m_queued_samples -= m_queue.front().size();
            m_queue.pop_front();
        }
        m_queue.emplace_back(samples, samples + sample_count);
        m_queued_samples += sample_count;
    }
    m_cv.notify_one();
}

void AudioOutput::shutdown() {
    m_active_owner.store(0, std::memory_order_release);
    m_stop.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_queue.clear();
        m_queued_samples = 0;
    }
    m_cv.notify_all();
    if (m_thread.joinable())
        m_thread.join();
    std::lock_guard<std::mutex> lock(m_mutex);
    m_started = false;
}

void AudioOutput::playback_loop() {
#if defined(__linux__)
    void *pa = nullptr;
    auto open_pa = [&]() -> bool {
        if (pa) return true;
        if (!pulse_api().ensure_loaded())
            return false;
        PaSampleSpec ss{};
        ss.format = kPaSampleS16LE;
        ss.rate = static_cast<uint32_t>(kSampleRate);
        ss.channels = static_cast<uint8_t>(kChannels);

        // ~60 ms target playback buffer for low-latency live audio
        const uint32_t bytes_per_sec = static_cast<uint32_t>(kSampleRate * kChannels * sizeof(int16_t));
        PaBufferAttr attr{};
        attr.maxlength = bytes_per_sec / 4;
        attr.tlength   = bytes_per_sec / 16;
        attr.prebuf    = static_cast<uint32_t>(-1);
        attr.minreq    = static_cast<uint32_t>(-1);
        attr.fragsize  = static_cast<uint32_t>(-1);

        int err = 0;
        pa = pulse_api().pa_new(nullptr, "SafeWatch", kPaStreamPlayback, nullptr,
                                "Room Audio", &ss, nullptr, &attr, &err);
        return pa != nullptr;
    };

    while (!m_stop.load(std::memory_order_acquire)) {
        std::vector<int16_t> chunk;
        bool do_flush = false;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_cv.wait_for(lock, std::chrono::milliseconds(100), [&]() {
                return m_stop.load(std::memory_order_acquire) ||
                       m_flush_requested.load(std::memory_order_acquire) ||
                       !m_queue.empty();
            });
            if (m_stop.load(std::memory_order_acquire))
                break;
            do_flush = m_flush_requested.exchange(false, std::memory_order_acq_rel);
            if (!m_queue.empty()) {
                chunk = std::move(m_queue.front());
                m_queued_samples -= chunk.size();
                m_queue.pop_front();
            }
        }

        if (do_flush && pa) {
            int err = 0;
            pulse_api().pa_flush(pa, &err);
        }
        if (chunk.empty())
            continue;
        if (!open_pa())
            continue;

        int err = 0;
        if (pulse_api().pa_write(pa, chunk.data(), chunk.size() * sizeof(int16_t), &err) < 0) {
            pulse_api().pa_free(pa);
            pa = nullptr;
        }
    }

    if (pa) {
        int err = 0;
        pulse_api().pa_flush(pa, &err);
        pulse_api().pa_free(pa);
    }

#elif defined(_WIN32)
    HWAVEOUT hwo = nullptr;
    constexpr int kNumBufs = 6;
    struct WaveSlot {
        WAVEHDR hdr{};
        std::vector<int16_t> data;
        bool prepared = false;
    };
    WaveSlot slots[kNumBufs];
    int next_slot = 0;

    auto open_wave = [&]() -> bool {
        if (hwo) return true;
        WAVEFORMATEX wf{};
        wf.wFormatTag = WAVE_FORMAT_PCM;
        wf.nChannels = static_cast<WORD>(kChannels);
        wf.nSamplesPerSec = static_cast<DWORD>(kSampleRate);
        wf.wBitsPerSample = 16;
        wf.nBlockAlign = wf.nChannels * (wf.wBitsPerSample / 8);
        wf.nAvgBytesPerSec = wf.nSamplesPerSec * wf.nBlockAlign;
        return waveOutOpen(&hwo, WAVE_MAPPER, &wf, 0, 0, CALLBACK_NULL) == MMSYSERR_NOERROR;
    };

    auto reset_wave = [&]() {
        if (!hwo) return;
        waveOutReset(hwo);
        for (int i = 0; i < kNumBufs; ++i) {
            if (slots[i].prepared) {
                waveOutUnprepareHeader(hwo, &slots[i].hdr, sizeof(WAVEHDR));
                slots[i].prepared = false;
            }
        }
    };

    while (!m_stop.load(std::memory_order_acquire)) {
        std::vector<int16_t> chunk;
        bool do_flush = false;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_cv.wait_for(lock, std::chrono::milliseconds(50), [&]() {
                return m_stop.load(std::memory_order_acquire) ||
                       m_flush_requested.load(std::memory_order_acquire) ||
                       !m_queue.empty();
            });
            if (m_stop.load(std::memory_order_acquire))
                break;
            do_flush = m_flush_requested.exchange(false, std::memory_order_acq_rel);
            if (!m_queue.empty()) {
                chunk = std::move(m_queue.front());
                m_queued_samples -= chunk.size();
                m_queue.pop_front();
            }
        }

        if (do_flush && hwo)
            reset_wave();
        if (chunk.empty())
            continue;
        if (!open_wave())
            continue;

        WaveSlot &s = slots[next_slot];
        while (s.prepared && !(s.hdr.dwFlags & WHDR_DONE) &&
               !m_stop.load(std::memory_order_acquire) &&
               !m_flush_requested.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (m_stop.load(std::memory_order_acquire))
            break;
        if (m_flush_requested.load(std::memory_order_acquire)) {
            reset_wave();
            continue;
        }
        if (s.prepared) {
            waveOutUnprepareHeader(hwo, &s.hdr, sizeof(WAVEHDR));
            s.prepared = false;
        }
        s.data = std::move(chunk);
        std::memset(&s.hdr, 0, sizeof(WAVEHDR));
        s.hdr.lpData = reinterpret_cast<LPSTR>(s.data.data());
        s.hdr.dwBufferLength = static_cast<DWORD>(s.data.size() * sizeof(int16_t));
        if (waveOutPrepareHeader(hwo, &s.hdr, sizeof(WAVEHDR)) == MMSYSERR_NOERROR) {
            s.prepared = true;
            waveOutWrite(hwo, &s.hdr, sizeof(WAVEHDR));
            next_slot = (next_slot + 1) % kNumBufs;
        }
    }

    if (hwo) {
        reset_wave();
        waveOutClose(hwo);
    }
#else
    while (!m_stop.load(std::memory_order_acquire)) {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_cv.wait_for(lock, std::chrono::milliseconds(100));
        m_queue.clear();
        m_queued_samples = 0;
    }
#endif
}

} // namespace safewatch
