/*
 * fourty-two/media_player.cpp — FFmpeg timed HTML5 <video>/<audio> decoder
 * feeding SafeWatch's GPU YUV VideoTextureRenderer and AudioOutput sink.
 *
 * Includes a dedicated VOD HLS (.m3u8) segment-seeking path that trims variant
 * playlists to the target segment via custom in-memory AVIOContext, avoiding
 * FFmpeg's hls.c + mov.c (#EXT-X-MAP / fMP4) seek hang and delivering fast
 * seeks across multi-variant streams.
 */
#include "media_player.h"
#include "url.h"

#ifdef FT_HAVE_FFMPEG
#include "../safewatch/audio_output.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/frame.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>
#include <libavutil/pixfmt.h>
#include <libswresample/swresample.h>
}
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sstream>
#include <unordered_map>

namespace ft {

namespace {

std::atomic<uint64_t> g_next_audio_owner{1000};

std::string to_lower_ascii(std::string s) {
    for (char &c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

std::string trim_ascii(std::string s) {
    size_t a = 0;
    while (a < s.size() && std::isspace((unsigned char)s[a])) ++a;
    size_t b = s.size();
    while (b > a && std::isspace((unsigned char)s[b - 1])) --b;
    return s.substr(a, b - a);
}

#ifdef FT_HAVE_FFMPEG

using SteadyClock = std::chrono::steady_clock;

struct InterruptFlags {
    std::atomic<bool> *stop = nullptr;
    std::atomic<bool> *io_abort = nullptr;
};

int ffmpeg_interrupt_cb(void *opaque) {
    auto *fl = reinterpret_cast<InterruptFlags *>(opaque);
    if (!fl) return 0;
    if (fl->stop && fl->stop->load(std::memory_order_acquire)) return 1;
    if (fl->io_abort && fl->io_abort->load(std::memory_order_acquire)) return 1;
    return 0;
}

bool convert_avframe_to_video_frame(const AVFrame *f, safewatch::VideoFrame &out) {
    if (!f || f->width <= 0 || f->height <= 0) return false;
    const int w = f->width;
    const int h = f->height;
    const int cw = (w + 1) / 2;
    const int ch = (h + 1) / 2;

    out.hw_frame.reset();
    out.width = w;
    out.height = h;
    out.full_range = (f->color_range == AVCOL_RANGE_JPEG ||
                      f->format == AV_PIX_FMT_YUVJ420P ||
                      f->format == AV_PIX_FMT_YUVJ422P ||
                      f->format == AV_PIX_FMT_YUVJ444P);
    out.bt709 = (f->colorspace == AVCOL_SPC_BT709) ||
                (f->colorspace == AVCOL_SPC_UNSPECIFIED && h >= 720);

    if (f->format == AV_PIX_FMT_YUV420P || f->format == AV_PIX_FMT_YUVJ420P) {
        out.format = safewatch::VideoPixelFormat::YUV420P;
        out.plane_y.resize((size_t)w * (size_t)h);
        out.plane_u.resize((size_t)cw * (size_t)ch);
        out.plane_v.resize((size_t)cw * (size_t)ch);
        for (int y = 0; y < h; ++y)
            std::memcpy(out.plane_y.data() + (size_t)y * w, f->data[0] + (size_t)y * f->linesize[0], (size_t)w);
        for (int y = 0; y < ch; ++y) {
            std::memcpy(out.plane_u.data() + (size_t)y * cw, f->data[1] + (size_t)y * f->linesize[1], (size_t)cw);
            std::memcpy(out.plane_v.data() + (size_t)y * cw, f->data[2] + (size_t)y * f->linesize[2], (size_t)cw);
        }
        return true;
    }

    if (f->format == AV_PIX_FMT_NV12) {
        out.format = safewatch::VideoPixelFormat::NV12;
        out.plane_y.resize((size_t)w * (size_t)h);
        out.plane_u.resize((size_t)cw * 2 * (size_t)ch);
        out.plane_v.clear();
        for (int y = 0; y < h; ++y)
            std::memcpy(out.plane_y.data() + (size_t)y * w, f->data[0] + (size_t)y * f->linesize[0], (size_t)w);
        for (int y = 0; y < ch; ++y)
            std::memcpy(out.plane_u.data() + (size_t)y * (cw * 2), f->data[1] + (size_t)y * f->linesize[1], (size_t)cw * 2);
        return true;
    }

    if (f->format == AV_PIX_FMT_NV21) {
        out.format = safewatch::VideoPixelFormat::NV12;
        out.plane_y.resize((size_t)w * (size_t)h);
        out.plane_u.resize((size_t)cw * 2 * (size_t)ch);
        out.plane_v.clear();
        for (int y = 0; y < h; ++y)
            std::memcpy(out.plane_y.data() + (size_t)y * w, f->data[0] + (size_t)y * f->linesize[0], (size_t)w);
        for (int y = 0; y < ch; ++y) {
            const uint8_t *src = f->data[1] + (size_t)y * f->linesize[1];
            uint8_t *dst = out.plane_u.data() + (size_t)y * (cw * 2);
            for (int x = 0; x < cw; ++x) {
                dst[2 * x + 0] = src[2 * x + 1];
                dst[2 * x + 1] = src[2 * x + 0];
            }
        }
        return true;
    }

    if (f->format == AV_PIX_FMT_YUV420P10LE) {
        out.format = safewatch::VideoPixelFormat::YUV420P;
        out.plane_y.resize((size_t)w * (size_t)h);
        out.plane_u.resize((size_t)cw * (size_t)ch);
        out.plane_v.resize((size_t)cw * (size_t)ch);
        for (int y = 0; y < h; ++y) {
            const uint16_t *src = reinterpret_cast<const uint16_t *>(f->data[0] + (size_t)y * f->linesize[0]);
            uint8_t *dst = out.plane_y.data() + (size_t)y * w;
            for (int x = 0; x < w; ++x) dst[x] = (uint8_t)(src[x] >> 2);
        }
        for (int y = 0; y < ch; ++y) {
            const uint16_t *su = reinterpret_cast<const uint16_t *>(f->data[1] + (size_t)y * f->linesize[1]);
            const uint16_t *sv = reinterpret_cast<const uint16_t *>(f->data[2] + (size_t)y * f->linesize[2]);
            uint8_t *du = out.plane_u.data() + (size_t)y * cw;
            uint8_t *dv = out.plane_v.data() + (size_t)y * cw;
            for (int x = 0; x < cw; ++x) {
                du[x] = (uint8_t)(su[x] >> 2);
                dv[x] = (uint8_t)(sv[x] >> 2);
            }
        }
        return true;
    }

    if (f->format == AV_PIX_FMT_YUV422P || f->format == AV_PIX_FMT_YUVJ422P) {
        out.format = safewatch::VideoPixelFormat::YUV420P;
        out.plane_y.resize((size_t)w * (size_t)h);
        out.plane_u.resize((size_t)cw * (size_t)ch);
        out.plane_v.resize((size_t)cw * (size_t)ch);
        for (int y = 0; y < h; ++y)
            std::memcpy(out.plane_y.data() + (size_t)y * w, f->data[0] + (size_t)y * f->linesize[0], (size_t)w);
        for (int y = 0; y < ch; ++y) {
            int sy = std::min(h - 1, y * 2);
            std::memcpy(out.plane_u.data() + (size_t)y * cw, f->data[1] + (size_t)sy * f->linesize[1], (size_t)cw);
            std::memcpy(out.plane_v.data() + (size_t)y * cw, f->data[2] + (size_t)sy * f->linesize[2], (size_t)cw);
        }
        return true;
    }

    if (f->format == AV_PIX_FMT_YUV444P || f->format == AV_PIX_FMT_YUVJ444P) {
        out.format = safewatch::VideoPixelFormat::YUV420P;
        out.plane_y.resize((size_t)w * (size_t)h);
        out.plane_u.resize((size_t)cw * (size_t)ch);
        out.plane_v.resize((size_t)cw * (size_t)ch);
        for (int y = 0; y < h; ++y)
            std::memcpy(out.plane_y.data() + (size_t)y * w, f->data[0] + (size_t)y * f->linesize[0], (size_t)w);
        for (int y = 0; y < ch; ++y) {
            int sy = std::min(h - 1, y * 2);
            const uint8_t *su = f->data[1] + (size_t)sy * f->linesize[1];
            const uint8_t *sv = f->data[2] + (size_t)sy * f->linesize[2];
            uint8_t *du = out.plane_u.data() + (size_t)y * cw;
            uint8_t *dv = out.plane_v.data() + (size_t)y * cw;
            for (int x = 0; x < cw; ++x) {
                int sx = std::min(w - 1, x * 2);
                du[x] = su[sx];
                dv[x] = sv[sx];
            }
        }
        return true;
    }

    return false;
}

// ---------------------------------------------------------------------------
// Minimal HLS (.m3u8) VOD parser + in-memory AVIOContext helper for instant
// segment-level seeking on fMP4 (#EXT-X-MAP + .m4s) and TS playlists.
// ---------------------------------------------------------------------------
struct HlsSegment {
    double      start_sec = 0.0;
    double      duration_sec = 0.0;
    std::string url;
};

struct HlsPlaylist {
    std::string             map_url;
    std::string             map_bytes; // cached #EXT-X-MAP init segment (ftyp+moov)
    std::vector<HlsSegment> segs;
    double                  total_duration = 0.0;
    bool                    is_vod = false;
    bool                    encrypted = false;
};

bool fetch_url_text_ff(const std::string &url, const std::string &ua,
                       AVIOInterruptCB int_cb, std::string &out) {
    out.clear();
    AVDictionary *opts = nullptr;
    if (!ua.empty()) av_dict_set(&opts, "user_agent", ua.c_str(), 0);
    av_dict_set(&opts, "rw_timeout", "10000000", 0);
    AVIOContext *pb = nullptr;
    int ret = avio_open2(&pb, url.c_str(), AVIO_FLAG_READ, &int_cb, &opts);
    av_dict_free(&opts);
    if (ret < 0 || !pb) return false;
    uint8_t buf[8192];
    while (out.size() < 2u * 1024u * 1024u) {
        int n = avio_read(pb, buf, sizeof(buf));
        if (n <= 0) break;
        out.append(reinterpret_cast<const char *>(buf), (size_t)n);
    }
    avio_closep(&pb);
    return !out.empty();
}

std::string hls_attr_val(const std::string &attrs, const std::string &key) {
    size_t pos = 0;
    while (pos < attrs.size()) {
        size_t eq = attrs.find('=', pos);
        if (eq == std::string::npos) break;
        std::string k = trim_ascii(attrs.substr(pos, eq - pos));
        size_t vstart = eq + 1;
        std::string val;
        if (vstart < attrs.size() && attrs[vstart] == '"') {
            size_t vend = attrs.find('"', vstart + 1);
            if (vend == std::string::npos) {
                val = attrs.substr(vstart + 1);
                pos = attrs.size();
            } else {
                val = attrs.substr(vstart + 1, vend - vstart - 1);
                pos = attrs.find(',', vend + 1);
                if (pos == std::string::npos) pos = attrs.size();
                else ++pos;
            }
        } else {
            size_t vend = attrs.find(',', vstart);
            if (vend == std::string::npos) {
                val = trim_ascii(attrs.substr(vstart));
                pos = attrs.size();
            } else {
                val = trim_ascii(attrs.substr(vstart, vend - vstart));
                pos = vend + 1;
            }
        }
        if (k == key) return val;
    }
    return {};
}

bool parse_hls_master(const std::string &text, const std::string &base_url,
                      std::string &video_pl_out, std::string &audio_pl_out) {
    if (text.find("#EXT-X-STREAM-INF:") == std::string::npos) return false;
    std::unordered_map<std::string, std::string> audio_groups;
    struct Variant {
        int         bw = 0;
        int         height = 0;
        std::string audio_group;
        std::string url;
    };
    std::vector<Variant> variants;

    std::istringstream iss(text);
    std::string line;
    bool next_is_variant = false;
    Variant cur{};
    while (std::getline(iss, line)) {
        line = trim_ascii(line);
        if (line.empty()) continue;
        if (line.rfind("#EXT-X-MEDIA:", 0) == 0) {
            std::string attrs = line.substr(13);
            if (hls_attr_val(attrs, "TYPE") == "AUDIO") {
                std::string gid = hls_attr_val(attrs, "GROUP-ID");
                std::string uri = hls_attr_val(attrs, "URI");
                if (!gid.empty() && !uri.empty())
                    audio_groups[gid] = resolve_url(base_url, uri);
            }
        } else if (line.rfind("#EXT-X-STREAM-INF:", 0) == 0) {
            std::string attrs = line.substr(18);
            cur = Variant{};
            std::string bws = hls_attr_val(attrs, "BANDWIDTH");
            if (!bws.empty()) cur.bw = std::atoi(bws.c_str());
            std::string res = hls_attr_val(attrs, "RESOLUTION");
            size_t x = res.find('x');
            if (x == std::string::npos) x = res.find('X');
            if (x != std::string::npos) cur.height = std::atoi(res.c_str() + x + 1);
            cur.audio_group = hls_attr_val(attrs, "AUDIO");
            next_is_variant = true;
        } else if (line[0] != '#' && next_is_variant) {
            cur.url = resolve_url(base_url, line);
            variants.push_back(cur);
            next_is_variant = false;
        }
    }
    if (variants.empty()) return false;

    // Prefer highest quality up to 720p for crisp, smooth software decode; fall back to lowest >720p.
    const Variant *best = nullptr;
    for (const auto &v : variants) {
        if (v.height > 0 && v.height <= 720) {
            if (!best || v.height > best->height || (v.height == best->height && v.bw > best->bw))
                best = &v;
        }
    }
    if (!best) {
        for (const auto &v : variants) {
            if (!best || (v.height > 0 && best->height > 0 ? v.height < best->height : v.bw < best->bw))
                best = &v;
        }
    }
    if (!best) return false;
    video_pl_out = best->url;
    audio_pl_out.clear();
    if (!best->audio_group.empty()) {
        auto it = audio_groups.find(best->audio_group);
        if (it != audio_groups.end()) audio_pl_out = it->second;
    }
    return true;
}

bool parse_hls_media_playlist(const std::string &text, const std::string &base_url, HlsPlaylist &out) {
    out = HlsPlaylist{};
    if (text.find("#EXTINF:") == std::string::npos) return false;
    out.is_vod = (text.find("#EXT-X-ENDLIST") != std::string::npos);
    out.encrypted = (text.find("#EXT-X-KEY:") != std::string::npos &&
                     text.find("METHOD=NONE") == std::string::npos);

    std::istringstream iss(text);
    std::string line;
    double cur_dur = -1.0;
    double accum = 0.0;
    while (std::getline(iss, line)) {
        line = trim_ascii(line);
        if (line.empty()) continue;
        if (line.rfind("#EXT-X-MAP:", 0) == 0) {
            std::string uri = hls_attr_val(line.substr(11), "URI");
            if (!uri.empty()) out.map_url = resolve_url(base_url, uri);
        } else if (line.rfind("#EXTINF:", 0) == 0) {
            cur_dur = std::atof(line.c_str() + 8);
            if (cur_dur < 0.0) cur_dur = 0.0;
        } else if (line[0] != '#' && cur_dur >= 0.0) {
            HlsSegment seg;
            seg.start_sec = accum;
            seg.duration_sec = cur_dur;
            seg.url = resolve_url(base_url, line);
            out.segs.push_back(std::move(seg));
            accum += cur_dur;
            cur_dur = -1.0;
        }
    }
    out.total_duration = accum;
    return !out.segs.empty();
}

size_t find_hls_segment_index(const HlsPlaylist &pl, double seek_sec, double &seg_start_out) {
    size_t idx = 0;
    for (size_t i = 0; i < pl.segs.size(); ++i) {
        if (pl.segs[i].start_sec <= seek_sec + 0.01) idx = i;
        else break;
    }
    seg_start_out = pl.segs[idx].start_sec;
    return idx;
}

// Streams cached #EXT-X-MAP init bytes followed by segments [next_seg .. end]
// directly into FFmpeg's mov/mpegts demuxer (bypassing hls.c's custom-IO and
// fMP4 seek issues completely).
struct SegAvioState {
    const HlsPlaylist *pl = nullptr;
    size_t             map_pos = 0;
    size_t             next_seg = 0;
    std::string        ua;
    AVIOInterruptCB    int_cb{};
    AVIOContext       *cur_pb = nullptr;

    void close_cur() {
        if (cur_pb) avio_closep(&cur_pb);
    }
    ~SegAvioState() { close_cur(); }
};

int seg_avio_read(void *opaque, uint8_t *buf, int buf_size) {
    auto *st = reinterpret_cast<SegAvioState *>(opaque);
    if (!st || !st->pl || buf_size <= 0) return AVERROR_EOF;

    if (st->map_pos < st->pl->map_bytes.size()) {
        size_t avail = st->pl->map_bytes.size() - st->map_pos;
        size_t n = std::min(avail, (size_t)buf_size);
        std::memcpy(buf, st->pl->map_bytes.data() + st->map_pos, n);
        st->map_pos += n;
        return (int)n;
    }

    while (true) {
        if (st->int_cb.callback && st->int_cb.callback(st->int_cb.opaque)) {
            st->close_cur();
            return AVERROR_EXIT;
        }
        if (!st->cur_pb) {
            if (st->next_seg >= st->pl->segs.size())
                return AVERROR_EOF;
            const std::string &seg_url = st->pl->segs[st->next_seg++].url;
            AVDictionary *opts = nullptr;
            if (!st->ua.empty()) av_dict_set(&opts, "user_agent", st->ua.c_str(), 0);
            av_dict_set(&opts, "rw_timeout", "15000000", 0);
            int oret = avio_open2(&st->cur_pb, seg_url.c_str(), AVIO_FLAG_READ, &st->int_cb, &opts);
            av_dict_free(&opts);
            if (oret < 0 || !st->cur_pb) {
                st->close_cur();
                if (st->int_cb.callback && st->int_cb.callback(st->int_cb.opaque))
                    return AVERROR_EXIT;
                return oret < 0 ? oret : AVERROR_EOF;
            }
        }
        int n = avio_read(st->cur_pb, buf, buf_size);
        if (n > 0) return n;
        st->close_cur();
        if (st->int_cb.callback && st->int_cb.callback(st->int_cb.opaque))
            return AVERROR_EXIT;
    }
}

struct MemHlsHandle {
    AVFormatContext              *fmt = nullptr;
    AVIOContext                  *pb = nullptr;
    std::unique_ptr<SegAvioState> state;
    AVCodecContext               *dec = nullptr;
    int                           stream_idx = -1;
    double                        seg_start_sec = 0.0;
    double                        st_start_sec = 0.0;
    bool                          st_start_known = false;

    void close() {
        if (dec) avcodec_free_context(&dec);
        if (fmt) avformat_close_input(&fmt);
        if (pb) {
            av_freep(&pb->buffer);
            avio_context_free(&pb);
        }
        state.reset();
        stream_idx = -1;
        seg_start_sec = 0.0;
        st_start_sec = 0.0;
        st_start_known = false;
    }

    ~MemHlsHandle() { close(); }
};

bool open_seg_stream(const HlsPlaylist &pl, size_t start_idx, double seg_start_sec,
                     const std::string &ua, AVIOInterruptCB int_cb,
                     AVMediaType want_type, MemHlsHandle &h) {
    h.close();
    h.state = std::make_unique<SegAvioState>();
    h.state->pl = &pl;
    h.state->map_pos = 0;
    h.state->next_seg = start_idx;
    h.state->ua = ua;
    h.state->int_cb = int_cb;
    h.seg_start_sec = seg_start_sec;

    constexpr int kIoBufSize = 32768;
    uint8_t *io_buf = reinterpret_cast<uint8_t *>(av_malloc(kIoBufSize));
    if (!io_buf) { h.close(); return false; }
    h.pb = avio_alloc_context(io_buf, kIoBufSize, 0, h.state.get(), seg_avio_read, nullptr, nullptr);
    if (!h.pb) { av_free(io_buf); h.close(); return false; }
    h.pb->seekable = 0;

    h.fmt = avformat_alloc_context();
    if (!h.fmt) { h.close(); return false; }
    h.fmt->pb = h.pb;
    h.fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    h.fmt->interrupt_callback = int_cb;

    int ret = avformat_open_input(&h.fmt, "", nullptr, nullptr);
    if (ret < 0 || !h.fmt) {
        h.fmt = nullptr;
        h.close();
        return false;
    }

    if (avformat_find_stream_info(h.fmt, nullptr) < 0) {
        h.close();
        return false;
    }

    const AVCodec *codec = nullptr;
    h.stream_idx = av_find_best_stream(h.fmt, want_type, -1, -1, &codec, 0);
    if (h.stream_idx < 0 || !codec) {
        h.close();
        return false;
    }

    h.dec = avcodec_alloc_context3(codec);
    if (!h.dec) { h.close(); return false; }
    if (want_type == AVMEDIA_TYPE_VIDEO) h.dec->thread_count = 0;
    if (avcodec_parameters_to_context(h.dec, h.fmt->streams[h.stream_idx]->codecpar) < 0 ||
        avcodec_open2(h.dec, codec, nullptr) < 0) {
        h.close();
        return false;
    }

    AVStream *st = h.fmt->streams[h.stream_idx];
    if (st->start_time != AV_NOPTS_VALUE) {
        h.st_start_sec = (double)st->start_time * av_q2d(st->time_base);
        h.st_start_known = true;
    }
    return true;
}

#endif // FT_HAVE_FFMPEG

} // namespace

MediaPlayer::MediaPlayer()
    : m_audio_owner(g_next_audio_owner.fetch_add(1, std::memory_order_relaxed)) {}

MediaPlayer::~MediaPlayer() {
    stop();
}

bool MediaPlayer::is_supported() {
#ifdef FT_HAVE_FFMPEG
    return true;
#else
    return false;
#endif
}

std::string MediaPlayer::can_play_type(const std::string &mime) {
#ifdef FT_HAVE_FFMPEG
    std::string low = to_lower_ascii(mime);
    if (low.empty()) return "";
    size_t semi = low.find(';');
    std::string base = (semi == std::string::npos) ? low : low.substr(0, semi);
    base = trim_ascii(base);

    if (base == "video/mp4" || base == "audio/mp4" ||
        base == "video/webm" || base == "audio/webm" ||
        base == "video/ogg" || base == "audio/ogg" ||
        base == "audio/mpeg" || base == "audio/aac" ||
        base == "audio/wav" || base == "audio/flac" ||
        base == "application/vnd.apple.mpegurl" ||
        base == "application/x-mpegurl" ||
        base == "audio/mpegurl") {
        return (semi != std::string::npos && low.find("codecs") != std::string::npos)
            ? "probably" : "maybe";
    }
    return "";
#else
    (void)mime;
    return "";
#endif
}

void MediaPlayer::global_init() {
#ifdef FT_HAVE_FFMPEG
    safewatch::RtspStream::global_init();
#endif
}

void MediaPlayer::global_shutdown() {
#ifdef FT_HAVE_FFMPEG
    safewatch::AudioOutput::instance().shutdown();
    safewatch::RtspStream::global_shutdown();
#endif
}

void MediaPlayer::push_event(const std::string &ev) {
    std::lock_guard<std::mutex> lk(m_ev_mtx);
    if (ev == "timeupdate" && !m_events.empty() && m_events.back() == "timeupdate")
        return;
    m_events.push_back(ev);
}

std::vector<std::string> MediaPlayer::drain_events() {
    std::vector<std::string> out;
    std::lock_guard<std::mutex> lk(m_ev_mtx);
    out.swap(m_events);
    return out;
}

MediaSnapshot MediaPlayer::snapshot() const {
    std::lock_guard<std::mutex> lk(m_state_mtx);
    return m_snap;
}

void MediaPlayer::update_audio_focus() {
#ifdef FT_HAVE_FFMPEG
    bool want_audio = !m_stop.load(std::memory_order_acquire) &&
                      !m_paused.load(std::memory_order_acquire) &&
                      !m_muted.load(std::memory_order_acquire) &&
                      m_volume.load(std::memory_order_acquire) > 0.001;
    auto &ao = safewatch::AudioOutput::instance();
    if (want_audio) {
        if (ao.active_owner() != m_audio_owner)
            ao.set_active_owner(m_audio_owner);
    } else if (ao.active_owner() == m_audio_owner) {
        ao.set_active_owner(0);
    }
#endif
}

void MediaPlayer::load(const std::string &abs_url, const std::string &user_agent) {
    if (abs_url.empty()) {
        stop();
        {
            std::lock_guard<std::mutex> lk(m_state_mtx);
            m_snap = MediaSnapshot{};
            m_snap.muted = m_muted.load(std::memory_order_acquire);
            m_snap.volume = m_volume.load(std::memory_order_acquire);
            m_snap.loop = m_loop.load(std::memory_order_acquire);
            m_snap.playback_rate = m_playback_rate.load(std::memory_order_acquire);
        }
        return;
    }
    if (abs_url == m_url && !m_stop.load(std::memory_order_acquire)) {
#ifdef FT_HAVE_FFMPEG
        if (m_thread.joinable()) return;
#endif
    }

    stop();
    m_url = abs_url;
    m_ua = user_agent;
    m_stop.store(false, std::memory_order_release);
    m_io_abort.store(false, std::memory_order_release);
    m_paused.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(m_ctrl_mtx);
        m_seek_pending = false;
        m_seek_target = 0.0;
    }
    {
        std::lock_guard<std::mutex> lk(m_state_mtx);
        m_snap = MediaSnapshot{};
        m_snap.current_src = abs_url;
        m_snap.paused = true;
        m_snap.muted = m_muted.load(std::memory_order_acquire);
        m_snap.volume = m_volume.load(std::memory_order_acquire);
        m_snap.loop = m_loop.load(std::memory_order_acquire);
        m_snap.playback_rate = m_playback_rate.load(std::memory_order_acquire);
        m_snap.network_state = 2; // NETWORK_LOADING
    }

#ifdef FT_HAVE_FFMPEG
    m_thread = std::thread(&MediaPlayer::worker_loop, this, abs_url, user_agent);
#else
    push_event("error");
#endif
}

void MediaPlayer::play() {
    bool was_ended = false;
    {
        std::lock_guard<std::mutex> lk(m_state_mtx);
        was_ended = m_snap.ended;
        m_snap.paused = false;
        m_snap.ended = false;
    }
    if (was_ended) {
        std::lock_guard<std::mutex> lk(m_ctrl_mtx);
        m_seek_pending = true;
        m_seek_target = 0.0;
        m_io_abort.store(true, std::memory_order_release);
    }
    bool prev_paused = m_paused.exchange(false, std::memory_order_acq_rel);
    update_audio_focus();
    if (prev_paused) {
        push_event("play");
        push_event("playing");
    }
    m_ctrl_cv.notify_all();
}

void MediaPlayer::pause() {
    bool prev_paused = m_paused.exchange(true, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lk(m_state_mtx);
        m_snap.paused = true;
    }
    update_audio_focus();
    if (!prev_paused)
        push_event("pause");
    m_ctrl_cv.notify_all();
}

void MediaPlayer::seek(double seconds) {
    if (!std::isfinite(seconds) || seconds < 0.0) seconds = 0.0;
    {
        std::lock_guard<std::mutex> lk(m_state_mtx);
        if (std::isfinite(m_snap.duration) && m_snap.duration > 0.0)
            seconds = std::min(seconds, m_snap.duration);
        m_snap.current_time = seconds;
        m_snap.seeking = true;
        m_snap.ended = false;
    }
    {
        std::lock_guard<std::mutex> lk(m_ctrl_mtx);
        m_seek_pending = true;
        m_seek_target = seconds;
    }
    // Interrupt any in-flight segment read so rapid scrubbing stays instant
    m_io_abort.store(true, std::memory_order_release);
    push_event("seeking");
    m_ctrl_cv.notify_all();
}

void MediaPlayer::set_muted(bool muted) {
    bool prev = m_muted.exchange(muted, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lk(m_state_mtx);
        m_snap.muted = muted;
    }
    update_audio_focus();
    if (prev != muted) push_event("volumechange");
}

void MediaPlayer::set_volume(double volume) {
    if (!std::isfinite(volume)) return;
    volume = std::clamp(volume, 0.0, 1.0);
    double prev = m_volume.exchange(volume, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lk(m_state_mtx);
        m_snap.volume = volume;
    }
    update_audio_focus();
    if (std::abs(prev - volume) > 1e-4) push_event("volumechange");
}

void MediaPlayer::set_loop(bool loop) {
    m_loop.store(loop, std::memory_order_release);
    std::lock_guard<std::mutex> lk(m_state_mtx);
    m_snap.loop = loop;
}

void MediaPlayer::set_playback_rate(double rate) {
    if (!std::isfinite(rate) || rate <= 0.05) rate = 1.0;
    rate = std::clamp(rate, 0.25, 4.0);
    double prev = m_playback_rate.exchange(rate, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lk(m_state_mtx);
        m_snap.playback_rate = rate;
    }
    if (std::abs(prev - rate) > 1e-4) push_event("ratechange");
}

void MediaPlayer::stop() {
    m_stop.store(true, std::memory_order_release);
    m_io_abort.store(true, std::memory_order_release);
    m_paused.store(true, std::memory_order_release);
    m_ctrl_cv.notify_all();
    update_audio_focus();
#ifdef FT_HAVE_FFMPEG
    if (m_thread.joinable())
        m_thread.join();
    {
        std::lock_guard<std::mutex> lk(m_frame_mtx);
        m_latest_frame = safewatch::VideoFrame{};
    }
#endif
}

#ifdef FT_HAVE_FFMPEG

bool MediaPlayer::acquire_latest_frame(safewatch::VideoFrame &out, uint64_t &last_seen_gen) {
    uint64_t cur = m_frame_gen.load(std::memory_order_acquire);
    if (cur == 0 || cur == last_seen_gen) return false;
    std::lock_guard<std::mutex> lk(m_frame_mtx);
    if (!m_latest_frame.valid() || m_latest_frame.generation == last_seen_gen)
        return false;
    out = m_latest_frame;
    last_seen_gen = out.generation;
    return true;
}

void MediaPlayer::worker_loop(std::string url, std::string ua) {
    push_event("loadstart");

    InterruptFlags int_flags{ &m_stop, &m_io_abort };
    AVIOInterruptCB int_cb{ ffmpeg_interrupt_cb, &int_flags };

    auto has_pending_seek = [&]() -> bool {
        std::lock_guard<std::mutex> lk(m_ctrl_mtx);
        return m_seek_pending;
    };

    SwrContext *swr = nullptr;
    int swr_in_rate = 0;
    int swr_in_ch = 0;
    AVSampleFormat swr_in_fmt = AV_SAMPLE_FMT_NONE;
    std::vector<int16_t> pcm_buf;

    auto push_audio_frame = [&](const AVFrame *aframe, AVCodecContext *adec) {
        bool muted = m_muted.load(std::memory_order_acquire);
        double vol = m_volume.load(std::memory_order_acquire);
        if (muted || vol <= 0.001) return;
        int in_rate = aframe->sample_rate > 0 ? aframe->sample_rate : adec->sample_rate;
        int in_ch = aframe->ch_layout.nb_channels > 0 ? aframe->ch_layout.nb_channels : 1;
        auto in_fmt = static_cast<AVSampleFormat>(aframe->format);
        if (!swr || in_rate != swr_in_rate || in_ch != swr_in_ch || in_fmt != swr_in_fmt) {
            swr_free(&swr);
            AVChannelLayout out_layout = AV_CHANNEL_LAYOUT_STEREO;
            AVChannelLayout in_layout{};
            if (aframe->ch_layout.nb_channels > 0)
                av_channel_layout_copy(&in_layout, &aframe->ch_layout);
            else
                av_channel_layout_default(&in_layout, in_ch);
            if (swr_alloc_set_opts2(&swr,
                                    &out_layout, AV_SAMPLE_FMT_S16, safewatch::AudioOutput::kSampleRate,
                                    &in_layout, in_fmt, in_rate,
                                    0, nullptr) == 0 && swr) {
                if (swr_init(swr) < 0) swr_free(&swr);
            }
            av_channel_layout_uninit(&in_layout);
            swr_in_rate = in_rate;
            swr_in_ch = in_ch;
            swr_in_fmt = in_fmt;
        }
        if (!swr) return;
        int64_t delay = swr_get_delay(swr, in_rate);
        int max_out = (int)av_rescale_rnd(
            delay + aframe->nb_samples,
            safewatch::AudioOutput::kSampleRate, in_rate, AV_ROUND_UP);
        if (max_out <= 0) return;
        pcm_buf.resize((size_t)max_out * safewatch::AudioOutput::kChannels);
        uint8_t *out_planes[1] = { reinterpret_cast<uint8_t *>(pcm_buf.data()) };
        int converted = swr_convert(
            swr, out_planes, max_out,
            const_cast<const uint8_t **>(aframe->extended_data),
            aframe->nb_samples);
        if (converted > 0) {
            size_t count = (size_t)converted * safewatch::AudioOutput::kChannels;
            if (vol < 0.999) {
                float gain = (float)vol;
                for (size_t i = 0; i < count; ++i)
                    pcm_buf[i] = (int16_t)std::clamp((int)std::lround(pcm_buf[i] * gain), -32768, 32767);
            }
            safewatch::AudioOutput::instance().push_pcm(m_audio_owner, pcm_buf.data(), count);
        }
    };

    auto flush_audio_sink = [&]() {
        auto &ao = safewatch::AudioOutput::instance();
        if (ao.active_owner() == m_audio_owner) {
            ao.set_active_owner(0);
            update_audio_focus();
        }
    };

    // -----------------------------------------------------------------------
    // Path A: VOD HLS (.m3u8) with segment-trimmed instant seeking
    // -----------------------------------------------------------------------
    std::string url_low = to_lower_ascii(url);
    if (url_low.find(".m3u8") != std::string::npos) {
        HlsPlaylist vpl, apl;
        bool use_hls_vod = false;
        std::string root_text;
        if (fetch_url_text_ff(url, ua, int_cb, root_text) && !m_stop.load(std::memory_order_acquire)) {
            std::string v_url, a_url;
            if (parse_hls_master(root_text, url, v_url, a_url)) {
                std::string v_text, a_text;
                if (fetch_url_text_ff(v_url, ua, int_cb, v_text) &&
                    parse_hls_media_playlist(v_text, v_url, vpl) && vpl.is_vod && !vpl.encrypted) {
                    if (!a_url.empty() && fetch_url_text_ff(a_url, ua, int_cb, a_text))
                        parse_hls_media_playlist(a_text, a_url, apl);
                    if (!apl.encrypted) use_hls_vod = true;
                }
            } else if (parse_hls_media_playlist(root_text, url, vpl) && vpl.is_vod && !vpl.encrypted) {
                use_hls_vod = true;
            }
        }
        if (use_hls_vod && !vpl.map_url.empty()) {
            if (!fetch_url_text_ff(vpl.map_url, ua, int_cb, vpl.map_bytes))
                use_hls_vod = false;
        }
        if (use_hls_vod && !apl.segs.empty() && !apl.map_url.empty()) {
            if (!fetch_url_text_ff(apl.map_url, ua, int_cb, apl.map_bytes))
                apl.segs.clear();
        }

        if (use_hls_vod && !m_stop.load(std::memory_order_acquire)) {
            MemHlsHandle vh, ah;
            AVCodecContext *mux_adec = nullptr;
            int mux_audio_idx = -1;
            bool separate_audio = !apl.segs.empty();

            auto open_hls_at = [&](double target_sec) -> bool {
                if (mux_adec) avcodec_free_context(&mux_adec);
                mux_audio_idx = -1;
                vh.close();
                ah.close();
                m_io_abort.store(false, std::memory_order_release);

                double v_seg_start = 0.0;
                size_t v_idx = find_hls_segment_index(vpl, target_sec, v_seg_start);
                if (!open_seg_stream(vpl, v_idx, v_seg_start, ua, int_cb, AVMEDIA_TYPE_VIDEO, vh))
                    return false;

                if (separate_audio) {
                    double a_seg_start = 0.0;
                    size_t a_idx = find_hls_segment_index(apl, target_sec, a_seg_start);
                    open_seg_stream(apl, a_idx, a_seg_start, ua, int_cb, AVMEDIA_TYPE_AUDIO, ah);
                } else {
                    const AVCodec *ac = nullptr;
                    mux_audio_idx = av_find_best_stream(vh.fmt, AVMEDIA_TYPE_AUDIO, -1, vh.stream_idx, &ac, 0);
                    if (mux_audio_idx >= 0 && ac) {
                        mux_adec = avcodec_alloc_context3(ac);
                        if (mux_adec &&
                            (avcodec_parameters_to_context(mux_adec, vh.fmt->streams[mux_audio_idx]->codecpar) < 0 ||
                             avcodec_open2(mux_adec, ac, nullptr) < 0)) {
                            avcodec_free_context(&mux_adec);
                            mux_audio_idx = -1;
                        }
                    }
                }
                return true;
            };

            if (!open_hls_at(0.0)) {
                // Fall back to Path B (standard FFmpeg HLS demuxer) if direct segment open fails
                use_hls_vod = false;
            }
            if (use_hls_vod) {

            double duration_sec = vpl.total_duration;
            {
                std::lock_guard<std::mutex> lk(m_state_mtx);
                m_snap.duration = duration_sec;
                m_snap.video_width = vh.dec ? vh.dec->width : 0;
                m_snap.video_height = vh.dec ? vh.dec->height : 0;
                m_snap.ready_state = 1;
                m_snap.network_state = 1;
                if (duration_sec > 0.0) {
                    m_snap.buffered_start = 0.0;
                    m_snap.buffered_end = duration_sec;
                }
            }
            push_event("durationchange");
            push_event("loadedmetadata");

            AVPacket *vpkt = av_packet_alloc();
            AVPacket *apkt = av_packet_alloc();
            AVFrame *vframe = av_frame_alloc();
            AVFrame *aframe = av_frame_alloc();

            bool got_first_frame = false;
            bool need_seek_frame = false;
            double seek_drop_until = -1.0;
            int seek_dropped_frames = 0;
            bool clock_synced = false;
            auto wall_origin = SteadyClock::now();
            double pts_origin = 0.0;
            auto last_timeupdate = SteadyClock::now();
            double last_video_pts = 0.0;
            double last_audio_pts = 0.0;
            bool audio_eof = !separate_audio || (ah.fmt == nullptr);
            double cur_rate = m_playback_rate.load(std::memory_order_acquire);

            auto handle_pts = [](MemHlsHandle &h, int64_t raw_ts, double fallback) -> double {
                if (raw_ts == AV_NOPTS_VALUE || !h.fmt || h.stream_idx < 0) return fallback;
                AVStream *st = h.fmt->streams[h.stream_idx];
                double raw_sec = (double)raw_ts * av_q2d(st->time_base);
                if (!h.st_start_known) {
                    h.st_start_sec = raw_sec;
                    h.st_start_known = true;
                }
                return h.seg_start_sec + std::max(0.0, raw_sec - h.st_start_sec);
            };

            auto publish_vframe = [&](const AVFrame *f, double pts_sec, bool update_if_paused) {
                safewatch::VideoFrame vf;
                if (!convert_avframe_to_video_frame(f, vf)) return;
                uint64_t next_gen = m_frame_gen.load(std::memory_order_relaxed) + 1;
                vf.generation = next_gen;
                {
                    std::lock_guard<std::mutex> lk(m_frame_mtx);
                    m_latest_frame = std::move(vf);
                }
                m_frame_gen.store(next_gen, std::memory_order_release);

                bool first = !got_first_frame;
                got_first_frame = true;
                bool pending_seek = has_pending_seek();
                {
                    std::lock_guard<std::mutex> lk(m_state_mtx);
                    m_snap.has_frame = true;
                    m_snap.video_width = f->width;
                    m_snap.video_height = f->height;
                    if (m_snap.ready_state < 4) m_snap.ready_state = 4;
                    if (!pending_seek && (!m_paused.load(std::memory_order_acquire) || update_if_paused)) {
                        m_snap.current_time = pts_sec;
                        if (!m_paused.load(std::memory_order_acquire)) {
                            if (pts_sec > m_snap.played_end) m_snap.played_end = pts_sec;
                            if (m_snap.played_end < 0.001) m_snap.played_end = 0.001;
                        }
                    }
                }
                if (first) {
                    push_event("loadeddata");
                    push_event("canplay");
                    push_event("canplaythrough");
                }
            };

            auto wait_until_pts = [&](double pts_sec) -> bool {
                double rate = m_playback_rate.load(std::memory_order_acquire);
                if (std::abs(rate - cur_rate) > 1e-3) {
                    cur_rate = rate;
                    clock_synced = false;
                }
                if (!clock_synced) {
                    wall_origin = SteadyClock::now();
                    pts_origin = pts_sec;
                    clock_synced = true;
                    return true;
                }
                double target_ms = ((pts_sec - pts_origin) / std::max(0.1, rate)) * 1000.0;
                if (target_ms < -500.0 || target_ms > 10000.0) {
                    wall_origin = SteadyClock::now();
                    pts_origin = pts_sec;
                    return true;
                }
                auto target_tp = wall_origin + std::chrono::microseconds((int64_t)(target_ms * 1000.0));
                while (!m_stop.load(std::memory_order_acquire) &&
                       !m_paused.load(std::memory_order_acquire)) {
                    if (has_pending_seek()) return false;
                    auto now = SteadyClock::now();
                    if (now >= target_tp) break;
                    auto rem = target_tp - now;
                    if (rem > std::chrono::milliseconds(8)) rem = std::chrono::milliseconds(8);
                    std::unique_lock<std::mutex> lk(m_ctrl_mtx);
                    m_ctrl_cv.wait_for(lk, rem);
                }
                return !m_stop.load(std::memory_order_acquire) &&
                       !m_paused.load(std::memory_order_acquire) &&
                       !has_pending_seek();
            };

            auto pump_separate_audio = [&](double target_vpts) {
                if (!separate_audio || !ah.fmt || !ah.dec || audio_eof) return;
                if (m_paused.load(std::memory_order_acquire) || need_seek_frame) return;
                int guard = 0;
                while (last_audio_pts < target_vpts + 0.12 && guard < 40 &&
                       !m_stop.load(std::memory_order_acquire) &&
                       !m_paused.load(std::memory_order_acquire) &&
                       !has_pending_seek()) {
                    ++guard;
                    int aread = av_read_frame(ah.fmt, apkt);
                    if (aread == AVERROR_EOF) { audio_eof = true; break; }
                    if (aread < 0) break;
                    if (apkt->stream_index == ah.stream_idx && avcodec_send_packet(ah.dec, apkt) >= 0) {
                        while (!m_stop.load(std::memory_order_acquire) &&
                               !m_paused.load(std::memory_order_acquire) &&
                               !has_pending_seek()) {
                            int aret = avcodec_receive_frame(ah.dec, aframe);
                            if (aret == AVERROR(EAGAIN) || aret == AVERROR_EOF || aret < 0) break;
                            int64_t ats = (aframe->best_effort_timestamp != AV_NOPTS_VALUE)
                                ? aframe->best_effort_timestamp : aframe->pts;
                            double apts = handle_pts(ah, ats, last_audio_pts);
                            last_audio_pts = apts;
                            if (apts >= target_vpts - 0.15)
                                push_audio_frame(aframe, ah.dec);
                            av_frame_unref(aframe);
                        }
                    }
                    av_packet_unref(apkt);
                }
            };

            while (!m_stop.load(std::memory_order_acquire)) {
                bool do_seek = false;
                double seek_sec = 0.0;
                {
                    std::lock_guard<std::mutex> lk(m_ctrl_mtx);
                    if (m_seek_pending) {
                        do_seek = true;
                        seek_sec = m_seek_target;
                        m_seek_pending = false;
                    }
                }
                if (do_seek) {
                    flush_audio_sink();
                    if (open_hls_at(seek_sec)) {
                        clock_synced = false;
                        last_video_pts = seek_sec;
                        last_audio_pts = ah.seg_start_sec;
                        audio_eof = !separate_audio || (ah.fmt == nullptr);
                        seek_drop_until = (seek_sec > vh.seg_start_sec + 0.08) ? seek_sec : -1.0;
                        seek_dropped_frames = 0;
                        need_seek_frame = true;
                        {
                            std::lock_guard<std::mutex> lk(m_state_mtx);
                            m_snap.seeking = false;
                            m_snap.current_time = seek_sec;
                            m_snap.ended = false;
                        }
                        push_event("seeked");
                        push_event("timeupdate");
                    } else if (!has_pending_seek() && !m_stop.load(std::memory_order_acquire)) {
                        std::lock_guard<std::mutex> lk(m_state_mtx);
                        m_snap.seeking = false;
                    }
                    continue;
                }

                if (got_first_frame && !need_seek_frame && m_paused.load(std::memory_order_acquire)) {
                    clock_synced = false;
                    std::unique_lock<std::mutex> lk(m_ctrl_mtx);
                    m_ctrl_cv.wait_for(lk, std::chrono::milliseconds(50), [&]() {
                        return m_stop.load(std::memory_order_acquire) ||
                               !m_paused.load(std::memory_order_acquire) ||
                               m_seek_pending;
                    });
                    continue;
                }

                if (!vh.fmt || !vh.dec) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    continue;
                }

                int rret = av_read_frame(vh.fmt, vpkt);
                if (rret == AVERROR_EOF) {
                    need_seek_frame = false;
                    seek_drop_until = -1.0;
                    if (has_pending_seek()) continue;
                    if (m_loop.load(std::memory_order_acquire)) {
                        if (open_hls_at(0.0)) {
                            clock_synced = false;
                            last_video_pts = 0.0;
                            last_audio_pts = 0.0;
                            audio_eof = !separate_audio || (ah.fmt == nullptr);
                        }
                        continue;
                    }
                    m_paused.store(true, std::memory_order_release);
                    update_audio_focus();
                    {
                        std::lock_guard<std::mutex> lk(m_state_mtx);
                        m_snap.paused = true;
                        m_snap.ended = true;
                        if (duration_sec > 0.0) m_snap.current_time = duration_sec;
                    }
                    push_event("pause");
                    push_event("ended");
                    continue;
                }
                if (rret < 0) {
                    if (m_stop.load(std::memory_order_acquire) || has_pending_seek()) continue;
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    continue;
                }

                if (vpkt->stream_index == vh.stream_idx) {
                    if (avcodec_send_packet(vh.dec, vpkt) >= 0) {
                        while (!m_stop.load(std::memory_order_acquire) && !has_pending_seek()) {
                            int vret = avcodec_receive_frame(vh.dec, vframe);
                            if (vret == AVERROR(EAGAIN) || vret == AVERROR_EOF || vret < 0) break;
                            int64_t best_ts = (vframe->best_effort_timestamp != AV_NOPTS_VALUE)
                                ? vframe->best_effort_timestamp : vframe->pts;
                            double pts_sec = handle_pts(vh, best_ts, last_video_pts);
                            last_video_pts = pts_sec;

                            if (seek_drop_until >= 0.0 && pts_sec < seek_drop_until - 0.04 && seek_dropped_frames < 180) {
                                ++seek_dropped_frames;
                                av_frame_unref(vframe);
                                continue;
                            }
                            bool was_seek_frame = need_seek_frame;
                            seek_drop_until = -1.0;
                            need_seek_frame = false;

                            if (got_first_frame && !was_seek_frame && !m_paused.load(std::memory_order_acquire)) {
                                if (!wait_until_pts(pts_sec)) {
                                    av_frame_unref(vframe);
                                    break;
                                }
                            }

                            publish_vframe(vframe, pts_sec, was_seek_frame);
                            av_frame_unref(vframe);

                            if (was_seek_frame) {
                                clock_synced = false;
                                push_event("timeupdate");
                                if (m_paused.load(std::memory_order_acquire)) break;
                            } else if (!m_paused.load(std::memory_order_acquire)) {
                                pump_separate_audio(pts_sec);
                                auto now = SteadyClock::now();
                                if (now - last_timeupdate >= std::chrono::milliseconds(250)) {
                                    last_timeupdate = now;
                                    push_event("timeupdate");
                                }
                            }
                        }
                    }
                } else if (!separate_audio && vpkt->stream_index == mux_audio_idx && mux_adec &&
                           got_first_frame && !need_seek_frame && !m_paused.load(std::memory_order_acquire)) {
                    if (avcodec_send_packet(mux_adec, vpkt) >= 0) {
                        while (!m_stop.load(std::memory_order_acquire) &&
                               !m_paused.load(std::memory_order_acquire) &&
                               !has_pending_seek()) {
                            int aret = avcodec_receive_frame(mux_adec, aframe);
                            if (aret == AVERROR(EAGAIN) || aret == AVERROR_EOF || aret < 0) break;
                            push_audio_frame(aframe, mux_adec);
                            av_frame_unref(aframe);
                        }
                    }
                }

                av_packet_unref(vpkt);
            }

            if (swr) swr_free(&swr);
            av_frame_free(&aframe);
            av_frame_free(&vframe);
            av_packet_free(&apkt);
            av_packet_free(&vpkt);
            if (mux_adec) avcodec_free_context(&mux_adec);
            vh.close();
            ah.close();
            return;
            } // if (use_hls_vod)
        }
    }

