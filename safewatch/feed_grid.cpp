/*
 * safewatch/feed_grid.cpp -- Multi-room patient video feed grid rendering and interaction.
 */
#include "feed_grid.h"
#include "audio_output.h"

#include <nanogui/icons.h>
#include <nanogui/opengl.h>
#include <nanogui/screen.h>
#include <nanogui/theme.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>

namespace safewatch {

using namespace nanogui;

namespace {

constexpr float kGridPad       = 14.0f;
constexpr float kTileGap       = 12.0f;
constexpr float kTileRad       = 10.0f;
constexpr float kAspect169     = 9.0f / 16.0f;
constexpr float kEnterDelaySec = 0.055f; // Brief beat while neighbor tiles open space
constexpr float kEnterDurSec   = 0.24f;  // Quick fade + scale-in for newly added room
constexpr float kExitDurSec    = 0.22f;  // Quick fade + shrink-out for deleted room
constexpr float kReflowRate    = 15.0f;  // Exponential spring rate (~220ms settle)

float ease_out_cubic(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    float inv = 1.0f - t;
    return 1.0f - inv * inv * inv;
}

float ease_in_out_cubic(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return (t < 0.5f) ? (4.0f * t * t * t)
                      : (1.0f - std::pow(-2.0f * t + 2.0f, 3.0f) * 0.5f);
}

std::string truncate_text(NVGcontext *ctx, const std::string &s, float max_w) {
    if (s.empty() || max_w <= 12.0f)
        return {};
    if (nvgTextBounds(ctx, 0, 0, s.c_str(), nullptr, nullptr) <= max_w)
        return s;
    const char *ell = "...";
    float ew = nvgTextBounds(ctx, 0, 0, ell, nullptr, nullptr);
    if (ew >= max_w)
        return ell;
    size_t lo = 0, hi = s.size();
    while (lo < hi) {
        size_t mid = (lo + hi + 1) / 2;
        // Avoid splitting a UTF-8 continuation byte
        while (mid > lo && (static_cast<unsigned char>(s[mid]) & 0xC0) == 0x80)
            --mid;
        if (mid == lo)
            break;
        float w = nvgTextBounds(ctx, 0, 0, s.c_str(), s.c_str() + mid, nullptr);
        if (w + ew <= max_w)
            lo = mid;
        else
            hi = mid - 1;
    }
    std::string out = s.substr(0, lo);
    while (!out.empty() && out.back() == ' ')
        out.pop_back();
    return out + ell;
}

} // namespace

FeedGridWidget::FeedGridWidget(Widget *parent) : Widget(parent) {
    set_live(true);
}

FeedGridWidget::~FeedGridWidget() {
    set_anim_registered(false);
    shutdown_streams();
    if (m_placeholder_img > 0 && m_img_ctx)
        nvgDeleteImage(m_img_ctx, m_placeholder_img);
}

void FeedGridWidget::set_anim_registered(bool active) {
    if (m_anim_registered == active)
        return;
    m_anim_registered = active;
    if (Screen *s = screen()) {
        if (active)
            s->register_animation(this);
        else
            s->unregister_animation(this);
    }
}

void FeedGridWidget::retire_stream(std::unique_ptr<RtspStream> s) {
    reap_retired_streams(false);
    if (!s)
        return;
    s->set_audio_enabled(false, 0);
    s->request_stop();
    auto done = std::make_shared<std::atomic<bool>>(false);
    auto raw = std::shared_ptr<RtspStream>(std::move(s));
    RetiringStream rs;
    rs.done = done;
    rs.thread = std::thread([raw, done]() mutable {
        raw->stop();
        raw.reset();
        done->store(true, std::memory_order_release);
    });
    m_retiring.push_back(std::move(rs));
}

void FeedGridWidget::reap_retired_streams(bool wait_all) {
    for (auto it = m_retiring.begin(); it != m_retiring.end(); ) {
        if (wait_all || it->done->load(std::memory_order_acquire)) {
            if (it->thread.joinable())
                it->thread.join();
            it = m_retiring.erase(it);
        } else {
            ++it;
        }
    }
}

void FeedGridWidget::shutdown_streams() {
    AudioOutput::instance().set_active_owner(0);
    for (auto &kv : m_streams) {
        if (kv.second.pending_stream)
            retire_stream(std::move(kv.second.pending_stream));
        if (kv.second.stream)
            retire_stream(std::move(kv.second.stream));
        m_video_renderer.destroy_slot(kv.second.tex_slot);
    }
    m_streams.clear();
    reap_retired_streams(true);
    m_video_renderer.shutdown();
}

void FeedGridWidget::sync_audio() {
    uint64_t active_owner = 0;
    for (const RoomInfo *r : m_rooms) {
        if (!r || r->audio_muted || r->talkback_active)
            continue;
        if (r->status == RoomStatus::Offline || r->status == RoomStatus::Paused)
            continue;
        auto it = m_streams.find(r->id);
        if (it != m_streams.end() && it->second.stream) {
            active_owner = static_cast<uint64_t>(r->id);
            break;
        }
    }

    AudioOutput::instance().set_active_owner(active_owner);
    for (auto &kv : m_streams) {
        uint64_t rid = static_cast<uint64_t>(kv.first);
        if (kv.second.stream)
            kv.second.stream->set_audio_enabled(rid == active_owner && active_owner != 0, rid);
        // Never play audio from a warming-up pending stream until it takes over.
        if (kv.second.pending_stream)
            kv.second.pending_stream->set_audio_enabled(false, 0);
    }
}

void FeedGridWidget::sync_streams() {
    struct DesiredStream {
        std::string url;
        bool is_sub = false;
    };
    std::unordered_map<int, DesiredStream> desired;

    // In Spotlight mode, keep all active rooms connected and decoding in the
    // background so returning to the grid displays them immediately without
    // waiting for RTSP reconnect / next keyframe. Only the spotlighted room is
    // promoted to its high-res main stream_url (when dual-stream is configured).
    int spotlight_room_id = -1;
    if (m_grid_mode == GridMode::Spotlight && !m_rooms.empty()) {
        spotlight_room_id = m_rooms.front()->id;
        for (const RoomInfo *r : m_rooms) {
            if (r && r->id == m_selected_id) {
                spotlight_room_id = r->id;
                break;
            }
        }
    }

    for (const RoomInfo *r : m_rooms) {
        if (!r)
            continue;
        if (r->status == RoomStatus::Offline || r->status == RoomStatus::Paused)
            continue;

        // Dual-stream selection: use substream_url in Grid views (and for
        // background rooms while another room is spotlighted); promote the
        // spotlighted room to its main stream_url.
        const bool is_spotlighted = (m_grid_mode == GridMode::Spotlight && r->id == spotlight_room_id);
        std::string chosen_url;
        bool is_sub = false;
        if (!is_spotlighted && !r->substream_url.empty()) {
            chosen_url = r->substream_url;
            is_sub = true;
        } else if (!r->stream_url.empty()) {
            chosen_url = r->stream_url;
            is_sub = false;
        } else if (!r->substream_url.empty()) {
            chosen_url = r->substream_url;
            is_sub = true;
        }
        if (!chosen_url.empty())
            desired[r->id] = DesiredStream{chosen_url, is_sub};
    }

    // Stop and clean up streams no longer active
    for (auto it = m_streams.begin(); it != m_streams.end(); ) {
        if (desired.find(it->first) == desired.end()) {
            if (it->second.pending_stream)
                retire_stream(std::move(it->second.pending_stream));
            if (it->second.stream)
                retire_stream(std::move(it->second.stream));
            m_video_renderer.destroy_slot(it->second.tex_slot);
            it = m_streams.erase(it);
        } else {
            ++it;
        }
    }

    // Start or update active streams (make-before-break handover when switching URLs)
    for (const auto &[room_id, d] : desired) {
        auto &entry = m_streams[room_id];
        if (!entry.stream) {
            entry.stream = std::make_unique<RtspStream>();
            entry.using_substream = d.is_sub;
            entry.last_seen_gen = 0;
            entry.stream->start(d.url);
            continue;
        }

        if (entry.stream->url() == d.url) {
            // Already displaying the desired URL; cancel any in-flight alternate switch.
            entry.using_substream = d.is_sub;
            if (entry.pending_stream)
                retire_stream(std::move(entry.pending_stream));
            continue;
        }

        // Desired URL differs from the currently active stream.
        const bool current_is_live =
            entry.tex_slot.nvg_image > 0 &&
            entry.stream->stats().state == StreamState::Streaming;

        if (current_is_live) {
            // Make-before-break: keep the current stream playing live while the
            // alternate tier (e.g. Spotlight HD or Grid Sub) connects and gets its
            // first keyframe in `pending_stream`.
            if (!entry.pending_stream || entry.pending_stream->url() != d.url) {
                if (entry.pending_stream)
                    retire_stream(std::move(entry.pending_stream));
                entry.pending_stream = std::make_unique<RtspStream>();
                entry.pending_last_gen = 0;
                entry.pending_started_at = glfwGetTime();
                entry.pending_is_substream = d.is_sub;
                entry.pending_stream->set_audio_enabled(false, 0);
                entry.pending_stream->start(d.url);
            } else {
                entry.pending_is_substream = d.is_sub;
            }
        } else {
            // Current stream isn't live anyway: switch directly.
            if (entry.pending_stream)
                retire_stream(std::move(entry.pending_stream));
            entry.using_substream = d.is_sub;
            entry.last_seen_gen = 0;
            entry.stream->start(d.url);
        }
    }

    sync_audio();
}

void FeedGridWidget::upload_video_frames(NVGcontext *ctx) {
    if (!ctx)
        return;

    reap_retired_streams(false);

    // In Spotlight mode, skip OpenGL uploads for non-visible background rooms
    // (their decode threads keep running and holding only the latest frame, so
    // the very first frame back in Grid mode uploads and displays immediately).
    int spotlight_room_id = -1;
    if (m_grid_mode == GridMode::Spotlight && !m_rooms.empty()) {
        spotlight_room_id = m_rooms.front()->id;
        for (const RoomInfo *r : m_rooms) {
            if (r && r->id == m_selected_id) {
                spotlight_room_id = r->id;
                break;
            }
        }
    }

    bool audio_needs_sync = false;

    for (auto &kv : m_streams) {
        RoomStreamEntry &entry = kv.second;

        if (entry.pending_stream) {
            const StreamState pending_state = entry.pending_stream->stats().state;
            const double pending_age = glfwGetTime() - entry.pending_started_at;
            if (pending_state == StreamState::Error || pending_age >= 5.0) {
                const bool use_substream = entry.pending_is_substream;
                m_video_renderer.destroy_slot(entry.tex_slot);
                std::unique_ptr<RtspStream> old_stream = std::move(entry.stream);
                entry.stream = std::move(entry.pending_stream);
                entry.using_substream = use_substream;
                entry.last_seen_gen = 0;
                entry.pending_last_gen = 0;
                entry.pending_started_at = 0.0;
                retire_stream(std::move(old_stream));
                audio_needs_sync = true;
                continue;
            }
        }

        // 1. Check whether a make-before-break alternate stream has delivered its
        //    first decoded frame; if so, seamlessly promote it and retire the old one!
        if (entry.pending_stream &&
            entry.pending_stream->acquire_latest_frame(entry.ui_frame_buf, entry.pending_last_gen)) {
            bool used_zc = false;
            bool zc_failed = false;
            m_video_renderer.upload_frame(ctx, entry.tex_slot, entry.ui_frame_buf,
                                          &used_zc, &zc_failed);
            entry.pending_stream->report_zero_copy_status(used_zc, zc_failed);

            std::unique_ptr<RtspStream> old_stream = std::move(entry.stream);
            entry.stream = std::move(entry.pending_stream);
            entry.last_seen_gen = entry.pending_last_gen;
            entry.pending_last_gen = 0;
            entry.using_substream = entry.pending_is_substream;
            retire_stream(std::move(old_stream));
            audio_needs_sync = true;
            continue;
        }

        if (spotlight_room_id >= 0 && kv.first != spotlight_room_id)
            continue;
        if (!entry.stream)
            continue;
        if (entry.stream->acquire_latest_frame(entry.ui_frame_buf, entry.last_seen_gen)) {
            bool used_zc = false;
            bool zc_failed = false;
            m_video_renderer.upload_frame(ctx, entry.tex_slot, entry.ui_frame_buf,
                                          &used_zc, &zc_failed);
            entry.stream->report_zero_copy_status(used_zc, zc_failed);
        }
    }

    if (audio_needs_sync)
        sync_audio();
}

void FeedGridWidget::live_stream_summary(int &streaming_count, int &hw_count,
                                         int &zc_count, int &configured_count) const {
    streaming_count = 0;
    hw_count = 0;
    zc_count = 0;
    configured_count = static_cast<int>(m_streams.size());
    for (const auto &kv : m_streams) {
        if (!kv.second.stream)
            continue;
        StreamStats st = kv.second.stream->stats();
        if (st.state == StreamState::Streaming) {
            ++streaming_count;
            if (st.hw_accelerated)
                ++hw_count;
            if (st.zero_copy)
                ++zc_count;
        }
    }
}

void FeedGridWidget::set_rooms(const std::vector<const RoomInfo *> &rooms) {
    const double now = glfwGetTime();

    // Build set of incoming room IDs
    std::unordered_map<int, const RoomInfo *> incoming;
    incoming.reserve(rooms.size());
    for (const RoomInfo *r : rooms) {
        if (r) incoming[r->id] = r;
    }

    bool any_anim_started = false;

    // Rooms that disappeared since last update become fading-out ghost tiles
    // (skip when in Spotlight mode or before the initial layout has drawn).
    for (auto it = m_tile_anims.begin(); it != m_tile_anims.end(); ) {
        if (incoming.find(it->first) == incoming.end()) {
            if (m_anim_seeded && it->second.positioned && m_grid_mode != GridMode::Spotlight) {
                ExitingTile ex;
                ex.room = it->second.snapshot;
                ex.x = it->second.x;
                ex.y = it->second.y;
                ex.w = it->second.w;
                ex.h = it->second.h;
                ex.exit_t0 = now;
                m_exiting_tiles.push_back(std::move(ex));
                any_anim_started = true;
            }
            it = m_tile_anims.erase(it);
        } else {
            ++it;
        }
    }

    // Update snapshots for existing rooms, and mark newly added rooms for fade-in
    for (const RoomInfo *r : rooms) {
        if (!r) continue;
        auto it = m_tile_anims.find(r->id);
        if (it == m_tile_anims.end()) {
            TileAnimState st;
            st.snapshot = *r;
            if (m_anim_seeded) {
                st.alpha = 0.0f;
                st.scale = 0.90f;
                st.entering = true;
                st.enter_t0 = now;
                any_anim_started = true;
            } else {
                st.alpha = 1.0f;
                st.scale = 1.0f;
                st.entering = false;
            }
            m_tile_anims.emplace(r->id, std::move(st));
        } else {
            it->second.snapshot = *r;
            // If this room was previously fading out (e.g. filter cleared), cancel its ghost
            m_exiting_tiles.erase(
                std::remove_if(m_exiting_tiles.begin(), m_exiting_tiles.end(),
                               [&](const ExitingTile &ex) { return ex.room.id == r->id; }),
                m_exiting_tiles.end());
        }
    }

    m_rooms = rooms;
    sync_streams();
    if (m_grid_mode != GridMode::Spotlight) {
        float ch = 0.0f;
        std::vector<TileRect> tmp;
        compute_tiles(tmp, ch);
        float max_scroll = std::max(0.0f, ch - static_cast<float>(m_size.y()));
        m_scroll_y = std::clamp(m_scroll_y, 0.0f, max_scroll);
        m_scroll_target_y = m_scroll_animating
            ? std::clamp(m_scroll_target_y, 0.0f, max_scroll) : m_scroll_y;
    }
    if (any_anim_started || m_anim_seeded) {
        m_anim_last_t = now;
        set_anim_registered(true);
    }
    if (Screen *s = screen())
        s->redraw();
}

void FeedGridWidget::set_selected_room_id(int room_id) {
    if (m_selected_id == room_id)
        return;
    m_selected_id = room_id;
    if (m_grid_mode == GridMode::Spotlight)
        sync_streams();
    if (Screen *s = screen())
        s->redraw();
}

void FeedGridWidget::set_grid_mode(GridMode mode) {
    if (mode == m_grid_mode)
        return;
    if (mode != GridMode::Spotlight)
        m_prev_grid_mode = mode;
    m_grid_mode = mode;
    // Leave m_scroll_y untouched when entering/exiting Spotlight so the tile
    // zooms straight from its exact on-screen position and returns to the same
    // scroll offset. Only clamp when switching into a non-Spotlight grid mode.
    if (mode != GridMode::Spotlight) {
        std::vector<TileRect> tmp;
        float ch = 0.0f;
        compute_tiles(tmp, ch);
        float max_scroll = std::max(0.0f, ch - static_cast<float>(m_size.y()));
        m_scroll_y = std::clamp(m_scroll_y, 0.0f, max_scroll);
        m_scroll_target_y = m_scroll_animating
            ? std::clamp(m_scroll_target_y, 0.0f, max_scroll) : m_scroll_y;
    }
    m_exiting_tiles.clear();
    sync_streams();
    if (m_anim_seeded) {
        m_anim_last_t = glfwGetTime();
        set_anim_registered(true);
    }
    if (Screen *s = screen())
        s->redraw();
}

void FeedGridWidget::ensure_room_visible(int room_id) {
    if (m_size.y() <= 0 || m_grid_mode == GridMode::Spotlight)
        return;
    std::vector<TileRect> tiles;
    float content_h = 0.0f;
    compute_tiles(tiles, content_h);
    for (const TileRect &t : tiles) {
        if (t.room_id != room_id)
            continue;
        float top = t.y + m_scroll_y;
        float bot = top + t.h;
        float view_h = static_cast<float>(m_size.y());
        if (top < m_scroll_y + kGridPad)
            m_scroll_y = std::max(0.0f, top - kGridPad);
        else if (bot > m_scroll_y + view_h - kGridPad)
            m_scroll_y = std::min(std::max(0.0f, content_h - view_h),
                                  bot - view_h + kGridPad);
        break;
    }
    m_scroll_target_y = m_scroll_y;
    m_scroll_animating = false;
    if (Screen *s = screen())
        s->redraw();
}

Vector2i FeedGridWidget::preferred_size(NVGcontext *) const {
    return Vector2i(640, 480);
}

void FeedGridWidget::ensure_placeholder_loaded(NVGcontext *ctx) {
    if (m_placeholder_tried || !ctx)
        return;
    m_placeholder_tried = true;
    m_img_ctx = ctx;

    std::vector<std::string> candidates;
    if (!m_placeholder_path.empty())
        candidates.push_back(m_placeholder_path);
#ifdef SAFEWATCH_RESOURCE_DIR
    candidates.push_back(std::string(SAFEWATCH_RESOURCE_DIR) + "/room_placeholder.png");
    candidates.push_back(std::string(SAFEWATCH_RESOURCE_DIR) + "/room_placeholder.jpg");
#endif
    candidates.push_back("safewatch/resources/room_placeholder.png");
    candidates.push_back("safewatch/resources/room_placeholder.jpg");
    candidates.push_back("../safewatch/resources/room_placeholder.png");
    candidates.push_back("../safewatch/resources/room_placeholder.jpg");

    for (const std::string &path : candidates) {
        int img = nvgCreateImage(ctx, path.c_str(), NVG_IMAGE_GENERATE_MIPMAPS);
        if (img > 0) {
            m_placeholder_img = img;
            nvgImageSize(ctx, img, &m_placeholder_w, &m_placeholder_h);
            break;
        }
    }
}

void FeedGridWidget::compute_tiles(std::vector<TileRect> &out, float &content_h) const {
    out.clear();
    content_h = 0.0f;
    if (m_rooms.empty() || m_size.x() <= 20 || m_size.y() <= 20)
        return;

    const float avail_w = std::max(1.0f, static_cast<float>(m_size.x()) - 2.0f * kGridPad);
    const float avail_h = std::max(1.0f, static_cast<float>(m_size.y()) - 2.0f * kGridPad);

    if (m_grid_mode == GridMode::Spotlight) {
        const RoomInfo *target = m_rooms.front();
        for (const RoomInfo *r : m_rooms) {
            if (r->id == m_selected_id) {
                target = r;
                break;
            }
        }
        // Maximize 16:9 feed inside the available viewport
        float tw = avail_w;
        float th = tw * kAspect169;
        if (th > avail_h) {
            th = avail_h;
            tw = th / kAspect169;
        }
        TileRect tr;
        tr.room_id = target->id;
        tr.room = target;
        tr.w = tw;
        tr.h = th;
        tr.x = kGridPad + (avail_w - tw) * 0.5f;
        tr.y = kGridPad + (avail_h - th) * 0.5f;
        const float btn = 26.0f;
        tr.spot_x = tr.x + tr.w - 10.0f - btn;
        tr.spot_y = tr.y + 10.0f;
        tr.spot_w = btn;
        tr.spot_h = btn;
        tr.mute_x = tr.spot_x - 6.0f - btn;
        tr.mute_y = tr.y + 10.0f;
        tr.mute_w = btn;
        tr.mute_h = btn;
        out.push_back(tr);
        content_h = static_cast<float>(m_size.y());
        return;
    }

    int cols = 2;
    switch (m_grid_mode) {
    case GridMode::Grid2x2: cols = 2; break;
    case GridMode::Grid3x2: cols = 3; break;
    case GridMode::Grid3x3: cols = 3; break;
    case GridMode::Auto:
    default: {
        size_t n = m_rooms.size();
        if (n <= 1)      cols = 1;
        else if (n <= 4) cols = 2;
        else if (n <= 9) cols = avail_w >= 840.0f ? 3 : 2;
        else             cols = avail_w >= 1150.0f ? 4 : (avail_w >= 760.0f ? 3 : 2);
        break;
    }
    case GridMode::Spotlight: break;
    }

    const int n = static_cast<int>(m_rooms.size());
    const int rows = (n + cols - 1) / cols;

    float tile_w = (avail_w - kTileGap * static_cast<float>(cols - 1)) / static_cast<float>(cols);
    float tile_h = tile_w * kAspect169;

    // For fixed grids (2x2, 3x2, 3x3) or Auto with <= 6 tiles, fit vertically
    // when all rows can comfortably fit without making tiles tiny.
    if (rows > 0) {
        float max_row_h = (avail_h - kTileGap * static_cast<float>(rows - 1)) / static_cast<float>(rows);
        float min_tile_h = (m_grid_mode == GridMode::Grid3x3) ? 130.0f : 165.0f;
        if (tile_h > max_row_h && max_row_h >= min_tile_h) {
            tile_h = max_row_h;
            tile_w = tile_h / kAspect169;
        }
    }

    float total_grid_w = tile_w * static_cast<float>(cols) + kTileGap * static_cast<float>(cols - 1);
    float origin_x = kGridPad + std::max(0.0f, (avail_w - total_grid_w) * 0.5f);

    float total_grid_h = tile_h * static_cast<float>(rows) + kTileGap * static_cast<float>(rows - 1);
    content_h = total_grid_h + 2.0f * kGridPad;
    float origin_y = (total_grid_h < avail_h)
        ? (kGridPad + (avail_h - total_grid_h) * 0.5f)
        : kGridPad;

    for (int i = 0; i < n; ++i) {
        int r = i / cols;
        int c = i % cols;
        TileRect tr;
        tr.room_id = m_rooms[i]->id;
        tr.room = m_rooms[i];
        tr.w = tile_w;
        tr.h = tile_h;
        tr.x = origin_x + static_cast<float>(c) * (tile_w + kTileGap);
        tr.y = origin_y + static_cast<float>(r) * (tile_h + kTileGap) - m_scroll_y;
        const float btn = 24.0f;
        tr.spot_x = tr.x + tr.w - 8.0f - btn;
        tr.spot_y = tr.y + 8.0f;
        tr.spot_w = btn;
        tr.spot_h = btn;
        tr.mute_x = tr.spot_x - 5.0f - btn;
        tr.mute_y = tr.y + 8.0f;
        tr.mute_w = btn;
        tr.mute_h = btn;
        out.push_back(tr);
    }
}

bool FeedGridWidget::hit_rect(float px, float py, float x, float y, float w, float h) {
    return px >= x && px <= x + w && py >= y && py <= y + h;
}

std::string FeedGridWidget::current_clock_string() {
    std::time_t now = std::time(nullptr);
    std::tm tm_buf{};
#ifdef _WIN32
    localtime_s(&tm_buf, &now);
#else
    localtime_r(&now, &tm_buf);
#endif
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d",
                  tm_buf.tm_hour, tm_buf.tm_min, tm_buf.tm_sec);
    return buf;
}

