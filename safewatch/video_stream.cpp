/*
 * safewatch/video_stream.cpp -- Cross-platform hardware-accelerated RTSP
 * H.264/H.265 decoder built on FFmpeg (libavformat/libavcodec/libavutil).
 */
#include "video_stream.h"
#include "audio_output.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>

#ifdef SAFEWATCH_HAS_FFMPEG
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
#include <libswresample/swresample.h>
}
#endif

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  ifdef SAFEWATCH_HAS_FFMPEG
#    include <d3d11.h>
#    include <d3d10.h>
extern "C" {
#    include <libavutil/hwcontext_d3d11va.h>
}
#  endif
#else
#  include <arpa/inet.h>
#  include <netdb.h>
#  include <sys/socket.h>
#  include <sys/types.h>
#endif

namespace safewatch {

#ifdef SAFEWATCH_HAS_FFMPEG

namespace {

using SteadyClock = std::chrono::steady_clock;

/// Shared hardware device context reused by all concurrent RtspStream decoders.
struct SharedHwDevice {
    std::mutex mutex;
    bool probed = false;
    AVBufferRef *device_ctx = nullptr;
    AVHWDeviceType type = AV_HWDEVICE_TYPE_NONE;
    std::string name = "SW";

    void ensure_probed() {
        std::lock_guard<std::mutex> lock(mutex);
        if (probed)
            return;
        probed = true;

        // Platform-preferred hardware decode device priority order.
        static const AVHWDeviceType kCandidates[] = {
#if defined(_WIN32)
            AV_HWDEVICE_TYPE_D3D11VA,
            AV_HWDEVICE_TYPE_DXVA2,
            AV_HWDEVICE_TYPE_CUDA,
            AV_HWDEVICE_TYPE_VULKAN,
#elif defined(__APPLE__)
            AV_HWDEVICE_TYPE_VIDEOTOOLBOX,
#else
            AV_HWDEVICE_TYPE_VAAPI,
            AV_HWDEVICE_TYPE_CUDA,
            AV_HWDEVICE_TYPE_VULKAN,
#endif
        };

        for (AVHWDeviceType cand : kCandidates) {
            // Confirm this FFmpeg build actually compiled in the device type.
            bool supported = false;
            for (AVHWDeviceType t = av_hwdevice_iterate_types(AV_HWDEVICE_TYPE_NONE);
                 t != AV_HWDEVICE_TYPE_NONE;
                 t = av_hwdevice_iterate_types(t)) {
                if (t == cand) {
                    supported = true;
                    break;
                }
            }
            if (!supported)
                continue;

            AVBufferRef *ctx = nullptr;
            const char *dev = nullptr;
#if !defined(_WIN32) && !defined(__APPLE__)
            if (cand == AV_HWDEVICE_TYPE_VAAPI)
                dev = "/dev/dri/renderD128";
#endif
            if (av_hwdevice_ctx_create(&ctx, cand, dev, nullptr, 0) == 0 && ctx) {
#if defined(_WIN32)
                // Enable D3D11 multithread protection so decode threads and the
                // OpenGL render thread (VideoProcessorBlt + WGL interop) can safely
                // share the single D3D11 device across 20 concurrent streams.
                if (cand == AV_HWDEVICE_TYPE_D3D11VA) {
                    auto *dev_ctx = reinterpret_cast<AVHWDeviceContext *>(ctx->data);
                    auto *d3d11 = reinterpret_cast<AVD3D11VADeviceContext *>(dev_ctx->hwctx);
                    if (d3d11 && d3d11->device) {
                        ID3D10Multithread *mt = nullptr;
                        if (SUCCEEDED(d3d11->device->QueryInterface(__uuidof(ID3D10Multithread),
                                                                    reinterpret_cast<void **>(&mt))) && mt) {
                            mt->SetMultithreadProtected(TRUE);
                            mt->Release();
                        }
                    }
                }
#endif
                device_ctx = ctx;
                type = cand;
                const char *tname = av_hwdevice_get_type_name(cand);
                name = tname ? tname : "HW";
                for (char &c : name)
                    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                break;
            }
        }
    }

    void shutdown() {
        std::lock_guard<std::mutex> lock(mutex);
        if (device_ctx) {
            av_buffer_unref(&device_ctx);
            device_ctx = nullptr;
        }
        type = AV_HWDEVICE_TYPE_NONE;
        name = "SW";
        probed = false;
    }
};

SharedHwDevice &shared_hw() {
    static SharedHwDevice inst;
    return inst;
}

/// For plain `rtsp://` URLs, resolve hostname preferring IPv4 (AF_INET) so
/// mDNS `.local` hosts with unreachable IPv6 link-local addresses do not stall
/// TCP connect for 60+ seconds waiting on SYN timeout.
std::string resolve_rtsp_ipv4_if_possible(const std::string &url) {
    const std::string prefix = "rtsp://";
    if (url.rfind(prefix, 0) != 0)
        return url;

    size_t auth_start = prefix.size();
    size_t path_pos = url.find('/', auth_start);
    size_t auth_end = (path_pos == std::string::npos) ? url.size() : path_pos;
    std::string authority = url.substr(auth_start, auth_end - auth_start);

    // Preserve optional user:pass@ prefix.
    std::string userinfo;
    size_t at_pos = authority.rfind('@');
    std::string hostport = authority;
    if (at_pos != std::string::npos) {
        userinfo = authority.substr(0, at_pos + 1);
        hostport = authority.substr(at_pos + 1);
    }

    // Skip IPv6 bracket literals like [::1]:554
    if (hostport.empty() || hostport.front() == '[')
        return url;

    std::string host = hostport;
    std::string port_part;
    size_t colon = hostport.rfind(':');
    if (colon != std::string::npos) {
        host = hostport.substr(0, colon);
        port_part = hostport.substr(colon);
    }

    // Already an IPv4 literal?
    struct in_addr addr4{};
    if (inet_pton(AF_INET, host.c_str(), &addr4) == 1)
        return url;

    struct addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res)
        return url;

