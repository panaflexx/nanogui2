/*
 * fourty-two/browser_tab.h — Single browser tab owning a DomDocument,
 * Stylesheet, QuickJS-NG JsEngine, PageView, history stack, and async loaders.
 */
#pragma once

#include "css.h"
#include "dom.h"
#include "js_engine.h"
#include "net.h"
#include "page_view.h"

#include <nanogui/zoomscrollpanel.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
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
    int  next_timer_ms() const;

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
    nanogui::Widget *create_iframe(nanogui::Widget *parent, const IframeSpec &spec);
    ImageInfo resolve_image(const std::string &abs_url);
    int decode_image_texture(const std::string &key, const std::string &bytes);
    void clear_textures();
    void handle_form_submit(const FormSubmission &sub);
    void add_console(ConsoleLevel lvl, const std::string &msg);
    void add_net_log(const std::string &kind, const std::string &url, const NetResponse &r);
    void schedule_timer_wakeup();

    NetClient                *m_net = nullptr;
    NVGcontext               *m_nvg = nullptr;
    nanogui::Widget          *m_root = nullptr;
    nanogui::ZoomScrollPanel *m_scroll = nullptr;
    PageView                 *m_view = nullptr;

    std::shared_ptr<std::atomic<bool>> m_alive;
    uint64_t m_gen = 0;
    int      m_frame_depth = 0;
    bool     m_dark = false;
    bool     m_loading = false;
    bool     m_render_dirty = false;
    bool     m_timer_wakeup_armed = false;

    std::string m_url;
    std::string m_title = "New Tab";
    std::string m_status;
    std::vector<std::string> m_history;
    int m_hist_idx = -1;

    DomDocument               m_doc;
    Stylesheet                m_sheet;
    std::vector<std::string>  m_external_css;
    std::unique_ptr<JsEngine> m_js;

    // Script execution queue (ordered)
    struct PendingScript {
        ScriptSpec  spec;
        bool        ready = false;
        bool        executed = false;
    };
    std::vector<PendingScript>    m_scripts;
    std::unordered_set<uint64_t>  m_ran_script_uids;
    std::unordered_map<std::string, std::string> m_module_cache;
    bool m_lifecycle_fired = false;

    // Nested <iframe> child frames (owned by this tab; cleared before each re-render)
    std::vector<std::unique_ptr<BrowserTab>> m_subframes;

    // Per-tab images
    std::unordered_map<std::string, int>         m_img_tex;
    std::unordered_map<std::string, std::string> m_img_bytes;
    std::unordered_set<std::string>              m_img_inflight;
    std::unordered_set<std::string>              m_img_failed;
    int m_pending_css = 0;
    int m_pending_js = 0;
    int m_pending_fetch = 0;
    int m_last_render_w = 0;

    std::vector<ConsoleEntry> m_console;
    std::vector<NetLogEntry>  m_net_log;
};

} // namespace ft