void FeedGridWidget::draw_procedural_room(NVGcontext *ctx, float x, float y,
                                          float w, float h, int variant) const {
    // Fallback CCTV-style architectural room silhouette if the photo file is missing.
    NVGpaint bg = nvgLinearGradient(ctx, x, y, x, y + h,
                                    nvgRGBA(34, 42, 54, 255),
                                    nvgRGBA(18, 22, 29, 255));
    nvgBeginPath(ctx);
    nvgRect(ctx, x, y, w, h);
    nvgFillPaint(ctx, bg);
    nvgFill(ctx);

    // Subtle floor perspective trapezoid
    float fy = y + h * 0.58f;
    nvgBeginPath(ctx);
    nvgMoveTo(ctx, x + w * 0.08f, fy);
    nvgLineTo(ctx, x + w * 0.92f, fy);
    nvgLineTo(ctx, x + w, y + h);
    nvgLineTo(ctx, x, y + h);
    nvgClosePath(ctx);
    nvgFillColor(ctx, nvgRGBA(44, 54, 68, 255));
    nvgFill(ctx);

    // Window glow on upper wall
    float wx = (variant % 2 == 0) ? (x + w * 0.64f) : (x + w * 0.14f);
    nvgBeginPath(ctx);
    nvgRoundedRect(ctx, wx, y + h * 0.16f, w * 0.22f, h * 0.24f, 3.0f);
    nvgFillColor(ctx, nvgRGBA(96, 128, 158, 90));
    nvgFill(ctx);

    // Hospital bed silhouette
    float bx = x + w * 0.28f;
    float by = y + h * 0.48f;
    float bw = w * 0.44f;
    float bh = h * 0.28f;
    nvgBeginPath(ctx);
    nvgRoundedRect(ctx, bx, by, bw, bh, 5.0f);
    nvgFillColor(ctx, nvgRGBA(170, 185, 200, 110));
    nvgFill(ctx);
    nvgBeginPath(ctx);
    nvgRoundedRect(ctx, bx + bw * 0.06f, by + bh * 0.12f, bw * 0.24f, bh * 0.34f, 3.0f);
    nvgFillColor(ctx, nvgRGBA(225, 232, 240, 140));
    nvgFill(ctx);

    // Center placeholder label
    nvgFontFace(ctx, "sans");
    nvgFontSize(ctx, std::clamp(h * 0.075f, 11.0f, 16.0f));
    nvgTextAlign(ctx, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
    nvgFillColor(ctx, nvgRGBA(210, 222, 236, 175));
    nvgText(ctx, x + w * 0.5f, y + h * 0.72f, "Connecting...", nullptr);
}

void FeedGridWidget::draw_tile(NVGcontext *ctx, const TileRect &t,
                               const std::string &clock_str, float pulse,
                               bool hovered, float alpha, float scale) const {
    const RoomInfo &r = *t.room;
    const bool selected = (r.id == m_selected_id);
    const bool alert    = (r.status == RoomStatus::Alert);
    const bool paused   = (r.status == RoomStatus::Paused);
    const bool offline  = (r.status == RoomStatus::Offline);

    if (alpha <= 0.005f)
        return;

    nvgSave(ctx);
    if (alpha < 0.999f)
        nvgGlobalAlpha(ctx, std::clamp(alpha, 0.0f, 1.0f));
    if (std::abs(scale - 1.0f) > 0.001f) {
        const float cx = t.x + t.w * 0.5f;
        const float cy = t.y + t.h * 0.5f;
        nvgTranslate(ctx, cx, cy);
        nvgScale(ctx, scale, scale);
        nvgTranslate(ctx, -cx, -cy);
    }

    // Subtle card elevation shadow
    NVGpaint sh = nvgBoxGradient(ctx, t.x, t.y + 3.0f, t.w, t.h, kTileRad, 14.0f,
                                 nvgRGBA(0, 0, 0, 95), nvgRGBA(0, 0, 0, 0));
    nvgBeginPath(ctx);
    nvgRect(ctx, t.x - 10.0f, t.y - 6.0f, t.w + 20.0f, t.h + 22.0f);
    nvgRoundedRect(ctx, t.x, t.y, t.w, t.h, kTileRad);
    nvgPathWinding(ctx, NVG_HOLE);
    nvgFillPaint(ctx, sh);
    nvgFill(ctx);

    // Clip interior of tile
    nvgSave(ctx);
    nvgIntersectScissor(ctx, t.x, t.y, t.w, t.h);

    // Look up live RTSP stream state for this room (if configured and active)
    int live_img = 0;
    int live_w = 0, live_h = 0;
    StreamStats stream_stats;
    bool has_stream = false;
    bool is_substream = false;
    bool switching_tier = false;
    bool switching_to_sub = false;
    if (!offline && !paused) {
        auto sit = m_streams.find(r.id);
        if (sit != m_streams.end()) {
            has_stream = true;
            is_substream = sit->second.using_substream;
            if (sit->second.pending_stream) {
                switching_tier = true;
                switching_to_sub = sit->second.pending_is_substream;
            }
            if (sit->second.stream)
                stream_stats = sit->second.stream->stats();
            if (sit->second.tex_slot.nvg_image > 0 &&
                sit->second.tex_slot.width > 0 && sit->second.tex_slot.height > 0) {
                live_img = sit->second.tex_slot.nvg_image;
                live_w = sit->second.tex_slot.width;
                live_h = sit->second.tex_slot.height;
            }
        }
    }

    if (offline) {
        // Offline slate screen
        NVGpaint off_bg = nvgLinearGradient(ctx, t.x, t.y, t.x, t.y + t.h,
                                            nvgRGBA(28, 30, 36, 255),
                                            nvgRGBA(16, 18, 22, 255));
        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, t.x, t.y, t.w, t.h, kTileRad);
        nvgFillPaint(ctx, off_bg);
        nvgFill(ctx);

        nvgFontFace(ctx, "icons");
        nvgFontSize(ctx, std::clamp(t.h * 0.18f, 20.0f, 44.0f));
        nvgTextAlign(ctx, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        nvgFillColor(ctx, nvgRGBA(160, 166, 178, 165));
        nvgText(ctx, t.x + t.w * 0.5f, t.y + t.h * 0.45f,
                utf8(FA_VIDEO_SLASH).data(), nullptr);

        nvgFontFace(ctx, "sans-bold");
        nvgFontSize(ctx, std::clamp(t.h * 0.068f, 12.0f, 18.0f));
        nvgFillColor(ctx, nvgRGBA(185, 190, 200, 200));
        nvgText(ctx, t.x + t.w * 0.5f, t.y + t.h * 0.60f,
                "CAMERA OFFLINE", nullptr);
    } else if (live_img > 0) {
        // Live hardware/software decoded RTSP camera frame (aspect-fill cover crop)
        const float img_w = static_cast<float>(live_w);
        const float img_h = static_cast<float>(live_h);
        const float scale = std::max(t.w / img_w, t.h / img_h);
        const float dw = img_w * scale;
        const float dh = img_h * scale;
        const float ox = t.x + (t.w - dw) * 0.5f;
        const float oy = t.y + (t.h - dh) * 0.5f;

        NVGpaint img_paint = nvgImagePattern(ctx, ox, oy, dw, dh, 0.0f, live_img, 1.0f);
        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, t.x, t.y, t.w, t.h, kTileRad);
        nvgFillPaint(ctx, img_paint);
        nvgFill(ctx);

        // If a previously live camera stalls or disconnects, dim the frozen frame
        // and display a clear operator overlay while automatic reconnect runs.
        const bool is_reconnecting = (stream_stats.state == StreamState::Reconnecting ||
                                      stream_stats.state == StreamState::Connecting);
        const bool is_error        = (stream_stats.state == StreamState::Error);
        const bool is_stalled      = stream_stats.stalled;
        if (is_reconnecting || is_error || is_stalled) {
            nvgBeginPath(ctx);
            nvgRoundedRect(ctx, t.x, t.y, t.w, t.h, kTileRad);
            nvgFillColor(ctx, nvgRGBA(10, 14, 22, 165));
            nvgFill(ctx);

            const char *msg = is_error ? "STREAM ERROR · RETRYING..."
                                       : (is_stalled ? "FEED STALLED · RECONNECTING..."
                                                     : "SIGNAL LOST · RECONNECTING...");
            const float fs = std::clamp(t.h * 0.056f, 11.0f, 14.5f);
            nvgFontFace(ctx, "sans-bold");
            nvgFontSize(ctx, fs);
            float tw = nvgTextBounds(ctx, 0, 0, msg, nullptr, nullptr);
            float mh = fs + 16.0f;
            float mw = std::min(tw + 38.0f, t.w - 24.0f);
            float px = t.x + (t.w - mw) * 0.5f;
            float py = t.y + (t.h - mh) * 0.5f;

            nvgBeginPath(ctx);
            nvgRoundedRect(ctx, px, py, mw, mh, mh * 0.5f);
            nvgFillColor(ctx, nvgRGBA(24, 20, 14, 225));
            nvgFill(ctx);
            nvgStrokeWidth(ctx, 1.5f);
            nvgStrokeColor(ctx, nvgRGBAf(1.0f, 0.70f, 0.25f, 0.55f + 0.45f * pulse));
            nvgStroke(ctx);

            // Pulsing warning dot
            nvgBeginPath(ctx);
            nvgCircle(ctx, px + 14.0f, py + mh * 0.5f, 4.0f);
            nvgFillColor(ctx, nvgRGBAf(1.0f, 0.70f, 0.25f, 0.55f + 0.45f * pulse));
            nvgFill(ctx);

            nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
            nvgFillColor(ctx, nvgRGBA(255, 232, 185, 245));
            std::string drawn_msg = truncate_text(ctx, msg, mw - 30.0f);
            nvgText(ctx, px + 24.0f, py + mh * 0.5f, drawn_msg.c_str(), nullptr);
        }
    } else if (m_placeholder_img > 0 && m_placeholder_w > 0 && m_placeholder_h > 0) {
        // Aspect-fill (cover) crop of the "Connecting..." placeholder graphic.
        // Never mirror or pan so the centered bed icon and text remain crisp and legible.
        const float img_w = static_cast<float>(m_placeholder_w);
        const float img_h = static_cast<float>(m_placeholder_h);
        const float scale = std::max(t.w / img_w, t.h / img_h);
        const float dw = img_w * scale;
        const float dh = img_h * scale;
        const float ox = t.x + (t.w - dw) * 0.5f;
        const float oy = t.y + (t.h - dh) * 0.5f;

        NVGpaint img_paint = nvgImagePattern(ctx, ox, oy, dw, dh, 0.0f,
                                             m_placeholder_img, 1.0f);
        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, t.x, t.y, t.w, t.h, kTileRad);
        nvgFillPaint(ctx, img_paint);
        nvgFill(ctx);

        if (paused) {
            // Privacy shade overlay when paused
            nvgBeginPath(ctx);
            nvgRoundedRect(ctx, t.x, t.y, t.w, t.h, kTileRad);
            nvgFillColor(ctx, nvgRGBA(14, 18, 26, 225));
            nvgFill(ctx);

            nvgFontFace(ctx, "icons");
            nvgFontSize(ctx, std::clamp(t.h * 0.16f, 18.0f, 38.0f));
            nvgTextAlign(ctx, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
            nvgFillColor(ctx, nvgRGBA(255, 195, 90, 235));
            nvgText(ctx, t.x + t.w * 0.5f, t.y + t.h * 0.45f,
                    utf8(FA_EYE_SLASH).data(), nullptr);

            nvgFontFace(ctx, "sans-bold");
            nvgFontSize(ctx, std::clamp(t.h * 0.065f, 12.0f, 17.0f));
            nvgFillColor(ctx, nvgRGBA(255, 220, 150, 235));
            nvgText(ctx, t.x + t.w * 0.5f, t.y + t.h * 0.59f,
                    "PRIVACY PAUSE", nullptr);
        } else if (has_stream && (stream_stats.state == StreamState::Reconnecting ||
                                  stream_stats.state == StreamState::Error)) {
            const char *msg = (stream_stats.state == StreamState::Error)
                ? "STREAM ERROR · RETRYING..."
                : "RECONNECTING...";
            nvgFontFace(ctx, "sans-bold");
            nvgFontSize(ctx, std::clamp(t.h * 0.052f, 10.5f, 13.5f));
            float mw = nvgTextBounds(ctx, 0, 0, msg, nullptr, nullptr) + 24.0f;
            float mh = 24.0f;
            float py = t.y + t.h * 0.72f - mh * 0.5f;
            nvgBeginPath(ctx);
            nvgRoundedRect(ctx, t.x + (t.w - mw) * 0.5f, py, mw, mh, 12.0f);
            nvgFillColor(ctx, nvgRGBA(24, 20, 14, 215));
            nvgFill(ctx);
            nvgStrokeWidth(ctx, 1.0f);
            nvgStrokeColor(ctx, nvgRGBAf(1.0f, 0.70f, 0.25f, 0.6f + 0.4f * pulse));
            nvgStroke(ctx);
            nvgTextAlign(ctx, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
            nvgFillColor(ctx, nvgRGBA(255, 224, 165, 240));
            nvgText(ctx, t.x + t.w * 0.5f, py + mh * 0.5f, msg, nullptr);
        }
    } else {
        draw_procedural_room(ctx, t.x, t.y, t.w, t.h, r.feed_variant);
    }

    // Alert red vignette wash
    if (alert) {
        float a = 0.08f + 0.10f * pulse;
        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, t.x, t.y, t.w, t.h, kTileRad);
        nvgFillColor(ctx, nvgRGBAf(1.0f, 0.18f, 0.16f, a));
        nvgFill(ctx);
    }

    // Top & bottom gradient scrims (vignette shadows) on the selected stream only
    if (selected) {
        float top_h = std::clamp(t.h * 0.24f, 40.0f, 64.0f);
        NVGpaint top_scrim = nvgLinearGradient(ctx, t.x, t.y, t.x, t.y + top_h,
                                               nvgRGBA(8, 12, 18, 200),
                                               nvgRGBA(8, 12, 18, 0));
        nvgBeginPath(ctx);
        nvgRect(ctx, t.x, t.y, t.w, top_h);
        nvgFillPaint(ctx, top_scrim);
        nvgFill(ctx);

        float bot_h = std::clamp(t.h * 0.30f, 48.0f, 76.0f);
        NVGpaint bot_scrim = nvgLinearGradient(ctx, t.x, t.y + t.h - bot_h, t.x, t.y + t.h,
                                               nvgRGBA(8, 12, 18, 0),
                                               nvgRGBA(8, 12, 18, 225));
        nvgBeginPath(ctx);
        nvgRect(ctx, t.x, t.y + t.h - bot_h, t.w, bot_h);
        nvgFillPaint(ctx, bot_scrim);
        nvgFill(ctx);
    }

    // ---- Top-left HUD: Room pill + Status badge ----
    const float pad = 9.0f;
    const float hud_fs = std::clamp(t.h * 0.058f, 11.5f, 14.5f);
    std::string room_tag = r.unit.empty()
        ? format_room_label(r.room_number, true)
        : (r.unit + "  ·  " + format_room_label(r.room_number, true));

    // Reserve only what the signal/status badge actually needs so the room pill
    // uses all available horizontal space before truncating.
    float badge_reserve = 28.0f + 12.0f;
    if (r.status != RoomStatus::Monitoring) {
        const char *slbl = status_label(r.status);
        nvgFontFace(ctx, "sans-bold");
        nvgFontSize(ctx, std::max(10.0f, hud_fs - 1.5f));
        float st_w = nvgTextBounds(ctx, 0, 0, slbl, nullptr, nullptr) + 20.0f;
        badge_reserve = st_w + 12.0f + ((alert && has_stream) ? (5.0f + 28.0f) : 0.0f);
    }
    const float max_top_span = std::max(40.0f, t.mute_x - (t.x + pad) - 6.0f);
    const float pill_max_w = std::min(max_top_span, std::max(60.0f, max_top_span - badge_reserve));

    nvgFontFace(ctx, "sans-bold");
    nvgFontSize(ctx, hud_fs);
    nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
    float tag_w = nvgTextBounds(ctx, 0, 0, room_tag.c_str(), nullptr, nullptr);
    float pill_h = hud_fs + 10.0f;
    float pill_w = std::min(tag_w + 16.0f, pill_max_w);

    nvgBeginPath(ctx);
    nvgRoundedRect(ctx, t.x + pad, t.y + pad, pill_w, pill_h, 6.0f);
    nvgFillColor(ctx, nvgRGBA(12, 16, 24, 185));
    nvgFill(ctx);
    nvgFillColor(ctx, nvgRGBA(245, 248, 252, 245));
    std::string drawn_tag = truncate_text(ctx, room_tag, pill_w - 14.0f);
    nvgText(ctx, t.x + pad + 8.0f, t.y + pad + pill_h * 0.5f, drawn_tag.c_str(), nullptr);

    // ---- Signal bars pill (replaces LIVE label) + Alert/Paused/Offline badge ----
    auto draw_signal_pill = [&](float sx, float sy, float sh, int bars) -> float {
        const float sw = 28.0f;
        if (sx + sw >= t.mute_x - 6.0f)
            return 0.0f;
        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, sx, sy, sw, sh, 6.0f);
        nvgFillColor(ctx, nvgRGBA(12, 16, 24, 185));
        nvgFill(ctx);

        const float bw = 2.8f;
        const float gap = 2.0f;
        const float total_bw = 4.0f * bw + 3.0f * gap;
        const float bx0 = sx + (sw - total_bw) * 0.5f;
        const float base_y = sy + sh - std::max(3.5f, sh * 0.19f);
        static const float kHeightFracs[4] = {0.22f, 0.35f, 0.48f, 0.62f};

        NVGcolor active_col = nvgRGBA(96, 162, 118, 190); // 3-4 bars: muted sage green
        if (bars == 2)
            active_col = nvgRGBA(224, 168, 72, 220);      // 2 bars: muted amber
        else if (bars == 1)
            active_col = nvgRGBA(228, 78, 68, 235);       // 1 bar: degraded red
        const NVGcolor dim_col = nvgRGBA(255, 255, 255, 48);

        for (int i = 0; i < 4; ++i) {
            float bh = std::max(3.0f, sh * kHeightFracs[i]);
            float bx = bx0 + static_cast<float>(i) * (bw + gap);
            nvgBeginPath(ctx);
            nvgRoundedRect(ctx, bx, base_y - bh, bw, bh, 1.1f);
            nvgFillColor(ctx, (i < bars) ? active_col : dim_col);
            nvgFill(ctx);
        }
        return sw;
    };

    float st_x = t.x + pad + pill_w + 6.0f;
    if (r.status == RoomStatus::Monitoring) {
        // Replace LIVE label with cellular-style stream signal quality bars
        const int bars = has_stream ? stream_stats.signal_bars : 0;
        draw_signal_pill(st_x, t.y + pad, pill_h, bars);
    } else {
        // Keep ALERT / PAUSED / OFFLINE status pill
        Color sc = status_color(r.status);
        const char *slbl = status_label(r.status);
        nvgFontFace(ctx, "sans-bold");
        nvgFontSize(ctx, std::max(10.0f, hud_fs - 1.5f));
        float st_tw = nvgTextBounds(ctx, 0, 0, slbl, nullptr, nullptr);
        float st_w = st_tw + 20.0f;
        if (st_x + st_w < t.mute_x - 6.0f) {
            nvgBeginPath(ctx);
            nvgRoundedRect(ctx, st_x, t.y + pad, st_w, pill_h, 6.0f);
            nvgFillColor(ctx, alert
                ? nvgRGBAf(sc.r(), sc.g(), sc.b(), 0.72f + 0.25f * pulse)
                : nvgRGBA(12, 16, 24, 185));
            nvgFill(ctx);

            // Status dot
            nvgBeginPath(ctx);
            nvgCircle(ctx, st_x + 8.5f, t.y + pad + pill_h * 0.5f, 3.3f);
            nvgFillColor(ctx, alert ? nvgRGBA(255, 255, 255, 255)
                                    : nvgRGBAf(sc.r(), sc.g(), sc.b(), 1.0f));
            nvgFill(ctx);

            nvgFillColor(ctx, nvgRGBA(255, 255, 255, 245));
            nvgText(ctx, st_x + 15.0f, t.y + pad + pill_h * 0.5f, slbl, nullptr);

            // For active Alert rooms with a stream, also show signal bars right beside ALERT
            if (alert && has_stream)
                draw_signal_pill(st_x + st_w + 5.0f, t.y + pad, pill_h, stream_stats.signal_bars);
        }
    }

    // ---- Top-right HUD: Quick Mute + Spotlight buttons + Timestamp ----
    auto draw_hud_btn = [&](float bx, float by, float bw, float bh, int icon,
                            bool active, Color active_col) {
        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, bx, by, bw, bh, 6.0f);
        if (active)
            nvgFillColor(ctx, nvgRGBAf(active_col.r(), active_col.g(), active_col.b(), 0.85f));
        else
            nvgFillColor(ctx, nvgRGBA(12, 16, 24, hovered ? 195 : 145));
        nvgFill(ctx);

        nvgFontFace(ctx, "icons");
        nvgFontSize(ctx, bh * 0.52f);
        nvgTextAlign(ctx, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        nvgFillColor(ctx, nvgRGBA(245, 248, 252, active ? 255 : 220));
        nvgText(ctx, bx + bw * 0.5f, by + bh * 0.5f, utf8(icon).data(), nullptr);
    };

    int audio_icon = r.talkback_active ? FA_MICROPHONE
                                       : (r.audio_muted ? FA_VOLUME_MUTE : FA_VOLUME_UP);
    bool audio_lit = r.talkback_active || !r.audio_muted;
    Color audio_col = r.talkback_active ? Color(10, 132, 255, 255) : Color(52, 199, 89, 255);
    draw_hud_btn(t.mute_x, t.mute_y, t.mute_w, t.mute_h, audio_icon, audio_lit, audio_col);

    int spot_icon = (m_grid_mode == GridMode::Spotlight) ? FA_COMPRESS : FA_EXPAND;
    draw_hud_btn(t.spot_x, t.spot_y, t.spot_w, t.spot_h, spot_icon,
                 m_grid_mode == GridMode::Spotlight, Color(10, 132, 255, 255));

    // ---- Bottom HUD: Patient Name (+ Notes preview & Clock/Telemetry on selected) ----
    const float name_fs = std::clamp(t.h * 0.068f, 13.0f, 18.0f);
    const float note_fs = std::clamp(t.h * 0.052f, 11.0f, 13.5f);
    const float full_text_w = std::max(20.0f, t.w - 2.0f * pad);
    const bool show_bottom_line = selected && t.h >= 120.0f;

    // Monospace live clock + decoder telemetry bottom-right (selected stream only)
    float clk_w = 0.0f;
    if (show_bottom_line) {
        std::string right_hud = clock_str;
        if (live_img > 0 && !stream_stats.codec_name.empty()) {
            std::string dec_tag = stream_stats.decoder_name;
            if (stream_stats.zero_copy)
                dec_tag += "+ZC";
            const char *tier = "";
            if (switching_tier)
                tier = switching_to_sub ? "HD→SUB… · " : "SUB→HD… · ";
            else if (!r.stream_url.empty() && !r.substream_url.empty())
                tier = is_substream ? "SUB · " : "HD · ";
            char tech[96] = {};
            if (stream_stats.stalled || stream_stats.state == StreamState::Reconnecting) {
                std::snprintf(tech, sizeof(tech), "%s%s · STALLED  %s",
                              tier, stream_stats.codec_name.c_str(), clock_str.c_str());
            } else if (stream_stats.fps >= 1.0f) {
                std::snprintf(tech, sizeof(tech), "%s%s · %s · %.0ffps  %s",
                              tier, stream_stats.codec_name.c_str(),
                              dec_tag.c_str(), stream_stats.fps, clock_str.c_str());
            } else {
                std::snprintf(tech, sizeof(tech), "%s%s · %s  %s",
                              tier, stream_stats.codec_name.c_str(),
                              dec_tag.c_str(), clock_str.c_str());
            }
            right_hud = tech;
        }
        nvgFontFace(ctx, "mono");
        nvgFontSize(ctx, std::max(10.0f, note_fs));
        nvgTextAlign(ctx, NVG_ALIGN_RIGHT | NVG_ALIGN_BOTTOM);
        clk_w = nvgTextBounds(ctx, 0, 0, right_hud.c_str(), nullptr, nullptr);
        nvgFillColor(ctx, nvgRGBA(225, 232, 240, 215));
        nvgText(ctx, t.x + t.w - pad, t.y + t.h - pad, right_hud.c_str(), nullptr);
    }

    // Patient name: uses the full interior width of the frame (sits above the bottom
    // notes/stream-info row when selected, or cleanly at bottom-left when unselected).
    nvgFontFace(ctx, "sans-bold");
    nvgFontSize(ctx, name_fs);
    nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_BOTTOM);
    float name_y = t.y + t.h - pad - (show_bottom_line ? (note_fs + 3.0f) : 0.0f);
    std::string pname = r.patient_name.empty() ? "Unassigned Room" : r.patient_name;
    std::string drawn_name = truncate_text(ctx, pname, full_text_w);
    if (!selected) {
        // Subtle 1px text drop shadow for legibility without a vignette scrim
        nvgFillColor(ctx, nvgRGBA(0, 0, 0, 185));
        nvgText(ctx, t.x + pad, name_y + 1.0f, drawn_name.c_str(), nullptr);
    }
    nvgFillColor(ctx, nvgRGBA(255, 255, 255, 250));
    nvgText(ctx, t.x + pad, name_y, drawn_name.c_str(), nullptr);

    if (show_bottom_line && !r.notes.empty() && t.h >= 135.0f) {
        float note_max_w = std::max(0.0f, t.w - 2.0f * pad - clk_w - 12.0f);
        if (note_max_w > 24.0f) {
            // Collapse newlines to spaces for the single-line feed caption
            std::string flat = r.notes;
            for (char &ch : flat)
                if (ch == '\n' || ch == '\r') ch = ' ';
            nvgFontFace(ctx, "sans");
            nvgFontSize(ctx, note_fs);
            nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_BOTTOM);
            std::string drawn_note = truncate_text(ctx, flat, note_max_w);
            nvgFillColor(ctx, nvgRGBA(215, 224, 236, 205));
            nvgText(ctx, t.x + pad, t.y + t.h - pad, drawn_note.c_str(), nullptr);
        }
    }

    nvgRestore(ctx); // end tile scissor

    // ---- Card border (Alert > Selected > Hover > Default) ----
    nvgBeginPath(ctx);
    nvgRoundedRect(ctx, t.x + 0.5f, t.y + 0.5f, t.w - 1.0f, t.h - 1.0f, kTileRad);
    if (alert) {
        nvgStrokeWidth(ctx, 2.5f);
        nvgStrokeColor(ctx, nvgRGBAf(1.0f, 0.27f, 0.23f, 0.65f + 0.35f * pulse));
    } else if (selected) {
        Color ac = m_theme ? m_theme->m_accent_color : Color(10, 132, 255, 255);
        nvgStrokeWidth(ctx, 2.5f);
        nvgStrokeColor(ctx, ac);
    } else if (hovered) {
        nvgStrokeWidth(ctx, 1.5f);
        nvgStrokeColor(ctx, nvgRGBA(255, 255, 255, 110));
    } else {
        nvgStrokeWidth(ctx, 1.0f);
        nvgStrokeColor(ctx, m_theme ? m_theme->m_glass_border : nvgRGBA(255, 255, 255, 38));
    }
    nvgStroke(ctx);

    nvgRestore(ctx);
}