    char ipbuf[INET_ADDRSTRLEN] = {};
    auto *sin = reinterpret_cast<struct sockaddr_in *>(res->ai_addr);
    const char *ok = inet_ntop(AF_INET, &sin->sin_addr, ipbuf, sizeof(ipbuf));
    freeaddrinfo(res);
    if (!ok || ipbuf[0] == '\0')
        return url;

    std::string rest = (path_pos == std::string::npos) ? "" : url.substr(path_pos);
    return prefix + userinfo + std::string(ipbuf) + port_part + rest;
}

struct InterruptCtx {
    std::atomic<bool> *stop_flag = nullptr;
    SteadyClock::time_point deadline{};
    bool has_deadline = false;
};

int avio_interrupt_cb(void *opaque) {
    auto *ic = static_cast<InterruptCtx *>(opaque);
    if (!ic)
        return 0;
    if (ic->stop_flag && ic->stop_flag->load(std::memory_order_relaxed))
        return 1;
    if (ic->has_deadline && SteadyClock::now() >= ic->deadline)
        return 1;
    return 0;
}

struct HwFormatChoice {
    AVPixelFormat hw_pix_fmt = AV_PIX_FMT_NONE;
    bool tried_hw = false;
    bool fell_back_to_sw = false;
};

AVPixelFormat get_hw_format_cb(AVCodecContext *ctx, const AVPixelFormat *pix_fmts) {
    auto *choice = static_cast<HwFormatChoice *>(ctx->opaque);
    if (choice && choice->hw_pix_fmt != AV_PIX_FMT_NONE && !choice->tried_hw) {
        for (const AVPixelFormat *p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
            if (*p == choice->hw_pix_fmt) {
                choice->tried_hw = true;
                return *p;
            }
        }
    }
    // Fall back to a planar software format supported by our GPU shader.
    if (choice)
        choice->fell_back_to_sw = true;
    for (const AVPixelFormat *p = pix_fmts; *p != AV_PIX_FMT_NONE; ++p) {
        if (*p == AV_PIX_FMT_NV12 || *p == AV_PIX_FMT_YUV420P || *p == AV_PIX_FMT_YUVJ420P)
            return *p;
    }
    return pix_fmts[0];
}

std::string pretty_codec_name(AVCodecID id) {
    switch (id) {
    case AV_CODEC_ID_H264: return "H.264";
    case AV_CODEC_ID_HEVC: return "H.265";
    case AV_CODEC_ID_AV1:  return "AV1";
    case AV_CODEC_ID_VP9:  return "VP9";
    case AV_CODEC_ID_MJPEG: return "MJPEG";
    default: {
        const char *n = avcodec_get_name(id);
        return n ? std::string(n) : "Video";
    }
    }
}

void copy_plane_rows(uint8_t *dst, const uint8_t *src, int row_bytes, int src_stride, int rows) {
    if (src_stride == row_bytes) {
        std::memcpy(dst, src, static_cast<size_t>(row_bytes) * static_cast<size_t>(rows));
    } else {
        for (int y = 0; y < rows; ++y)
            std::memcpy(dst + static_cast<size_t>(y) * row_bytes,
                        src + static_cast<size_t>(y) * src_stride,
                        static_cast<size_t>(row_bytes));
    }
}

/// Convert an AVFrame (in system memory: NV12, YUV420P, YUVJ420P, or P010) into
/// our tightly-packed planar VideoFrame ready for OpenGL upload.
bool pack_video_frame(const AVFrame *src, VideoFrame &dst, uint64_t generation) {
    const int w = src->width;
    const int h = src->height;
    if (w <= 0 || h <= 0)
        return false;

    const int cw = (w + 1) / 2;
    const int ch = (h + 1) / 2;

    dst.width = w;
    dst.height = h;
    dst.generation = generation;
    dst.full_range = (src->color_range == AVCOL_RANGE_JPEG ||
                      src->format == AV_PIX_FMT_YUVJ420P);
    if (src->colorspace == AVCOL_SPC_BT709)
        dst.bt709 = true;
    else if (src->colorspace == AVCOL_SPC_BT470BG || src->colorspace == AVCOL_SPC_SMPTE170M)
        dst.bt709 = false;
    else
        dst.bt709 = (h >= 720);

    if (src->format == AV_PIX_FMT_NV12) {
        dst.format = VideoPixelFormat::NV12;
        dst.plane_y.resize(static_cast<size_t>(w) * h);
        dst.plane_u.resize(static_cast<size_t>(cw * 2) * ch);
        dst.plane_v.clear();
        copy_plane_rows(dst.plane_y.data(), src->data[0], w, src->linesize[0], h);
        copy_plane_rows(dst.plane_u.data(), src->data[1], cw * 2, src->linesize[1], ch);
        return true;
    }

    if (src->format == AV_PIX_FMT_YUV420P || src->format == AV_PIX_FMT_YUVJ420P) {
        dst.format = VideoPixelFormat::YUV420P;
        dst.plane_y.resize(static_cast<size_t>(w) * h);
        dst.plane_u.resize(static_cast<size_t>(cw) * ch);
        dst.plane_v.resize(static_cast<size_t>(cw) * ch);
        copy_plane_rows(dst.plane_y.data(), src->data[0], w, src->linesize[0], h);
        copy_plane_rows(dst.plane_u.data(), src->data[1], cw, src->linesize[1], ch);
        copy_plane_rows(dst.plane_v.data(), src->data[2], cw, src->linesize[2], ch);
        return true;
    }

    // 10-bit HEVC Main10 hardware decode often outputs P010LE (16-bit MSBs).
    // Downshift cleanly to 8-bit NV12 so our GL_R8/GL_RG8 shader renders it.
    if (src->format == AV_PIX_FMT_P010LE) {
        dst.format = VideoPixelFormat::NV12;
        dst.plane_y.resize(static_cast<size_t>(w) * h);
        dst.plane_u.resize(static_cast<size_t>(cw * 2) * ch);
        dst.plane_v.clear();
        for (int y = 0; y < h; ++y) {
            const auto *row = reinterpret_cast<const uint16_t *>(src->data[0] + y * src->linesize[0]);
            uint8_t *out = dst.plane_y.data() + static_cast<size_t>(y) * w;
            for (int x = 0; x < w; ++x)
                out[x] = static_cast<uint8_t>(row[x] >> 8);
        }
        for (int y = 0; y < ch; ++y) {
            const auto *row = reinterpret_cast<const uint16_t *>(src->data[1] + y * src->linesize[1]);
            uint8_t *out = dst.plane_u.data() + static_cast<size_t>(y) * (cw * 2);
            for (int x = 0; x < cw * 2; ++x)
                out[x] = static_cast<uint8_t>(row[x] >> 8);
        }
        return true;
    }

    return false;
}

/// Wrap a hardware AVFrame (D3D11, VAAPI, or CUDA) as a ref-counted zero-copy
/// VideoFrame without downloading pixels to CPU RAM.
bool wrap_hw_zero_copy_frame(const AVFrame *src, VideoFrame &dst, uint64_t generation) {
    VideoPixelFormat zc_fmt = VideoPixelFormat::None;
#if defined(_WIN32)
    if (src->format == AV_PIX_FMT_D3D11)
        zc_fmt = VideoPixelFormat::HwD3D11;
#elif defined(__linux__)
    if (src->format == AV_PIX_FMT_VAAPI)
        zc_fmt = VideoPixelFormat::HwVAAPI;
    else if (src->format == AV_PIX_FMT_CUDA)
        zc_fmt = VideoPixelFormat::HwCUDA;
#endif
    if (zc_fmt == VideoPixelFormat::None || !src->hw_frames_ctx)
        return false;

    AVFrame *cloned = av_frame_clone(src);
    if (!cloned)
        return false;

    dst.format = zc_fmt;
    dst.width = src->width;
    dst.height = src->height;
    dst.generation = generation;
    dst.full_range = (src->color_range == AVCOL_RANGE_JPEG);
    if (src->colorspace == AVCOL_SPC_BT709)
        dst.bt709 = true;
    else if (src->colorspace == AVCOL_SPC_BT470BG || src->colorspace == AVCOL_SPC_SMPTE170M)
        dst.bt709 = false;
    else
        dst.bt709 = (src->height >= 720);

    dst.hw_frame = std::shared_ptr<AVFrame>(cloned, [](AVFrame *f) {
        if (f) av_frame_free(&f);
    });
    dst.plane_y.clear();
    dst.plane_u.clear();
    dst.plane_v.clear();
    return true;
}

struct QualityTracker {
    double expected_period_ms = 33.33;
    double jitter_ewma_ms = 0.0;
    bool have_prev_wall = false;
    bool have_prev_pts = false;
    SteadyClock::time_point last_wall{};
    double last_pts_sec = 0.0;