    // -----------------------------------------------------------------------
    // Path B: Progressive MP4/WebM/Ogg/MP3 and Live HLS via standard FFmpeg
    // -----------------------------------------------------------------------
    m_io_abort.store(false, std::memory_order_release);
    AVFormatContext *fmt_ctx = avformat_alloc_context();
    if (!fmt_ctx) {
        {
            std::lock_guard<std::mutex> lk(m_state_mtx);
            m_snap.has_error = true;
            m_snap.network_state = 3;
        }
        push_event("error");
        return;
    }

    fmt_ctx->interrupt_callback = int_cb;

    AVDictionary *opts = nullptr;
    if (!ua.empty()) av_dict_set(&opts, "user_agent", ua.c_str(), 0);
    av_dict_set(&opts, "rw_timeout", "15000000", 0);
    av_dict_set(&opts, "reconnect", "1", 0);
    av_dict_set(&opts, "reconnect_delay_max", "2", 0);
    av_dict_set(&opts, "http_persistent", "0", 0);
    av_dict_set(&opts, "allowed_extensions", "ALL", 0);

    int ret = avformat_open_input(&fmt_ctx, url.c_str(), nullptr, &opts);
    av_dict_free(&opts);
    if (ret < 0 || m_stop.load(std::memory_order_acquire)) {
        if (fmt_ctx) avformat_close_input(&fmt_ctx);
        if (!m_stop.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lk(m_state_mtx);
            m_snap.has_error = true;
            m_snap.network_state = 3;
            push_event("error");
        }
        return;
    }