void FeedGridWidget::draw(NVGcontext *ctx) {
    ensure_placeholder_loaded(ctx);

    nvgSave(ctx);
    nvgTranslate(ctx, static_cast<float>(m_pos.x()), static_cast<float>(m_pos.y()));
    nvgIntersectScissor(ctx, 0.0f, 0.0f, static_cast<float>(m_size.x()), static_cast<float>(m_size.y()));

    // Video wall canvas backdrop (slightly recessed relative to the sidebar)
    bool dark = !m_theme || m_theme->mode() == ThemeMode::Dark;
    nvgBeginPath(ctx);
    nvgRect(ctx, 0.0f, 0.0f, static_cast<float>(m_size.x()), static_cast<float>(m_size.y()));
    nvgFillColor(ctx, dark ? nvgRGBA(16, 19, 24, 255) : nvgRGBA(228, 232, 238, 255));
    nvgFill(ctx);

    const double scroll_now = glfwGetTime();
    if (m_scroll_animating) {
        const float scroll_dt = m_scroll_last_t > 0.0
            ? std::clamp(static_cast<float>(scroll_now - m_scroll_last_t), 0.0f, 0.05f)
            : 0.0f;
        const float blend = 1.0f - std::exp(-16.0f * scroll_dt);
        m_scroll_y += (m_scroll_target_y - m_scroll_y) * blend;
        if (std::abs(m_scroll_target_y - m_scroll_y) < 0.35f) {
            m_scroll_y = m_scroll_target_y;
            m_scroll_animating = false;
        }
    }
    m_scroll_last_t = scroll_now;

    if (m_rooms.empty() && m_exiting_tiles.empty()) {
        m_scroll_animating = false;
        m_scroll_y = 0.0f;
        m_scroll_target_y = 0.0f;
        set_anim_registered(false);
        nvgFontFace(ctx, "icons");
        nvgFontSize(ctx, 36.0f);
        nvgTextAlign(ctx, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        Color muted = m_theme ? m_theme->m_text_muted : Color(150, 155, 165, 255);
        nvgFillColor(ctx, muted);
        nvgText(ctx, m_size.x() * 0.5f, m_size.y() * 0.46f, utf8(FA_VIDEO_SLASH).data(), nullptr);

        nvgFontFace(ctx, "sans-bold");
        nvgFontSize(ctx, 16.0f);
        nvgText(ctx, m_size.x() * 0.5f, m_size.y() * 0.46f + 36.0f,
                "No rooms match the current filter", nullptr);
        nvgRestore(ctx);
        return;
    }

    std::vector<TileRect> tiles;
    float content_h = 0.0f;
    compute_tiles(tiles, content_h);
    m_last_content_h = content_h;

    const double now = glfwGetTime();
    const float dt = (m_anim_last_t > 0.0)
                         ? std::clamp(static_cast<float>(now - m_anim_last_t), 0.0f, 0.05f)
                         : 0.0f;
    m_anim_last_t = now;

    // Snap geometry immediately during window resize / split drag so tiles don't lag cursor.
    const bool size_changed = (m_last_layout_size != m_size);
    const bool first_seed = (!m_anim_seeded && !tiles.empty());
    m_last_layout_size = m_size;
    if (first_seed)
        m_anim_seeded = true;

    const float view_h = static_cast<float>(m_size.y());
    const std::string clock_str = current_clock_string();
    const float pulse = 0.5f + 0.5f * static_cast<float>(std::sin(now * 4.5));
    const float lerp_k = 1.0f - std::exp(-kReflowRate * dt);
    bool any_animating = false;

    // 1. Draw exiting (deleted) tiles behind active tiles as they fade & shrink out
    for (auto it = m_exiting_tiles.begin(); it != m_exiting_tiles.end(); ) {
        float p = static_cast<float>((now - it->exit_t0) / kExitDurSec);
        if (p >= 1.0f) {
            it = m_exiting_tiles.erase(it);
            continue;
        }
        any_animating = true;
        float e = ease_in_out_cubic(p);
        float alpha = 1.0f - e;
        float scale = 1.0f - 0.12f * e;

        TileRect tr;
        tr.room_id = it->room.id;
        tr.room = &it->room;
        tr.x = it->x;
        tr.y = it->y - m_scroll_y;
        tr.w = it->w;
        tr.h = it->h;
        const float btn = 24.0f;
        tr.spot_x = tr.x + tr.w - 8.0f - btn;
        tr.spot_y = tr.y + 8.0f;
        tr.spot_w = btn;
        tr.spot_h = btn;
        tr.mute_x = tr.spot_x - 5.0f - btn;
        tr.mute_y = tr.y + 8.0f;
        tr.mute_w = btn;
        tr.mute_h = btn;

        if (tr.y + tr.h >= -16.0f && tr.y <= view_h + 16.0f)
            draw_tile(ctx, tr, clock_str, pulse, false, alpha, scale);
        ++it;
    }

    // 2. Step & draw active tiles (reflowing neighbors smoothly open/close space,
    //    newly added rooms fade & scale cleanly into their opened slot)
    for (const TileRect &target : tiles) {
        auto &st = m_tile_anims[target.room_id];
        if (target.room)
            st.snapshot = *target.room;

        const float target_cy = target.y + m_scroll_y; // content-space Y
        if (!st.positioned || first_seed || size_changed) {
            st.x = target.x;
            st.y = target_cy;
            st.w = target.w;
            st.h = target.h;
            st.positioned = true;
        } else {
            float dx = target.x - st.x;
            float dy = target_cy - st.y;
            float dw = target.w - st.w;
            float dh = target.h - st.h;
            if (std::abs(dx) < 0.5f && std::abs(dy) < 0.5f &&
                std::abs(dw) < 0.5f && std::abs(dh) < 0.5f) {
                st.x = target.x;
                st.y = target_cy;
                st.w = target.w;
                st.h = target.h;
            } else {
                st.x += dx * lerp_k;
                st.y += dy * lerp_k;
                st.w += dw * lerp_k;
                st.h += dh * lerp_k;
                any_animating = true;
            }
        }

        if (st.entering) {
            float elapsed = static_cast<float>(now - st.enter_t0);
            if (elapsed < kEnterDelaySec) {
                st.alpha = 0.0f;
                st.scale = 0.90f;
                any_animating = true;
            } else {
                float p = (elapsed - kEnterDelaySec) / kEnterDurSec;
                if (p >= 1.0f) {
                    st.alpha = 1.0f;
                    st.scale = 1.0f;
                    st.entering = false;
                } else {
                    float e = ease_out_cubic(p);
                    st.alpha = e;
                    st.scale = 0.90f + 0.10f * e;
                    any_animating = true;
                }
            }
        }

        TileRect drawn = target;
        drawn.x = st.x;
        drawn.y = st.y - m_scroll_y;
        drawn.w = st.w;
        drawn.h = st.h;
        const float btn = (m_grid_mode == GridMode::Spotlight) ? 26.0f : 24.0f;
        const float btn_pad = (m_grid_mode == GridMode::Spotlight) ? 10.0f : 8.0f;
        const float btn_gap = (m_grid_mode == GridMode::Spotlight) ? 6.0f : 5.0f;
        drawn.spot_x = drawn.x + drawn.w - btn_pad - btn;
        drawn.spot_y = drawn.y + btn_pad;
        drawn.spot_w = btn;
        drawn.spot_h = btn;
        drawn.mute_x = drawn.spot_x - btn_gap - btn;
        drawn.mute_y = drawn.y + btn_pad;
        drawn.mute_w = btn;
        drawn.mute_h = btn;

        if (drawn.y + drawn.h < -16.0f || drawn.y > view_h + 16.0f)
            continue;
        draw_tile(ctx, drawn, clock_str, pulse, drawn.room_id == m_hovered_id,
                  st.alpha, st.scale);
    }

    // Drive ~60 FPS while tiles or scrolling are moving; relax immediately when settled.
    set_anim_registered(any_animating || m_scroll_animating);

    // Overlay pill scrollbar when scrollable
    if (content_h > view_h + 1.0f) {
        float vis = view_h / content_h;
        float thumb_h = std::max(30.0f, view_h * vis);
        float max_s = content_h - view_h;
        float frac = max_s > 0.0f ? (m_scroll_y / max_s) : 0.0f;
        float ty = 4.0f + frac * (view_h - thumb_h - 8.0f);
        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, static_cast<float>(m_size.x()) - 9.0f, ty, 6.0f, thumb_h, 3.0f);
        nvgFillColor(ctx, m_theme ? m_theme->m_scrollbar_thumb : nvgRGBA(160, 160, 170, 150));
        nvgFill(ctx);
    }

    nvgRestore(ctx);
}

