/*
 * fourty-two/browser_tab.h — Single browser tab owning a DomDocument,
 * Stylesheet, QuickJS-NG JsEngine, PageView, history stack, and async loaders.
 */
#pragma once

#include "css.h"
#include "dom.h"
#include "js_engine.h"
#include "media_player.h"
#include "net.h"
#include "page_view.h"

#ifdef FT_HAVE_FFMPEG
#include "../safewatch/video_renderer.h"
#endif

#include <nanogui/zoomscrollpanel.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ft {

struct ConsoleEntry {
    ConsoleLevel level = ConsoleLevel::Log;
    std::string  text;
};

struct NetLogEntry {
    std::string kind; // "DOC", "CSS", "JS", "IMG", "FETCH"
    std::string url;
    int         status = 0;
    size_t      bytes = 0;
    double      ms = 0.0;
    bool        ok = false;
};

struct PerfCounters {
    bool   enabled = false;
    int    renders = 0;
    int    chunks = 0;
    int    ticks = 0;
    int    draws = 0;
    int    completions_finished = 0;
    double css_parse_ms = 0.0, css_parse_max_ms = 0.0;
    double page_render_ms = 0.0, page_render_max_ms = 0.0;
    double layout_ms = 0.0, layout_max_ms = 0.0;
    double js_chunk_ms = 0.0, js_chunk_max_ms = 0.0;
    double js_tick_ms = 0.0, js_tick_max_ms = 0.0;
    double draw_ms = 0.0, draw_max_ms = 0.0;
    double max_frame_gap_ms = 0.0;
    int    gaps_over_50 = 0;
    int    gaps_over_100 = 0;
    int    gaps_over_200 = 0;
    size_t peak_dom_nodes = 0;
    size_t peak_widgets = 0;
    int    total_style_calls = 0;
    int    total_style_cache_hits = 0;
    double render_clear_ms = 0.0;
    double render_style_ms = 0.0;
    double render_svg_ms = 0.0;
};

class BrowserTab {
public:
    BrowserTab(nanogui::Widget *tab_host, NetClient *net,
               NVGcontext *nvg, bool dark_mode, int frame_depth = 0);
    ~BrowserTab();

    BrowserTab(const BrowserTab &) = delete;
    BrowserTab &operator=(const BrowserTab &) = delete;

    // Navigation
    void navigate(const std::string &url, bool push_history = true);
    void load_html_string(const std::string &html, const std::string &base_url);
    void navigate_post(const std::string &url, const std::string &body,
                       const std::string &content_type);
    void reload();
    void stop();
    bool can_back() const { return m_hist_idx > 0; }
    bool can_forward() const { return m_hist_idx >= 0 && m_hist_idx + 1 < (int)m_history.size(); }
    void go_back();
    void go_forward();

    // State accessors
    nanogui::Widget          *root_widget() const { return m_root; }
    nanogui::ZoomScrollPanel *scroll_panel() const { return m_scroll; }
    PageView                 *page_view() const { return m_view; }
    const std::string        &url() const { return m_url; }
    const std::string        &title() const { return m_title; }
    const std::string        &status_text() const { return m_status; }
    bool                      loading() const { return m_loading; }
    bool                      has_pending_work() const;
    void                      set_foreground(bool foreground);

    // Theme & zoom
    void set_dark_mode(bool dark);
    void zoom_by(double factor);
    void reset_zoom();
    double zoom() const { return m_scroll ? m_scroll->zoom() : 1.0; }

    // JS Console & DevTools
    const std::vector<ConsoleEntry> &console_entries() const { return m_console; }
    const std::vector<NetLogEntry>  &net_log() const { return m_net_log; }
    void eval_console(const std::string &code);
    void clear_console();

    // Image saving (for context menu "Save Image As...")
    void save_image_to_file(const std::string &img_url, const std::string &dest_path);

    // Per-frame / timer pump (called on GUI thread)
    void tick();
    bool has_active_video() const;
#ifdef FT_HAVE_FFMPEG
    void set_video_renderer(safewatch::VideoTextureRenderer *r);
    bool upload_video_frames(safewatch::VideoTextureRenderer &renderer);
#endif
    bool consume_async_tick_flag() {
        bool v = m_ticked_in_async;
        m_ticked_in_async = false;
        return v;
    }
    int  next_timer_ms() const;
    bool has_floating_overlays() const { return m_view && m_view->has_floating_overlays(); }
    bool dispatch_key_event(const std::string &type, const std::string &key,
                            bool shift = false, bool ctrl = false,
                            bool meta = false, bool alt = false);
    bool click_selector(const std::string &css_selector);
    bool submit_chat_prompt(const std::string &prompt);
    bool has_selector(const std::string &css_selector) const;
    PerfCounters &perf() { return m_perf; }
    const PerfCounters &perf() const { return m_perf; }
    void set_perf_enabled(bool en);
    JsPerfStats js_perf_stats() const { return m_js ? m_js->perf_stats() : JsPerfStats{}; }
    const Stylesheet &stylesheet() const { return m_sheet; }