    if (avformat_find_stream_info(fmt_ctx, nullptr) < 0 || m_stop.load(std::memory_order_acquire)) {
        avformat_close_input(&fmt_ctx);
        if (!m_stop.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lk(m_state_mtx);
            m_snap.has_error = true;
            m_snap.network_state = 3;
            push_event("error");
        }
        return;
    }

    const AVCodec *vcodec = nullptr;
    int video_idx = av_find_best_stream(fmt_ctx, AVMEDIA_TYPE_VIDEO, -1, -1, &vcodec, 0);
    AVCodecContext *vdec = nullptr;
    if (video_idx >= 0 && vcodec) {
        vdec = avcodec_alloc_context3(vcodec);
        if (vdec) {
            vdec->thread_count = 0;
            if (avcodec_parameters_to_context(vdec, fmt_ctx->streams[video_idx]->codecpar) < 0 ||
                avcodec_open2(vdec, vcodec, nullptr) < 0) {
                avcodec_free_context(&vdec);
                video_idx = -1;
            }
        } else {
            video_idx = -1;
        }
    }

    const AVCodec *acodec = nullptr;
    int audio_idx = av_find_best_stream(fmt_ctx, AVMEDIA_TYPE_AUDIO, -1, video_idx, &acodec, 0);
    AVCodecContext *adec = nullptr;
    if (audio_idx >= 0 && acodec) {
        adec = avcodec_alloc_context3(acodec);
        if (adec) {
            if (avcodec_parameters_to_context(adec, fmt_ctx->streams[audio_idx]->codecpar) < 0 ||
                avcodec_open2(adec, acodec, nullptr) < 0) {
                avcodec_free_context(&adec);
                audio_idx = -1;
            }
        } else {
            audio_idx = -1;
        }
    }

