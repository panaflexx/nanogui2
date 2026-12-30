/*
 * safewatch/feed_grid.h -- Responsive multi-room video feed grid widget.
 */
#pragma once

#include "room.h"
#include "video_renderer.h"
#include "video_stream.h"

#include <nanogui/widget.h>

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace safewatch {

enum class GridMode {
    Auto = 0,
    Grid2x2,
    Grid3x2,
    Grid3x3,
    Spotlight
};

class FeedGridWidget : public nanogui::Widget {
public:
    explicit FeedGridWidget(nanogui::Widget *parent);
    ~FeedGridWidget() override;

    void set_rooms(const std::vector<const RoomInfo *> &rooms);
    /// Synchronize active RTSP streams with current room URLs and statuses.
    void sync_streams();
    /// Synchronize exclusive audio playback with room mute flags and SIP talkback.
    void sync_audio();
    /// Upload any newly decoded video frames on the GL thread (call from Screen::draw_contents).
    void upload_video_frames(NVGcontext *ctx);
    /// Stop all streams and release GPU resources while the GL context is current.
    void shutdown_streams();

    /// Count of currently streaming live RTSP feeds, HW-decoded, zero-copy, and configured.
    void live_stream_summary(int &streaming_count, int &hw_count,
                             int &zc_count, int &configured_count) const;

    void set_selected_room_id(int room_id);
    int selected_room_id() const { return m_selected_id; }

    void set_grid_mode(GridMode mode);
    GridMode grid_mode() const { return m_grid_mode; }

    void set_placeholder_path(const std::string &path) { m_placeholder_path = path; }

    /// Ensure the given room's tile is scrolled into view.
    void ensure_room_visible(int room_id);

    /// Fired when the user clicks a feed tile.
    std::function<void(int room_id)> on_select_room;
    /// Fired when the user double-clicks a tile or clicks its expand button.
    std::function<void(int room_id, bool spotlight)> on_toggle_spotlight;
    /// Fired when the user clicks the quick mute icon on a tile.
    std::function<void(int room_id)> on_toggle_mute;

    nanogui::Vector2i preferred_size(NVGcontext *ctx) const override;
    void draw(NVGcontext *ctx) override;
    bool mouse_button_event(const nanogui::Vector2i &p, int button, bool down,
                            int modifiers) override;
    bool mouse_motion_event(const nanogui::Vector2i &p, const nanogui::Vector2i &rel,
                            int button, int modifiers) override;
    bool mouse_enter_event(const nanogui::Vector2i &p, bool enter) override;
    bool scroll_event(const nanogui::Vector2i &p, const nanogui::Vector2f &rel) override;

private:
    struct RoomStreamEntry {
        std::unique_ptr<RtspStream> stream;          ///< Currently displayed live stream
        std::unique_ptr<RtspStream> pending_stream;  ///< Make-before-break alternate stream warming up
        VideoTextureSlot tex_slot;
        VideoFrame ui_frame_buf;
        uint64_t last_seen_gen = 0;
        uint64_t pending_last_gen = 0;
        double pending_started_at = 0.0;
        bool using_substream = false;
        bool pending_is_substream = false;
    };

    struct RetiringStream {
        std::shared_ptr<std::atomic<bool>> done;
        std::thread thread;
    };

    struct TileAnimState {
        // Current animated rect in content coordinates (before scroll_y)
        float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
        float alpha = 1.0f;
        float scale = 1.0f;
        bool positioned = false;
        bool entering = false;
        double enter_t0 = 0.0;
        RoomInfo snapshot; ///< Value copy kept so deleted rooms can fade out safely
    };

    struct ExitingTile {
        RoomInfo room;
        float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
        double exit_t0 = 0.0;
    };

    struct TileRect {
        int room_id = -1;
        const RoomInfo *room = nullptr;
        float x = 0, y = 0, w = 0, h = 0;
        // Quick action hit rects (in widget-local coords)
        float mute_x = 0, mute_y = 0, mute_w = 0, mute_h = 0;
        float spot_x = 0, spot_y = 0, spot_w = 0, spot_h = 0;
    };

    void ensure_placeholder_loaded(NVGcontext *ctx);
    void retire_stream(std::unique_ptr<RtspStream> s);
    void reap_retired_streams(bool wait_all);
    void compute_tiles(std::vector<TileRect> &out, float &content_h) const;
    void set_anim_registered(bool active);
    void draw_tile(NVGcontext *ctx, const TileRect &t, const std::string &clock_str,
                   float pulse, bool hovered, float alpha = 1.0f, float scale = 1.0f) const;
    void draw_procedural_room(NVGcontext *ctx, float x, float y, float w, float h,
                              int variant) const;
    static bool hit_rect(float px, float py, float x, float y, float w, float h);
    static std::string current_clock_string();

    std::vector<const RoomInfo *> m_rooms;
    int m_selected_id = -1;
    int m_hovered_id = -1;
    GridMode m_grid_mode = GridMode::Auto;
    GridMode m_prev_grid_mode = GridMode::Auto;

    float m_scroll_y = 0.0f;
    float m_scroll_target_y = 0.0f;
    float m_last_content_h = 0.0f;
    double m_scroll_last_t = -1.0;
    bool m_scroll_animating = false;

    double m_last_click_time = -1.0;
    int m_last_click_room = -1;

    std::string m_placeholder_path;
    int m_placeholder_img = 0;
    int m_placeholder_w = 0;
    int m_placeholder_h = 0;
    bool m_placeholder_tried = false;
    NVGcontext *m_img_ctx = nullptr;

    VideoTextureRenderer m_video_renderer;
    std::unordered_map<int, RoomStreamEntry> m_streams;
    std::vector<RetiringStream> m_retiring;

    // Smooth tile add/delete/reflow animation state
    std::unordered_map<int, TileAnimState> m_tile_anims;
    std::vector<ExitingTile> m_exiting_tiles;
    nanogui::Vector2i m_last_layout_size{0, 0};
    double m_anim_last_t = -1.0;
    bool m_anim_seeded = false;
    bool m_anim_registered = false;
};

} // namespace safewatch