bool FeedGridWidget::mouse_motion_event(const Vector2i &p, const Vector2i &, int, int) {
    float lx = static_cast<float>(p.x() - m_pos.x());
    float ly = static_cast<float>(p.y() - m_pos.y());
    std::vector<TileRect> tiles;
    float content_h = 0.0f;
    compute_tiles(tiles, content_h);
    int new_hover = -1;
    bool over_btn = false;
    for (const TileRect &t : tiles) {
        if (hit_rect(lx, ly, t.x, t.y, t.w, t.h)) {
            new_hover = t.room_id;
            if (hit_rect(lx, ly, t.mute_x, t.mute_y, t.mute_w, t.mute_h) ||
                hit_rect(lx, ly, t.spot_x, t.spot_y, t.spot_w, t.spot_h))
                over_btn = true;
            break;
        }
    }
    set_cursor((new_hover >= 0 || over_btn) ? Cursor::Hand : Cursor::Arrow);
    if (new_hover != m_hovered_id) {
        m_hovered_id = new_hover;
        if (Screen *s = screen())
            s->redraw();
    }
    return new_hover >= 0;
}

bool FeedGridWidget::mouse_enter_event(const Vector2i &, bool enter) {
    if (!enter && m_hovered_id != -1) {
        m_hovered_id = -1;
        set_cursor(Cursor::Arrow);
        if (Screen *s = screen())
            s->redraw();
    }
    return false;
}