    if (video_idx < 0 && audio_idx < 0) {
        avformat_close_input(&fmt_ctx);
        std::lock_guard<std::mutex> lk(m_state_mtx);
        m_snap.has_error = true;
        m_snap.network_state = 3;
        push_event("error");
        return;
    }

    for (unsigned i = 0; i < fmt_ctx->nb_streams; ++i) {
        if ((int)i != video_idx && (int)i != audio_idx)
            fmt_ctx->streams[i]->discard = AVDISCARD_ALL;
    }

    double duration_sec = std::numeric_limits<double>::quiet_NaN();
    if (fmt_ctx->duration > 0 && fmt_ctx->duration != AV_NOPTS_VALUE) {
        duration_sec = (double)fmt_ctx->duration / (double)AV_TIME_BASE;
    } else if (video_idx >= 0 && fmt_ctx->streams[video_idx]->duration > 0 &&
               fmt_ctx->streams[video_idx]->duration != AV_NOPTS_VALUE) {
        duration_sec = (double)fmt_ctx->streams[video_idx]->duration *
                       av_q2d(fmt_ctx->streams[video_idx]->time_base);
    } else if (audio_idx >= 0 && fmt_ctx->streams[audio_idx]->duration > 0 &&
               fmt_ctx->streams[audio_idx]->duration != AV_NOPTS_VALUE) {
        duration_sec = (double)fmt_ctx->streams[audio_idx]->duration *
                       av_q2d(fmt_ctx->streams[audio_idx]->time_base);
    }

