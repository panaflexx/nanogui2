/*
 * fourty-two/media_player.h — HTML5 <video>/<audio> decoder built on FFmpeg
 * (libavformat/libavcodec/libswresample) and reusing SafeWatch's GPU YUV
 * VideoFrame / VideoTextureRenderer and AudioOutput PCM sink.
 *
 * Supports HTTP/HTTPS progressive MP4/WebM/Ogg/MP3 and HLS (.m3u8) streams
 * with play/pause/seek/mute/volume/loop/playbackRate and standard HTML5 media
 * lifecycle events.
 */
#pragma once

#ifdef FT_HAVE_FFMPEG
#include "../safewatch/video_stream.h"
#endif

#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ft {

struct MediaSnapshot {
    bool        paused = true;
    bool        ended = false;
    bool        seeking = false;
    bool        muted = false;
    bool        loop = false;
    bool        has_error = false;
    bool        has_frame = false;
    double      current_time = 0.0;
    double      duration = std::numeric_limits<double>::quiet_NaN();
    double      volume = 1.0;
    double      playback_rate = 1.0;
    double      buffered_start = 0.0;
    double      buffered_end = 0.0;
    double      played_start = 0.0;
    double      played_end = 0.0;
    int         ready_state = 0;    // HTMLMediaElement.HAVE_*
    int         network_state = 0;  // HTMLMediaElement.NETWORK_*
    int         video_width = 0;
    int         video_height = 0;
    std::string current_src;
};

class MediaPlayer {
public:
    MediaPlayer();
    ~MediaPlayer();

    MediaPlayer(const MediaPlayer &) = delete;
    MediaPlayer &operator=(const MediaPlayer &) = delete;

    static bool is_supported();
    static std::string can_play_type(const std::string &mime);
    static void global_init();
    static void global_shutdown();

    /// Open (or reopen if URL changed) a media URL on the worker thread.
    void load(const std::string &abs_url, const std::string &user_agent = "");

    /// Playback controls (thread-safe, callable from GUI/JS thread).
    void play();
    void pause();
    void seek(double seconds);
    void set_muted(bool muted);
    void set_volume(double volume);
    void set_loop(bool loop);
    void set_playback_rate(double rate);

    /// Stop decoding and join worker thread promptly.
    void stop();

    /// Snapshot of current HTMLMediaElement state for JS & UI.
    MediaSnapshot snapshot() const;

    /// Drain queued HTML5 media event names ("loadedmetadata", "canplay", "playing", ...).
    std::vector<std::string> drain_events();

    bool is_playing() const { return !m_paused.load(std::memory_order_acquire); }

#ifdef FT_HAVE_FFMPEG
    /// Swap latest decoded YUV frame into `out` if generation > `last_seen_gen`.
    bool acquire_latest_frame(safewatch::VideoFrame &out, uint64_t &last_seen_gen);
    uint64_t frame_generation() const { return m_frame_gen.load(std::memory_order_acquire); }
#endif

private:
    void push_event(const std::string &ev);
    void update_audio_focus();

#ifdef FT_HAVE_FFMPEG
    void worker_loop(std::string url, std::string ua);
#endif

    uint64_t m_audio_owner = 0;
    std::string m_url;
    std::string m_ua;

    std::atomic<bool>   m_stop{false};
    std::atomic<bool>   m_io_abort{false};
    std::atomic<bool>   m_paused{true};
    std::atomic<bool>   m_muted{false};
    std::atomic<bool>   m_loop{false};
    std::atomic<double> m_volume{1.0};
    std::atomic<double> m_playback_rate{1.0};

    std::mutex              m_ctrl_mtx;
    std::condition_variable m_ctrl_cv;
    bool                    m_seek_pending = false;
    double                  m_seek_target = 0.0;

    mutable std::mutex m_state_mtx;
    MediaSnapshot      m_snap;

    std::mutex               m_ev_mtx;
    std::vector<std::string> m_events;

#ifdef FT_HAVE_FFMPEG
    std::mutex            m_frame_mtx;
    safewatch::VideoFrame m_latest_frame;
    std::atomic<uint64_t> m_frame_gen{0};
    std::thread           m_thread;
#endif
};

} // namespace ft