    std::deque<SteadyClock::time_point> drop_events;
    std::deque<std::pair<SteadyClock::time_point, float>> gap_samples;

    int displayed_bars = 0;
    SteadyClock::time_point last_bar_change{};

    void set_nominal_fps(double fps) {
        if (fps >= 2.0 && fps <= 120.0)
            expected_period_ms = 1000.0 / fps;
    }

    void record_error(SteadyClock::time_point now) {
        drop_events.push_back(now);
        prune(now);
        recompute_bars(now);
    }

    void record_frame(SteadyClock::time_point now, bool has_pts, double pts_sec, bool corrupt) {
        if (corrupt)
            drop_events.push_back(now);

        double wall_gap_ms = 0.0;
        if (have_prev_wall) {
            wall_gap_ms = std::chrono::duration<double, std::milli>(now - last_wall).count();
            gap_samples.emplace_back(now, static_cast<float>(wall_gap_ms));
        }
        last_wall = now;

        if (has_pts) {
            if (have_prev_pts && pts_sec > last_pts_sec) {
                double dpts_ms = (pts_sec - last_pts_sec) * 1000.0;
                if (dpts_ms > 1.8 * expected_period_ms && dpts_ms < 10000.0) {
                    int missed = std::clamp(
                        static_cast<int>(std::llround(dpts_ms / expected_period_ms)) - 1,
                        1, 10);
                    for (int i = 0; i < missed; ++i)
                        drop_events.push_back(now);
                } else if (dpts_ms >= 8.0 && dpts_ms <= 500.0) {
                    expected_period_ms = expected_period_ms * 0.90 + dpts_ms * 0.10;
                }
                if (have_prev_wall) {
                    double sample_j = std::abs(wall_gap_ms - dpts_ms);
                    jitter_ewma_ms = jitter_ewma_ms * 0.85 + sample_j * 0.15;
                }
            }
            last_pts_sec = pts_sec;
            have_prev_pts = true;
        } else if (have_prev_wall) {
            double sample_j = std::abs(wall_gap_ms - expected_period_ms);
            jitter_ewma_ms = jitter_ewma_ms * 0.85 + sample_j * 0.15;
        }

        have_prev_wall = true;
        prune(now);
        recompute_bars(now);
    }

