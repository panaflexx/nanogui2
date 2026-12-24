/*
 * safewatch/video_stream.h -- Cross-platform hardware-accelerated RTSP
 * H.264/H.265 video stream decoder built on FFmpeg (libavformat/libavcodec).
 *
 * Uses a single shared hardware decode device across all concurrent streams:
 *   Windows 11 : D3D11VA -> DXVA2 -> CUDA -> Vulkan -> SW fallback
 *   Linux      : VAAPI -> CUDA (NVDEC) -> Vulkan -> V4L2M2M -> SW fallback
 *   macOS      : VideoToolbox -> SW fallback
 *
 * Supports true zero-copy GPU handoff (keeping decoded AVFrame in VRAM for
 * D3D11VA/WGL_NV_DX_interop2, VAAPI/DMA-BUF/EGL, and CUDA/GL interop) with
 * automatic transparent fallback to NV12 CPU staging + GPU YUV->RGBA shader.
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct AVFrame;

namespace safewatch {

enum class StreamState {
    Idle = 0,
    Connecting,
    Streaming,
    Reconnecting,
    Error
};

enum class VideoPixelFormat {
    None = 0,
    NV12,     ///< 2 planes: Y (W x H, 8-bit) + interleaved UV (W/2 x H/2, 16-bit)
    YUV420P,  ///< 3 planes: Y (W x H) + U (W/2 x H/2) + V (W/2 x H/2)
    HwD3D11,  ///< Zero-copy AV_PIX_FMT_D3D11 (ID3D11Texture2D* + slice index in hw_frame)
    HwVAAPI,  ///< Zero-copy AV_PIX_FMT_VAAPI (VASurfaceID in hw_frame)
    HwCUDA    ///< Zero-copy AV_PIX_FMT_CUDA  (CUdeviceptr NV12 planes in hw_frame)
};

/// Decoded video frame ready for GPU upload: either a ref-counted zero-copy HW
/// AVFrame (D3D11/VAAPI/CUDA) or tightly-packed planar YUV bytes (NV12/YUV420P).
struct VideoFrame {
    VideoPixelFormat format = VideoPixelFormat::None;
    int width = 0;
    int height = 0;
    bool full_range = false;  ///< JPEG / full-range [0..255] vs MPEG limited [16..235]
    bool bt709 = false;       ///< BT.709 (HD) vs BT.601 (SD) matrix
    uint64_t generation = 0;  ///< Monotonic counter incremented on every new frame

    /// Ref-counted FFmpeg hardware AVFrame (non-null only for HwD3D11/HwVAAPI/HwCUDA).
    std::shared_ptr<AVFrame> hw_frame;

    std::vector<uint8_t> plane_y;   ///< width * height bytes
    std::vector<uint8_t> plane_u;   ///< NV12: width * (height/2) interleaved UV; YUV420P: (width/2)*(height/2) U
    std::vector<uint8_t> plane_v;   ///< YUV420P only: (width/2) * (height/2) V

    bool is_hw_zero_copy() const {
        return hw_frame != nullptr &&
               (format == VideoPixelFormat::HwD3D11 ||
                format == VideoPixelFormat::HwVAAPI ||
                format == VideoPixelFormat::HwCUDA);
    }

    bool valid() const {
        if (width <= 0 || height <= 0 || format == VideoPixelFormat::None)
            return false;
        return is_hw_zero_copy() || !plane_y.empty();
    }

    void release_hw_frame() {
        hw_frame.reset();
    }
};

struct StreamStats {
    StreamState state = StreamState::Idle;
    std::string codec_name;    ///< e.g. "H.264", "H.265"
    std::string decoder_name;  ///< e.g. "D3D11VA", "VAAPI", "CUDA", "VULKAN", "SW"
    bool hw_accelerated = false;
    bool zero_copy = false;    ///< True when frames are rendered GPU-to-GPU without CPU copy
    bool has_audio = false;    ///< True if the RTSP stream carries an audio track
    bool stalled = false;      ///< True if streaming previously succeeded but frames stopped arriving
    int signal_bars = 0;       ///< 0..4 cellular-style link quality bars
    float jitter_ms = 0.0f;    ///< EWMA of |delta_wall - delta_pts| in ms
    int drops_5s = 0;          ///< Estimated dropped/corrupt frames in rolling 5s window
    float max_gap_ms = 0.0f;   ///< Worst inter-frame arrival gap in rolling 5s window
    int width = 0;
    int height = 0;
    float fps = 0.0f;
    std::string error_msg;
};

/// Fallback helper: transfer a zero-copy HW VideoFrame (`hw_frame`) to CPU planar
/// NV12/YUV420P in-place so the standard OpenGL YUV shader can upload it.
bool transfer_hw_frame_to_sw(VideoFrame &frame);

/// Single RTSP camera stream running decode on a dedicated worker thread.
/// Thread-safe: call start()/stop()/stats()/acquire_latest_frame() from the UI thread.
class RtspStream {
public:
    RtspStream();
    ~RtspStream();

    RtspStream(const RtspStream &) = delete;
    RtspStream &operator=(const RtspStream &) = delete;

    /// Start (or restart if URL changed) decoding the given RTSP URL.
    void start(const std::string &url);

    /// Signal the worker thread to stop without blocking (safe before async join).
    void request_stop();

    /// Stop decoding and join the worker thread promptly.
    void stop();

    std::string url() const;
    StreamStats stats() const;
    uint64_t frame_generation() const { return m_generation.load(std::memory_order_acquire); }

    /// Enable or mute live audio playback for this stream.
    /// `audio_owner_id` identifies this room in the shared AudioOutput sink.
    void set_audio_enabled(bool enabled, uint64_t audio_owner_id);
    bool audio_enabled() const { return m_audio_enabled.load(std::memory_order_acquire); }

    /// Report whether GPU zero-copy interop succeeded or failed on the render thread.
    /// If `active` is false after a failed interop attempt, future frames transfer
    /// off the UI thread on the decode worker thread.
    void report_zero_copy_status(bool active, bool permanently_disable = false);

    /// Swap the latest decoded frame into `out` if its generation is newer than
    /// `last_seen_gen`. Returns true if a new frame was acquired.
    bool acquire_latest_frame(VideoFrame &out, uint64_t &last_seen_gen);

    /// Global FFmpeg network/hardware initialization (safe to call multiple times).
    static void global_init();
    /// Release shared hardware decode device on application shutdown.
    static void global_shutdown();
    /// Human-readable name of the detected shared hardware accelerator (or "SW").
    static std::string detected_hw_backend();

private:
    void worker_loop(std::string url);
    void set_state(StreamState st, const std::string &err = {});

    std::string m_url;
    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_allow_zero_copy{true};
    std::atomic<bool> m_zero_copy_active{false};
    std::atomic<bool> m_audio_enabled{false};
    std::atomic<uint64_t> m_audio_owner_id{0};
    std::atomic<uint64_t> m_generation{0};
    std::thread m_thread;

    mutable std::mutex m_stats_mutex;
    StreamStats m_stats;
    std::atomic<int64_t> m_last_frame_ms{0};

    std::mutex m_frame_mutex;
    VideoFrame m_latest_frame;
};

} // namespace safewatch