    {
        std::lock_guard<std::mutex> lk(m_state_mtx);
        m_snap.duration = duration_sec;
        m_snap.video_width = vdec ? vdec->width : 0;
        m_snap.video_height = vdec ? vdec->height : 0;
        m_snap.ready_state = 1;
        m_snap.network_state = 1;
        if (std::isfinite(duration_sec) && duration_sec > 0.0) {
            m_snap.buffered_start = 0.0;
            m_snap.buffered_end = duration_sec;
        }
    }
    push_event("durationchange");
    push_event("loadedmetadata");

    double start_time_sec = 0.0;
    int64_t start_time_us = 0;
    if (fmt_ctx->start_time != AV_NOPTS_VALUE) {
        start_time_us = fmt_ctx->start_time;
        start_time_sec = (double)fmt_ctx->start_time / (double)AV_TIME_BASE;
    }
    auto stream_pts_sec = [&](int stream_idx, int64_t raw_ts, double fallback) -> double {
        if (raw_ts == AV_NOPTS_VALUE || stream_idx < 0) return fallback;
        AVStream *st = fmt_ctx->streams[stream_idx];
        double sec = (double)raw_ts * av_q2d(st->time_base);
        double st_start = (st->start_time != AV_NOPTS_VALUE)
            ? (double)st->start_time * av_q2d(st->time_base)
            : start_time_sec;
        sec -= st_start;
        return sec < 0.0 ? 0.0 : sec;
    };