    float max_gap_ms() const {
        float mg = 0.0f;
        for (const auto &s : gap_samples)
            if (s.second > mg) mg = s.second;
        return mg;
    }

    int drops_5s() const { return static_cast<int>(drop_events.size()); }

private:
    void prune(SteadyClock::time_point now) {
        const auto cutoff = now - std::chrono::seconds(5);
        while (!drop_events.empty() && drop_events.front() < cutoff)
            drop_events.pop_front();
        while (!gap_samples.empty() && gap_samples.front().first < cutoff)
            gap_samples.pop_front();
    }

    void recompute_bars(SteadyClock::time_point now) {
        const float mg = max_gap_ms();
        const int drops = drops_5s();
        const double j = jitter_ewma_ms;

        int raw = 1;
        if (j < 25.0 && drops == 0 && mg < 150.0f)
            raw = 4;
        else if (j < 60.0 && drops <= 1 && mg < 400.0f)
            raw = 3;
        else if (j < 150.0 && drops <= 5 && mg < 1000.0f)
            raw = 2;
        else
            raw = 1;

        if (displayed_bars == 0) {
            displayed_bars = raw;
            last_bar_change = now;
        } else if (raw < displayed_bars) {
            // Drop immediately so operators see degradation without lag.
            displayed_bars = raw;
            last_bar_change = now;
        } else if (raw > displayed_bars) {
            // Hysteresis: require 2.5s of sustained stability before stepping up.
            if (now - last_bar_change >= std::chrono::milliseconds(2500)) {
                ++displayed_bars;
                last_bar_change = now;
            }
        }
    }
};

std::string av_err_str(int errnum) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(errnum, buf, sizeof(buf));
    return buf;
}

} // namespace

void RtspStream::global_init() {
    static std::once_flag once;
    std::call_once(once, []() {
        av_log_set_level(AV_LOG_ERROR);
        avformat_network_init();
        shared_hw().ensure_probed();
    });
}

void RtspStream::global_shutdown() {
    AudioOutput::instance().shutdown();
    shared_hw().shutdown();
    avformat_network_deinit();
}

std::string RtspStream::detected_hw_backend() {
    shared_hw().ensure_probed();
    std::lock_guard<std::mutex> lock(shared_hw().mutex);
    return shared_hw().name;
}

bool transfer_hw_frame_to_sw(VideoFrame &frame) {
    if (!frame.is_hw_zero_copy() || !frame.hw_frame)
        return frame.valid();

    AVFrame *sw = av_frame_alloc();
    if (!sw)
        return false;

    bool ok = false;
    if (av_hwframe_transfer_data(sw, frame.hw_frame.get(), 0) == 0) {
        sw->color_range = frame.hw_frame->color_range;
        sw->colorspace = frame.hw_frame->colorspace;
        ok = pack_video_frame(sw, frame, frame.generation);
    }
    av_frame_free(&sw);
    frame.hw_frame.reset();
    return ok;
}

#else // !SAFEWATCH_HAS_FFMPEG

bool transfer_hw_frame_to_sw(VideoFrame &frame) {
    return frame.valid();
}

void RtspStream::global_init() {}
void RtspStream::global_shutdown() {}
std::string RtspStream::detected_hw_backend() { return "NONE"; }

#endif // SAFEWATCH_HAS_FFMPEG

RtspStream::RtspStream() = default;

RtspStream::~RtspStream() {
    stop();
}

void RtspStream::start(const std::string &url) {
    if (url == m_url && m_thread.joinable())
        return;
    stop();
    m_url = url;
    if (m_url.empty()) {
        set_state(StreamState::Idle);
        return;
    }
    m_stop.store(false, std::memory_order_release);
    set_state(StreamState::Connecting);
    m_thread = std::thread(&RtspStream::worker_loop, this, m_url);
}

void RtspStream::request_stop() {
    m_stop.store(true, std::memory_order_release);
}

void RtspStream::stop() {
    m_stop.store(true, std::memory_order_release);
    if (m_thread.joinable())
        m_thread.join();
    m_url.clear();
    m_last_frame_ms.store(0, std::memory_order_release);
    m_zero_copy_active.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(m_frame_mutex);
        m_latest_frame.release_hw_frame();
        m_latest_frame.generation = 0;
    }
    set_state(StreamState::Idle);
}

void RtspStream::set_audio_enabled(bool enabled, uint64_t audio_owner_id) {
    m_audio_owner_id.store(audio_owner_id, std::memory_order_release);
    m_audio_enabled.store(enabled, std::memory_order_release);
}

void RtspStream::report_zero_copy_status(bool active, bool permanently_disable) {
    m_zero_copy_active.store(active, std::memory_order_release);
    if (permanently_disable)
        m_allow_zero_copy.store(false, std::memory_order_release);
}