    // Callbacks to BrowserApp
    std::function<void()>                            on_state_changed;
    std::function<void(const std::string &url)>      on_hover_changed;
    std::function<void(const std::string &url)>      on_open_new_tab;
    std::function<void(const ContextHit &hit)>       on_context_menu;
    std::function<void(const ConsoleEntry &)>        on_console_added;
    std::function<void()>                            on_request_layout;

private:
    void start_request(NetRequest req, bool push_history);
    void on_document_loaded(uint64_t gen, NetResponse resp, bool push_history);
    void rebuild_stylesheet_and_render(bool reset_scroll);
    void load_external_stylesheets(uint64_t gen);
    void run_scripts(uint64_t gen);
    void run_dynamic_scripts(uint64_t gen);
    void finish_scripts_if_ready(uint64_t gen);
    void prefetch_module(uint64_t gen, const std::string &abs_url, int depth = 0);
    void clear_module_cache();
    void maybe_report_load_profile();
    nanogui::Widget *create_iframe(nanogui::Widget *parent, const IframeSpec &spec);
    ImageInfo resolve_image(const std::string &abs_url);
    VideoInfo resolve_video(DomNode *node);
    bool handle_media_command(DomNode *node, const std::string &cmd, const std::string &arg, double num);
    bool query_media_state(DomNode *node, JsMediaState &out);
    void pump_media_events();
    void clear_media_players();
    int decode_image_texture(const std::string &key, const std::string &bytes);
    void clear_textures();
    void handle_form_submit(const FormSubmission &sub);
    void add_console(ConsoleLevel lvl, const std::string &msg);
    void add_net_log(const std::string &kind, const std::string &url, const NetResponse &r);
    void abort_all_fetches();
    void request_deferred_render(bool immediate = false);
    void flush_render_if_dirty(bool force = false);
    void request_tick();
    bool defer_background_tick();
    void arm_wakeup_at(std::chrono::steady_clock::time_point target);
    void schedule_timer_wakeup();
    void stop_wakeup_thread();

    NetClient                *m_net = nullptr;
    NVGcontext               *m_nvg = nullptr;
    nanogui::Widget          *m_root = nullptr;
    nanogui::ZoomScrollPanel *m_scroll = nullptr;
    PageView                 *m_view = nullptr;

    std::shared_ptr<std::atomic<bool>> m_alive;
    std::atomic<uint64_t> m_gen{0};
    int      m_frame_depth = 0;
    bool     m_dark = false;
    bool     m_loading = false;
    bool     m_render_dirty = false;
    bool     m_force_next_render = false;
    bool     m_ticked_in_async = false;
    bool     m_ro_notify_armed = false;
    bool     m_in_modal_dialog = false;
    std::atomic<bool> m_tick_queued{false};
    std::atomic<bool> m_foreground{true};
    std::atomic<int64_t> m_background_tick_after_ms{0};
    std::atomic<int>  m_stream_coalesce_ms{33};
    std::chrono::steady_clock::time_point m_last_render_time{};
    double   m_last_render_dur_ms = 0.0;
    double   m_last_chunk_dur_ms = 0.0;

    // Stylesheet parse cache (avoids re-parsing Tailwind/external CSS on every DOM frame
    // and avoids re-parsing external CSS when only inline <style> changes)
    bool        m_sheet_valid = false;
    int         m_sheet_vw = 0;
    bool        m_sheet_dark = false;
    std::string m_sheet_inline_css;
    Stylesheet  m_ext_sheet_cache;
    bool        m_ext_sheet_valid = false;
    int         m_ext_sheet_vw = 0;
    bool        m_ext_sheet_dark = false;

    // Preemptible timer wakeup thread (lazy-started on first >0ms timer, joined in ~BrowserTab)
    std::mutex                            m_wakeup_mtx;
    std::condition_variable               m_wakeup_cv;
    std::thread                           m_wakeup_thread;
    bool                                  m_wakeup_stop = false;
    bool                                  m_wakeup_has_target = false;
    std::chrono::steady_clock::time_point m_wakeup_target{};