    AVPacket *pkt = av_packet_alloc();
    AVFrame *vframe = av_frame_alloc();
    AVFrame *aframe = av_frame_alloc();

    bool got_first_frame = (video_idx < 0);
    bool need_seek_frame = false;
    double seek_drop_until = -1.0;
    int seek_dropped_frames = 0;
    bool clock_synced = false;
    auto wall_origin = SteadyClock::now();
    double pts_origin = 0.0;
    auto last_timeupdate = SteadyClock::now();
    double last_video_pts = 0.0;
    double cur_rate = m_playback_rate.load(std::memory_order_acquire);

    if (video_idx < 0) {
        std::lock_guard<std::mutex> lk(m_state_mtx);
        m_snap.ready_state = 4;
        push_event("loadeddata");
        push_event("canplay");
        push_event("canplaythrough");
    }

    auto publish_video_frame = [&](const AVFrame *f, double pts_sec, bool update_time_even_if_paused = false) {
        safewatch::VideoFrame vf;
        if (!convert_avframe_to_video_frame(f, vf)) return;
        uint64_t next_gen = m_frame_gen.load(std::memory_order_relaxed) + 1;
        vf.generation = next_gen;
        {
            std::lock_guard<std::mutex> lk(m_frame_mtx);
            m_latest_frame = std::move(vf);
        }
        m_frame_gen.store(next_gen, std::memory_order_release);

        bool first = !got_first_frame;
        got_first_frame = true;
        bool pending_seek = has_pending_seek();
        {
            std::lock_guard<std::mutex> lk(m_state_mtx);
            m_snap.has_frame = true;
            m_snap.video_width = f->width;
            m_snap.video_height = f->height;
            if (m_snap.ready_state < 4) m_snap.ready_state = 4;
            if (!pending_seek && (!m_paused.load(std::memory_order_acquire) || update_time_even_if_paused)) {
                m_snap.current_time = pts_sec;
                if (!m_paused.load(std::memory_order_acquire)) {
                    if (pts_sec > m_snap.played_end) m_snap.played_end = pts_sec;
                    if (m_snap.played_end < 0.001) m_snap.played_end = 0.001;
                }
            }
        }
        if (first) {
            push_event("loadeddata");
            push_event("canplay");
            push_event("canplaythrough");
        }
    };