std::string RtspStream::url() const {
    return m_url;
}

StreamStats RtspStream::stats() const {
    std::lock_guard<std::mutex> lock(m_stats_mutex);
    StreamStats out = m_stats;
    out.zero_copy = out.hw_accelerated && m_zero_copy_active.load(std::memory_order_acquire);
    if (out.state == StreamState::Streaming) {
        int64_t last_ms = m_last_frame_ms.load(std::memory_order_acquire);
        if (last_ms > 0) {
            auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
            if (now_ms - last_ms > 2500) {
                out.stalled = true;
                out.fps = 0.0f;
                out.signal_bars = 1;
            }
        }
    } else {
        out.signal_bars = 0;
    }
    return out;
}

void RtspStream::set_state(StreamState st, const std::string &err) {
    std::lock_guard<std::mutex> lock(m_stats_mutex);
    m_stats.state = st;
    m_stats.error_msg = err;
    m_stats.stalled = false;
    if (st != StreamState::Streaming) {
        m_stats.fps = 0.0f;
        m_stats.signal_bars = 0;
        m_stats.jitter_ms = 0.0f;
        m_stats.drops_5s = 0;
        m_stats.max_gap_ms = 0.0f;
    }
}

bool RtspStream::acquire_latest_frame(VideoFrame &out, uint64_t &last_seen_gen) {
    uint64_t cur = m_generation.load(std::memory_order_acquire);
    if (cur == 0 || cur == last_seen_gen)
        return false;
    std::lock_guard<std::mutex> lock(m_frame_mutex);
    if (!m_latest_frame.valid() || m_latest_frame.generation == last_seen_gen)
        return false;
    std::swap(out, m_latest_frame);
    m_latest_frame.generation = 0;
    last_seen_gen = out.generation;
    return true;
}