    struct StreamChunkBuf {
        std::mutex  mtx;
        std::string pending;
        uint64_t    gen = 0;
        uint64_t    fid = 0;
        bool        headers_delivered = false;
        bool        scheduled = false;
        std::chrono::steady_clock::time_point last_deliver{};
    };
    void drain_stream_chunks(bool allow_render = false);

    std::unordered_map<uint64_t, std::shared_ptr<std::atomic<bool>>> m_fetch_aborts;
    std::unordered_map<uint64_t, std::shared_ptr<StreamChunkBuf>>    m_stream_bufs;

    std::string m_url;
    std::string m_title = "New Tab";
    std::string m_status;
    std::vector<std::string> m_history;
    int m_hist_idx = -1;

    DomDocument                  m_doc;
    Stylesheet                   m_sheet;
    std::vector<std::string>     m_external_css;
    std::unordered_set<std::string> m_fetched_css_urls;
    std::unique_ptr<JsEngine>    m_js;

    // Script execution queue (ordered)
    struct PendingScript {
        ScriptSpec  spec;
        bool        ready = false;
        bool        executed = false;
    };
    std::vector<PendingScript>    m_scripts;
    std::unordered_set<uint64_t>  m_ran_script_uids;
    std::mutex                    m_mod_mtx;
    std::condition_variable       m_mod_cv;
    std::unordered_map<std::string, std::string> m_module_cache;
    std::unordered_set<std::string>              m_mod_inflight;
    std::unordered_set<std::string>              m_mod_failed;
    std::unordered_map<std::string, std::vector<std::function<void(bool, std::string)>>> m_mod_waiters;
    std::function<std::string(const std::string &, const std::string &)> m_mod_resolve_fn;
    bool m_lifecycle_fired = false;

    struct LoadProfile {
        std::chrono::steady_clock::time_point t_nav{};
        std::chrono::steady_clock::time_point t_start{};
        double doc_ms = 0.0;
        double css_parse_ms = 0.0;
        double mod_wait_ms = 0.0;
        double js_eval_ms = 0.0;
        double render_ms = 0.0;
        double layout_ms = 0.0;
        int    mod_fetches = 0;
        int    mod_cache_hits = 0;
        int    renders = 0;
        bool   active = false;
        bool   reported = false;
        double ms_since_nav() const {
            return t_nav.time_since_epoch().count() == 0 ? 0.0 :
                std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t_nav).count();
        }
    };
    LoadProfile m_load_prof;

    // Nested <iframe> child frames (owned by this tab; cleared before each re-render)
    std::vector<std::unique_ptr<BrowserTab>> m_subframes;

    // Per-tab images
    std::unordered_map<std::string, int>         m_img_tex;
    std::unordered_map<std::string, std::string> m_img_bytes;
    struct PendingImgNotify {
        std::string url;
        int         w = 0;
        int         h = 0;
        bool        ok = false;
    };
    std::vector<PendingImgNotify>                m_pending_img_notify;
    bool                                         m_img_notify_scheduled = false;
    void notify_img_loaded(const std::string &abs_url, int w, int h, bool ok);

    // Per-tab HTML5 <video>/<audio> players (keyed by DomNode::uid)
    struct VideoSlot {
        std::unique_ptr<MediaPlayer> player;
        std::weak_ptr<DomNode>       node_ref;
        uint64_t                     last_frame_gen = 0;
        bool                         had_frame = false;
#ifdef FT_HAVE_FFMPEG
        safewatch::VideoTextureSlot  tex_slot;
        safewatch::VideoFrame        ui_frame_buf;
#endif
    };
    std::unordered_map<uint64_t, VideoSlot> m_video_slots;
#ifdef FT_HAVE_FFMPEG
    safewatch::VideoTextureRenderer *m_video_renderer = nullptr;
#endif
    std::unordered_set<std::string>              m_img_inflight;
    std::unordered_set<std::string>              m_img_failed;
    int m_pending_css = 0;
    int m_pending_js = 0;
    int m_pending_fetch = 0;
    int m_last_render_w = 0;
    int m_last_render_h = 0;

    std::vector<ConsoleEntry> m_console;
    std::vector<NetLogEntry>  m_net_log;
    PerfCounters              m_perf;
};

} // namespace ft