    auto wait_until_pts = [&](double pts_sec) -> bool {
        double rate = m_playback_rate.load(std::memory_order_acquire);
        if (std::abs(rate - cur_rate) > 1e-3) {
            cur_rate = rate;
            clock_synced = false;
        }
        if (!clock_synced) {
            wall_origin = SteadyClock::now();
            pts_origin = pts_sec;
            clock_synced = true;
            return true;
        }
        double target_ms = ((pts_sec - pts_origin) / std::max(0.1, rate)) * 1000.0;
        if (target_ms < -500.0 || target_ms > 10000.0) {
            wall_origin = SteadyClock::now();
            pts_origin = pts_sec;
            return true;
        }
        auto target_tp = wall_origin + std::chrono::microseconds((int64_t)(target_ms * 1000.0));
        while (!m_stop.load(std::memory_order_acquire) &&
               !m_paused.load(std::memory_order_acquire)) {
            if (has_pending_seek()) return false;
            auto now = SteadyClock::now();
            if (now >= target_tp) break;
            auto rem = target_tp - now;
            if (rem > std::chrono::milliseconds(8)) rem = std::chrono::milliseconds(8);
            std::unique_lock<std::mutex> lk(m_ctrl_mtx);
            m_ctrl_cv.wait_for(lk, rem);
        }
        return !m_stop.load(std::memory_order_acquire) &&
               !m_paused.load(std::memory_order_acquire) &&
               !has_pending_seek();
    };