void RtspStream::worker_loop(std::string url) {
#ifndef SAFEWATCH_HAS_FFMPEG
    (void)url;
    set_state(StreamState::Error, "FFmpeg support not compiled");
    return;
#else
    global_init();

    int reconnect_delay_ms = 1000;
    VideoFrame staging;

    while (!m_stop.load(std::memory_order_acquire)) {
        set_state(reconnect_delay_ms > 1000 ? StreamState::Reconnecting : StreamState::Connecting);

        std::string connect_url = resolve_rtsp_ipv4_if_possible(url);

        AVFormatContext *fmt_ctx = avformat_alloc_context();
        if (!fmt_ctx) {
            set_state(StreamState::Error, "Failed to allocate AVFormatContext");
            return;
        }

        InterruptCtx ictx;
        ictx.stop_flag = &m_stop;
        ictx.deadline = SteadyClock::now() + std::chrono::seconds(8);
        ictx.has_deadline = true;
        fmt_ctx->interrupt_callback.callback = avio_interrupt_cb;
        fmt_ctx->interrupt_callback.opaque = &ictx;
        fmt_ctx->flags |= AVFMT_FLAG_NOBUFFER;
        fmt_ctx->probesize = 262144;
        fmt_ctx->max_analyze_duration = 500000; // 0.5s max probe so we don't burn a full GOP

        AVDictionary *opts = nullptr;
        av_dict_set(&opts, "rtsp_transport", "tcp", 0);
        av_dict_set(&opts, "allowed_media_types", "video+audio", 0);
        av_dict_set(&opts, "fflags", "nobuffer", 0);
        av_dict_set(&opts, "flags", "low_delay", 0);
        av_dict_set(&opts, "max_delay", "500000", 0);
        av_dict_set(&opts, "rw_timeout", "5000000", 0);
        av_dict_set(&opts, "timeout", "5000000", 0);
        av_dict_set(&opts, "probesize", "262144", 0);
        av_dict_set(&opts, "analyzeduration", "500000", 0);

        int ret = avformat_open_input(&fmt_ctx, connect_url.c_str(), nullptr, &opts);
        av_dict_free(&opts);

        if (ret < 0) {
            avformat_free_context(fmt_ctx);
            if (m_stop.load(std::memory_order_acquire))
                break;
            set_state(StreamState::Reconnecting, av_err_str(ret));
            // Interruptible sleep before reconnect
            for (int slept = 0; slept < reconnect_delay_ms && !m_stop.load(std::memory_order_acquire); slept += 100)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            reconnect_delay_ms = std::min(reconnect_delay_ms * 2, 4000);
            continue;
        }

        ictx.deadline = SteadyClock::now() + std::chrono::seconds(8);
        // If the SDP already gave us codec + extradata (common for MediaMTX/H.264/H.265),
        // keep stream info probing brief so we catch the very next keyframe immediately.
        ret = avformat_find_stream_info(fmt_ctx, nullptr);
        if (ret < 0) {
            avformat_close_input(&fmt_ctx);
            if (m_stop.load(std::memory_order_acquire))
                break;
            set_state(StreamState::Reconnecting, "Stream info: " + av_err_str(ret));
            for (int slept = 0; slept < reconnect_delay_ms && !m_stop.load(std::memory_order_acquire); slept += 100)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            reconnect_delay_ms = std::min(reconnect_delay_ms * 2, 4000);
            continue;
        }

        const AVCodec *codec = nullptr;
        int video_idx = av_find_best_stream(fmt_ctx, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
        if (video_idx < 0 || !codec) {
            avformat_close_input(&fmt_ctx);
            if (m_stop.load(std::memory_order_acquire))
                break;
            set_state(StreamState::Reconnecting, "No video stream found");
            for (int slept = 0; slept < reconnect_delay_ms && !m_stop.load(std::memory_order_acquire); slept += 100)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            reconnect_delay_ms = std::min(reconnect_delay_ms * 2, 4000);
            continue;
        }

        const AVCodec *audio_codec = nullptr;
        int audio_idx = av_find_best_stream(fmt_ctx, AVMEDIA_TYPE_AUDIO, -1, video_idx, &audio_codec, 0);
        AVCodecContext *audio_dec_ctx = nullptr;
        SwrContext *swr_ctx = nullptr;
        if (audio_idx >= 0 && audio_codec) {
            audio_dec_ctx = avcodec_alloc_context3(audio_codec);
            if (audio_dec_ctx) {
                if (avcodec_parameters_to_context(audio_dec_ctx, fmt_ctx->streams[audio_idx]->codecpar) < 0 ||
                    avcodec_open2(audio_dec_ctx, audio_codec, nullptr) < 0) {
                    avcodec_free_context(&audio_dec_ctx);
                    audio_idx = -1;
                }
            } else {
                audio_idx = -1;
            }
        }

        // Discard non-video/audio streams (e.g. ONVIF metadata) so they aren't buffered.
        for (unsigned i = 0; i < fmt_ctx->nb_streams; ++i) {
            int idx = static_cast<int>(i);
            if (idx != video_idx && idx != audio_idx)
                fmt_ctx->streams[i]->discard = AVDISCARD_ALL;
        }

        AVStream *vstream = fmt_ctx->streams[video_idx];

        // Try hardware decode via shared HW device first; if unavailable on Linux
        // ARM/SBC, check V4L2 M2M wrapper codec; otherwise fall back cleanly to SW.
        AVCodecContext *dec_ctx = nullptr;
        HwFormatChoice hw_choice;
        std::string active_hw_name = "SW";
        bool using_hw = false;

        auto open_decoder = [&](const AVCodec *use_codec, bool attach_shared_hw) -> bool {
            AVCodecContext *c = avcodec_alloc_context3(use_codec);
            if (!c)
                return false;
            if (avcodec_parameters_to_context(c, vstream->codecpar) < 0) {
                avcodec_free_context(&c);
                return false;
            }
            c->flags |= AV_CODEC_FLAG_LOW_DELAY;
            c->flags2 |= AV_CODEC_FLAG2_FAST;

            hw_choice = HwFormatChoice{};
            if (attach_shared_hw) {
                std::lock_guard<std::mutex> lock(shared_hw().mutex);
                if (shared_hw().device_ctx && shared_hw().type != AV_HWDEVICE_TYPE_NONE) {
                    for (int i = 0;; ++i) {
                        const AVCodecHWConfig *cfg = avcodec_get_hw_config(use_codec, i);
                        if (!cfg)
                            break;
                        if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) &&
                            cfg->device_type == shared_hw().type) {
                            hw_choice.hw_pix_fmt = cfg->pix_fmt;
                            c->hw_device_ctx = av_buffer_ref(shared_hw().device_ctx);
                            c->extra_hw_frames = 6; // Headroom for 1-2 ref-counted zero-copy frames across 20 streams
                            c->opaque = &hw_choice;
                            c->get_format = get_hw_format_cb;
                            active_hw_name = shared_hw().name;
                            using_hw = true;
                            break;
                        }
                    }
                }
            }
            if (!using_hw) {
                // Limit SW threads per stream so 20 streams don't oversubscribe CPU cores.
                c->thread_count = 2;
                c->thread_type = FF_THREAD_SLICE;
            }

            if (avcodec_open2(c, use_codec, nullptr) < 0) {
                avcodec_free_context(&c);
                using_hw = false;
                active_hw_name = "SW";
                return false;
            }
            dec_ctx = c;
            return true;
        };

        // 1. Try standard codec + shared HW device (D3D11VA / VAAPI / CUDA / Vulkan / VideoToolbox)
        bool opened = open_decoder(codec, true);

#if !defined(_WIN32) && !defined(__APPLE__)
        // 2. If no device-based HW accel was attached, try Linux V4L2 M2M hardware wrapper.
        if (opened && !using_hw) {
            const char *v4l2_name = nullptr;
            if (vstream->codecpar->codec_id == AV_CODEC_ID_H264)
                v4l2_name = "h264_v4l2m2m";
            else if (vstream->codecpar->codec_id == AV_CODEC_ID_HEVC)
                v4l2_name = "hevc_v4l2m2m";
            if (v4l2_name) {
                if (const AVCodec *m2m = avcodec_find_decoder_by_name(v4l2_name)) {
                    AVCodecContext *saved = dec_ctx;
                    dec_ctx = nullptr;
                    if (open_decoder(m2m, false)) {
                        avcodec_free_context(&saved);
                        using_hw = true;
                        active_hw_name = "V4L2M2M";
                    } else {
                        dec_ctx = saved;
                    }
                }
            }
        }
#endif

        // 3. Fallback to pure software decode if opening with HW failed.
        if (!opened) {
            active_hw_name = "SW";
            using_hw = false;
            opened = open_decoder(codec, false);
        }

        if (!opened || !dec_ctx) {
            if (audio_dec_ctx) avcodec_free_context(&audio_dec_ctx);
            avformat_close_input(&fmt_ctx);
            if (m_stop.load(std::memory_order_acquire))
                break;
            set_state(StreamState::Reconnecting, "Failed to open decoder");
            for (int slept = 0; slept < reconnect_delay_ms && !m_stop.load(std::memory_order_acquire); slept += 100)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            reconnect_delay_ms = std::min(reconnect_delay_ms * 2, 4000);
            continue;
        }

        {
            std::lock_guard<std::mutex> lock(m_stats_mutex);
            m_stats.codec_name = pretty_codec_name(vstream->codecpar->codec_id);
            m_stats.decoder_name = active_hw_name;
            m_stats.hw_accelerated = using_hw;
            m_stats.has_audio = (audio_dec_ctx != nullptr);
            m_stats.width = dec_ctx->width;
            m_stats.height = dec_ctx->height;
        }

        AVPacket *pkt = av_packet_alloc();
        AVFrame *frame = av_frame_alloc();
        AVFrame *sw_frame = av_frame_alloc();
        AVFrame *audio_frame = av_frame_alloc();
        std::vector<int16_t> pcm_buf;
        int swr_in_rate = 0;
        int swr_in_ch = 0;
        AVSampleFormat swr_in_fmt = AV_SAMPLE_FMT_NONE;
        bool was_audio_enabled = false;

        reconnect_delay_ms = 1000;
        auto fps_t0 = SteadyClock::now();
        auto quality_pub_t0 = fps_t0;
        int fps_frames = 0;
        bool got_first_frame = false;
        int last_pub_bars = -1;

        QualityTracker quality;
        if (vstream->avg_frame_rate.num > 0 && vstream->avg_frame_rate.den > 0)
            quality.set_nominal_fps(av_q2d(vstream->avg_frame_rate));
        else if (vstream->r_frame_rate.num > 0 && vstream->r_frame_rate.den > 0)
            quality.set_nominal_fps(av_q2d(vstream->r_frame_rate));
        const double tb_sec = (vstream->time_base.num > 0 && vstream->time_base.den > 0)
                                  ? av_q2d(vstream->time_base)
                                  : 0.0;

        while (!m_stop.load(std::memory_order_acquire)) {
            ictx.deadline = SteadyClock::now() + std::chrono::seconds(5);
            ret = av_read_frame(fmt_ctx, pkt);
            if (ret < 0)
                break;

            if (pkt->stream_index == audio_idx && audio_dec_ctx) {
                bool want_audio = m_audio_enabled.load(std::memory_order_acquire);
                if (!want_audio) {
                    was_audio_enabled = false;
                    av_packet_unref(pkt);
                    continue;
                }
                if (!was_audio_enabled) {
                    avcodec_flush_buffers(audio_dec_ctx);
                    was_audio_enabled = true;
                }
                int aret = avcodec_send_packet(audio_dec_ctx, pkt);
                av_packet_unref(pkt);
                if (aret >= 0 || aret == AVERROR(EAGAIN)) {
                    uint64_t owner = m_audio_owner_id.load(std::memory_order_acquire);
                    while (!m_stop.load(std::memory_order_acquire) &&
                           m_audio_enabled.load(std::memory_order_acquire)) {
                        aret = avcodec_receive_frame(audio_dec_ctx, audio_frame);
                        if (aret == AVERROR(EAGAIN) || aret == AVERROR_EOF || aret < 0)
                            break;

                        int in_rate = audio_frame->sample_rate > 0 ? audio_frame->sample_rate : audio_dec_ctx->sample_rate;
                        int in_ch = audio_frame->ch_layout.nb_channels > 0 ? audio_frame->ch_layout.nb_channels : 1;
                        auto in_fmt = static_cast<AVSampleFormat>(audio_frame->format);

                        if (!swr_ctx || in_rate != swr_in_rate || in_ch != swr_in_ch || in_fmt != swr_in_fmt) {
                            swr_free(&swr_ctx);
                            AVChannelLayout out_layout = AV_CHANNEL_LAYOUT_STEREO;
                            AVChannelLayout in_layout{};
                            if (audio_frame->ch_layout.nb_channels > 0)
                                av_channel_layout_copy(&in_layout, &audio_frame->ch_layout);
                            else
                                av_channel_layout_default(&in_layout, in_ch);

                            if (swr_alloc_set_opts2(&swr_ctx,
                                                    &out_layout, AV_SAMPLE_FMT_S16, AudioOutput::kSampleRate,
                                                    &in_layout, in_fmt, in_rate,
                                                    0, nullptr) == 0 && swr_ctx) {
                                if (swr_init(swr_ctx) < 0)
                                    swr_free(&swr_ctx);
                            }
                            av_channel_layout_uninit(&in_layout);
                            swr_in_rate = in_rate;
                            swr_in_ch = in_ch;
                            swr_in_fmt = in_fmt;
                        }

                        if (swr_ctx && owner != 0) {
                            int64_t delay = swr_get_delay(swr_ctx, in_rate);
                            int max_out = static_cast<int>(av_rescale_rnd(
                                delay + audio_frame->nb_samples,
                                AudioOutput::kSampleRate, in_rate, AV_ROUND_UP));
                            if (max_out > 0) {
                                pcm_buf.resize(static_cast<size_t>(max_out) * AudioOutput::kChannels);
                                uint8_t *out_planes[1] = {reinterpret_cast<uint8_t *>(pcm_buf.data())};
                                int converted = swr_convert(
                                    swr_ctx, out_planes, max_out,
                                    const_cast<const uint8_t **>(audio_frame->extended_data),
                                    audio_frame->nb_samples);
                                if (converted > 0) {
                                    AudioOutput::instance().push_pcm(
                                        owner, pcm_buf.data(),
                                        static_cast<size_t>(converted) * AudioOutput::kChannels);
                                }
                            }
                        }
                        av_frame_unref(audio_frame);
                    }
                }
                continue;
            }

            if (pkt->stream_index != video_idx) {
                av_packet_unref(pkt);
                continue;
            }

            ret = avcodec_send_packet(dec_ctx, pkt);
            av_packet_unref(pkt);
            if (ret < 0 && ret != AVERROR(EAGAIN)) {
                // Corrupt packet after packet loss or initial non-IDR frame: keep going.
                if (got_first_frame)
                    quality.record_error(SteadyClock::now());
                continue;
            }

            while (!m_stop.load(std::memory_order_acquire)) {
                ret = avcodec_receive_frame(dec_ctx, frame);
                if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
                    break;
                if (ret < 0)
                    break;

                bool frame_is_hw = (frame->hw_frames_ctx != nullptr);
                uint64_t next_gen = m_generation.load(std::memory_order_relaxed) + 1;
                bool packed = false;

                // Prefer zero-copy GPU handoff when supported on this platform/context.
                if (frame_is_hw && m_allow_zero_copy.load(std::memory_order_acquire)) {
                    packed = wrap_hw_zero_copy_frame(frame, staging, next_gen);
                }

                // Otherwise download NV12/P010 to system memory on this decode thread
                // (never stalling the UI thread).
                if (!packed) {
                    const AVFrame *usable = frame;
                    if (frame_is_hw) {
                        av_frame_unref(sw_frame);
                        if (av_hwframe_transfer_data(sw_frame, frame, 0) < 0) {
                            av_frame_unref(frame);
                            continue;
                        }
                        sw_frame->color_range = frame->color_range;
                        sw_frame->colorspace = frame->colorspace;
                        usable = sw_frame;
                    }
                    staging.release_hw_frame();
                    packed = pack_video_frame(usable, staging, next_gen);
                }

                if (packed) {
                    const int fw = staging.width;
                    const int fh = staging.height;
                    const bool corrupt = ((frame->flags & AV_FRAME_FLAG_CORRUPT) != 0) ||
                                         (frame->decode_error_flags != 0);
                    const bool has_pts = (tb_sec > 0.0 && frame->best_effort_timestamp != AV_NOPTS_VALUE);
                    const double pts_sec = has_pts ? (frame->best_effort_timestamp * tb_sec) : 0.0;

                    {
                        std::lock_guard<std::mutex> lock(m_frame_mutex);
                        std::swap(m_latest_frame, staging);
                    }
                    // Immediately release any previous HW surface swapped back into staging
                    // so the decoder's DPB pool never holds stale surfaces.
                    staging.release_hw_frame();
                    m_generation.store(next_gen, std::memory_order_release);
                    auto now = SteadyClock::now();
                    m_last_frame_ms.store(
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            now.time_since_epoch()).count(),
                        std::memory_order_release);

                    quality.record_frame(now, has_pts, pts_sec, corrupt);

                    ++fps_frames;
                    double dt = std::chrono::duration<double>(now - fps_t0).count();
                    double qdt = std::chrono::duration<double>(now - quality_pub_t0).count();
                    bool bars_changed = (quality.displayed_bars != last_pub_bars);
                    if (!got_first_frame || dt >= 1.0 || qdt >= 0.25 || bars_changed) {
                        bool actual_hw = frame_is_hw || (using_hw && active_hw_name == "V4L2M2M");
                        std::lock_guard<std::mutex> lock(m_stats_mutex);
                        m_stats.state = StreamState::Streaming;
                        m_stats.stalled = false;
                        m_stats.error_msg.clear();
                        m_stats.width = fw;
                        m_stats.height = fh;
                        m_stats.hw_accelerated = actual_hw;
                        m_stats.decoder_name = actual_hw ? active_hw_name : "SW";
                        m_stats.signal_bars = quality.displayed_bars;
                        m_stats.jitter_ms = static_cast<float>(quality.jitter_ewma_ms);
                        m_stats.drops_5s = quality.drops_5s();
                        m_stats.max_gap_ms = quality.max_gap_ms();
                        last_pub_bars = quality.displayed_bars;
                        quality_pub_t0 = now;
                        if (dt >= 1.0) {
                            m_stats.fps = static_cast<float>(fps_frames / dt);
                            fps_frames = 0;
                            fps_t0 = now;
                        }
                        got_first_frame = true;
                    }
                }

                av_frame_unref(frame);
            }
        }

        if (swr_ctx) swr_free(&swr_ctx);
        av_frame_free(&audio_frame);
        av_frame_free(&sw_frame);
        av_frame_free(&frame);
        av_packet_free(&pkt);
        if (audio_dec_ctx) avcodec_free_context(&audio_dec_ctx);
        avcodec_free_context(&dec_ctx);
        avformat_close_input(&fmt_ctx);

        if (m_stop.load(std::memory_order_acquire))
            break;

        set_state(StreamState::Reconnecting, "Stream disconnected");
        for (int slept = 0; slept < reconnect_delay_ms && !m_stop.load(std::memory_order_acquire); slept += 100)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        reconnect_delay_ms = std::min(reconnect_delay_ms * 2, 4000);
    }
#endif
}

} // namespace safewatch