bool FeedGridWidget::mouse_button_event(const Vector2i &p, int button, bool down, int) {
    if (button != GLFW_MOUSE_BUTTON_1 || !down)
        return false;

    float lx = static_cast<float>(p.x() - m_pos.x());
    float ly = static_cast<float>(p.y() - m_pos.y());
    std::vector<TileRect> tiles;
    float content_h = 0.0f;
    compute_tiles(tiles, content_h);

    for (const TileRect &t : tiles) {
        if (!hit_rect(lx, ly, t.x, t.y, t.w, t.h))
            continue;

        // Quick mute button (handled directly so it doesn't double-toggle via on_select_room)
        if (hit_rect(lx, ly, t.mute_x, t.mute_y, t.mute_w, t.mute_h)) {
            if (on_toggle_mute)
                on_toggle_mute(t.room_id);
            return true;
        }

        // Quick spotlight / grid button
        if (hit_rect(lx, ly, t.spot_x, t.spot_y, t.spot_w, t.spot_h)) {
            bool entering = (m_grid_mode != GridMode::Spotlight);
            if (on_select_room)
                on_select_room(t.room_id);
            if (on_toggle_spotlight)
                on_toggle_spotlight(t.room_id, entering);
            return true;
        }

        double now = glfwGetTime();
        bool dbl = (t.room_id == m_last_click_room && m_last_click_time >= 0.0 &&
                    (now - m_last_click_time) < 0.35);
        m_last_click_time = now;
        m_last_click_room = t.room_id;

        if (on_select_room)
            on_select_room(t.room_id);

        if (dbl && on_toggle_spotlight) {
            bool entering = (m_grid_mode != GridMode::Spotlight);
            on_toggle_spotlight(t.room_id, entering);
        }
        return true;
    }
    return false;
}

bool FeedGridWidget::scroll_event(const Vector2i &, const Vector2f &rel) {
    float max_scroll = std::max(0.0f, m_last_content_h - static_cast<float>(m_size.y()));
    if (max_scroll <= 0.0f)
        return false;
    if (!m_scroll_animating)
        m_scroll_target_y = m_scroll_y;
    float next = std::clamp(m_scroll_target_y - rel.y() * 72.0f, 0.0f, max_scroll);
    if (next != m_scroll_target_y) {
        m_scroll_target_y = next;
        m_scroll_animating = true;
        set_anim_registered(true);
        if (Screen *s = screen())
            s->redraw();
        return true;
    }
    return false;
}

} // namespace safewatch