    while (!m_stop.load(std::memory_order_acquire)) {
        bool do_seek = false;
        double seek_sec = 0.0;
        {
            std::lock_guard<std::mutex> lk(m_ctrl_mtx);
            if (m_seek_pending) {
                do_seek = true;
                seek_sec = m_seek_target;
                m_seek_pending = false;
            }
        }
        if (do_seek) {
            m_io_abort.store(false, std::memory_order_release);
            int64_t target_us = start_time_us + (int64_t)(seek_sec * (double)AV_TIME_BASE);
            int sret = avformat_seek_file(fmt_ctx, -1, INT64_MIN, target_us, INT64_MAX, AVSEEK_FLAG_BACKWARD);
            if (sret < 0 && start_time_us != 0)
                sret = avformat_seek_file(fmt_ctx, -1, INT64_MIN, (int64_t)(seek_sec * (double)AV_TIME_BASE), INT64_MAX, AVSEEK_FLAG_BACKWARD);
            if (sret < 0 && video_idx >= 0) {
                AVStream *vst = fmt_ctx->streams[video_idx];
                int64_t st_base = (vst->start_time != AV_NOPTS_VALUE) ? vst->start_time : 0;
                int64_t st_ts = st_base + (int64_t)(seek_sec / av_q2d(vst->time_base));
                av_seek_frame(fmt_ctx, video_idx, st_ts, AVSEEK_FLAG_BACKWARD);
            }
            if (vdec) avcodec_flush_buffers(vdec);
            if (adec) avcodec_flush_buffers(adec);
            flush_audio_sink();
            clock_synced = false;
            last_video_pts = seek_sec;
            seek_drop_until = (seek_sec > 0.1) ? seek_sec : -1.0;
            seek_dropped_frames = 0;
            need_seek_frame = (video_idx >= 0);
            {
                std::lock_guard<std::mutex> lk(m_state_mtx);
                m_snap.seeking = false;
                m_snap.current_time = seek_sec;
                m_snap.ended = false;
            }
            push_event("seeked");
            push_event("timeupdate");
        }

        if (got_first_frame && !need_seek_frame && m_paused.load(std::memory_order_acquire)) {
            clock_synced = false;
            std::unique_lock<std::mutex> lk(m_ctrl_mtx);
            m_ctrl_cv.wait_for(lk, std::chrono::milliseconds(50), [&]() {
                return m_stop.load(std::memory_order_acquire) ||
                       !m_paused.load(std::memory_order_acquire) ||
                       m_seek_pending;
            });
            continue;
        }

        int rret = av_read_frame(fmt_ctx, pkt);
        if (rret == AVERROR_EOF) {
            need_seek_frame = false;
            seek_drop_until = -1.0;
            if (has_pending_seek()) continue;
            if (m_loop.load(std::memory_order_acquire)) {
                avformat_seek_file(fmt_ctx, -1, INT64_MIN, start_time_us, INT64_MAX, AVSEEK_FLAG_BACKWARD);
                if (vdec) avcodec_flush_buffers(vdec);
                if (adec) avcodec_flush_buffers(adec);
                clock_synced = false;
                last_video_pts = 0.0;
                continue;
            }
            m_paused.store(true, std::memory_order_release);
            update_audio_focus();
            {
                std::lock_guard<std::mutex> lk(m_state_mtx);
                m_snap.paused = true;
                m_snap.ended = true;
                if (std::isfinite(m_snap.duration) && m_snap.duration > 0.0)
                    m_snap.current_time = m_snap.duration;
            }
            push_event("pause");
            push_event("ended");
            continue;
        }
        if (rret < 0) {
            if (m_stop.load(std::memory_order_acquire) || has_pending_seek()) continue;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }

        if (pkt->stream_index == video_idx && vdec) {
            if (avcodec_send_packet(vdec, pkt) >= 0) {
                while (!m_stop.load(std::memory_order_acquire) && !has_pending_seek()) {
                    int vret = avcodec_receive_frame(vdec, vframe);
                    if (vret == AVERROR(EAGAIN) || vret == AVERROR_EOF || vret < 0) break;

                    int64_t best_ts = (vframe->best_effort_timestamp != AV_NOPTS_VALUE)
                        ? vframe->best_effort_timestamp : vframe->pts;
                    double pts_sec = stream_pts_sec(video_idx, best_ts, last_video_pts);
                    last_video_pts = pts_sec;

                    if (seek_drop_until >= 0.0 && pts_sec < seek_drop_until - 0.04 && seek_dropped_frames < 240) {
                        ++seek_dropped_frames;
                        av_frame_unref(vframe);
                        continue;
                    }
                    bool was_seek_frame = need_seek_frame;
                    seek_drop_until = -1.0;
                    need_seek_frame = false;

                    if (got_first_frame && !was_seek_frame && !m_paused.load(std::memory_order_acquire)) {
                        if (!wait_until_pts(pts_sec)) {
                            av_frame_unref(vframe);
                            break;
                        }
                    }

                    publish_video_frame(vframe, pts_sec, was_seek_frame);
                    av_frame_unref(vframe);
                    if (was_seek_frame) {
                        clock_synced = false;
                        push_event("timeupdate");
                        if (m_paused.load(std::memory_order_acquire)) break;
                    }

                    if (!m_paused.load(std::memory_order_acquire)) {
                        auto now = SteadyClock::now();
                        if (now - last_timeupdate >= std::chrono::milliseconds(250)) {
                            last_timeupdate = now;
                            push_event("timeupdate");
                        }
                    }
                }
            }
        } else if (pkt->stream_index == audio_idx && adec && got_first_frame && !need_seek_frame &&
                   !m_paused.load(std::memory_order_acquire)) {
            if (avcodec_send_packet(adec, pkt) >= 0) {
                while (!m_stop.load(std::memory_order_acquire) &&
                       !m_paused.load(std::memory_order_acquire) &&
                       !has_pending_seek()) {
                    int aret = avcodec_receive_frame(adec, aframe);
                    if (aret == AVERROR(EAGAIN) || aret == AVERROR_EOF || aret < 0) break;

                    int64_t abest = (aframe->best_effort_timestamp != AV_NOPTS_VALUE)
                        ? aframe->best_effort_timestamp : aframe->pts;
                    double apts_sec = stream_pts_sec(audio_idx, abest, last_video_pts);
                    if (seek_drop_until >= 0.0 && apts_sec < seek_drop_until - 0.04) {
                        av_frame_unref(aframe);
                        continue;
                    }

                    if (video_idx < 0 && abest != AV_NOPTS_VALUE) {
                        wait_until_pts(apts_sec);
                        {
                            std::lock_guard<std::mutex> lk(m_state_mtx);
                            m_snap.current_time = apts_sec;
                            if (apts_sec > m_snap.played_end) m_snap.played_end = apts_sec;
                        }
                        auto now = SteadyClock::now();
                        if (now - last_timeupdate >= std::chrono::milliseconds(250)) {
                            last_timeupdate = now;
                            push_event("timeupdate");
                        }
                    }
                    push_audio_frame(aframe, adec);
                    av_frame_unref(aframe);
                }
            }
        }

        av_packet_unref(pkt);
    }

    if (swr) swr_free(&swr);
    av_frame_free(&aframe);
    av_frame_free(&vframe);
    av_packet_free(&pkt);
    if (adec) avcodec_free_context(&adec);
    if (vdec) avcodec_free_context(&vdec);
    avformat_close_input(&fmt_ctx);
}

#endif // FT_HAVE_FFMPEG

} // namespace ft
