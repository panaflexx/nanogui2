/*
 * fourty-two/js_engine.h — Engine-agnostic JavaScript runtime boundary.
 *
 * The browser tab, DOM, and UI talk only to JsEngine. QuickJS-NG lives
 * solely inside js_quickjs.cpp so a future engine swap stays isolated.
 */
#pragma once

#include "dom.h"
#include "net.h"

#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace ft {

enum class ConsoleLevel : uint8_t { Log, Info, Warn, Error };

struct JsEvalResult {
    bool        ok = false;
    std::string value;
    std::string error;
};

struct JsMediaState {
    bool        paused = true;
    bool        ended = false;
    bool        seeking = false;
    bool        muted = false;
    bool        loop = false;
    bool        has_error = false;
    double      current_time = 0.0;
    double      duration = std::numeric_limits<double>::quiet_NaN();
    double      volume = 1.0;
    double      playback_rate = 1.0;
    double      buffered_start = 0.0;
    double      buffered_end = 0.0;
    double      played_start = 0.0;
    double      played_end = 0.0;
    int         ready_state = 0;
    int         network_state = 0;
    int         video_width = 0;
    int         video_height = 0;
    std::string current_src;
};

struct JsHostCallbacks {
    std::function<void(ConsoleLevel, const std::string &)> on_console;
    std::function<void(const std::string &url)>            on_navigate;
    std::function<void()>                                  on_reload;
    std::function<void(uint64_t fetch_id, NetRequest req)> on_fetch;
    std::function<void(uint64_t fetch_id)>                 on_fetch_abort;
    std::function<bool(const std::string &url, std::string &code_out)> on_fetch_module;
    std::function<void()>                                  on_timer_armed;
    std::function<int()>                                   viewport_width;
    std::function<int()>                                   viewport_height;
    std::function<bool()>                                  is_dark_mode;
    std::function<std::vector<std::string>(bool multiple, const std::string &accept)> on_file_dialog;
    std::function<std::string(const std::string &url)>     on_get_cookies;
    std::function<void(const std::string &url, const std::string &raw_cookie)> on_set_cookie;
    std::function<bool(DomNode *node, const std::string &cmd, const std::string &arg, double num)> on_media_command;
    std::function<bool(DomNode *node, JsMediaState &out)>  on_media_query;
    std::function<std::string(const std::string &mime)>    on_media_can_play;
    std::function<void(DomNode *node)>                     on_focus_element;
    std::function<void(DomNode *form_node)>                on_submit_form;
};

struct JsPerfStats {
    int    inner_html_calls = 0;
    double inner_html_ms = 0.0;
    double inner_html_max_ms = 0.0;
    int    qs_calls = 0;
    double qs_ms = 0.0;
    double qs_max_ms = 0.0;
    double task_max_ms = 0.0;
    double timer_max_ms = 0.0;
    double raf_max_ms = 0.0;
    size_t node_wrappers = 0;
    int    bc_hits = 0;
    int    bc_misses = 0;
    double bc_read_ms = 0.0;
    double bc_compile_ms = 0.0;
};

class JsEngine {
public:
    virtual ~JsEngine() = default;

    virtual void set_callbacks(JsHostCallbacks cb) = 0;

    /* Reset JS realm and bind it to `doc` (may be nullptr to clear). */
    virtual void reset(DomDocument *doc) = 0;

    /* Register an HTML <script type="importmap"> JSON payload resolved against `base_url`. */
    virtual void add_import_map(const std::string &json, const std::string &base_url) {
        (void)json; (void)base_url;
    }

    /* Thread-safe resolution of an ES module specifier against the registered import map. */
    virtual std::string resolve_module_url(const std::string &base_url,
                                           const std::string &specifier) const {
        (void)base_url;
        return specifier;
    }

    /* Set/clear document.currentScript around inline/external script eval. */
    virtual void set_current_script(DomNode *script_node) = 0;

    /* Evaluate JS code in the current realm, then drain microtasks. */
    virtual JsEvalResult eval(const std::string &code,
                              const std::string &filename = "<script>",
                              bool as_module = false) = 0;

    /* Dispatch a DOM event at `target` (bubbles to document & window).
     * Returns true if event.preventDefault() was called. */
    virtual bool dispatch_event(DomNode *target, const std::string &type) = 0;

    /* Dispatch a KeyboardEvent at `target` (bubbles to document & window).
     * When target is nullptr, dispatches to activeElement or document.body. */
    virtual bool dispatch_key_event(DomNode *target, const std::string &type,
                                    const std::string &key, bool shift = false,
                                    bool ctrl = false, bool meta = false, bool alt = false) = 0;

    /* Dispatch a PointerEvent (pointer*) or MouseEvent (mouse*, click, etc.) at `target`.
     * Coordinates are viewport-relative (clientX/clientY). */
    virtual bool dispatch_pointer_event(DomNode *target, const std::string &type,
                                        float client_x, float client_y,
                                        int button = 0, int buttons = 0, int detail = 1,
                                        bool shift = false, bool ctrl = false,
                                        bool meta = false, bool alt = false) = 0;

    /* Notify active ResizeObservers after PageView updates element layout rects. */
    virtual void notify_resize_observers() = 0;

    /* Re-evaluate live matchMedia queries (firing 'change') and dispatch window 'resize'. */
    virtual void notify_viewport_changed() = 0;

    /* Sync a native widget focus/blur change into JS activeElement + focus/focusin/blur/focusout. */
    virtual void sync_focus(DomNode *target, bool focused) {
        (void)target; (void)focused;
    }

    /* Synchronize a contenteditable element (and CodeMirror 6 EditorView if present)
     * with user-typed text from the native TextBox widget. */
    virtual void sync_contenteditable(DomNode *target, const std::string &text) = 0;

    /* Fire a lifecycle event on document & window (e.g. DOMContentLoaded, load). */
    virtual void dispatch_lifecycle(const std::string &type) = 0;

    /* Drain pending microtasks / Promise jobs. */
    virtual void pump_microtasks() = 0;

    /* Fire any due setTimeout / setInterval / rAF callbacks.
     * Returns true if at least one timer fired. */
    virtual bool tick_timers() = 0;

    /* Milliseconds until next scheduled timer, or -1 if none. */
    virtual int next_timer_ms() const = 0;

    /* Deliver async fetch() response on the GUI thread (buffered or streaming). */
    virtual void deliver_fetch(uint64_t fetch_id, const NetResponse &resp) = 0;
    virtual void deliver_fetch_headers(uint64_t fetch_id, int status, const std::string &final_url,
                                       const std::vector<std::pair<std::string, std::string>> &headers) = 0;
    virtual void deliver_fetch_chunk(uint64_t fetch_id, const char *data, size_t len) = 0;
    virtual void deliver_fetch_end(uint64_t fetch_id, bool ok, const std::string &error) = 0;

    virtual void set_perf_enabled(bool) {}
    virtual JsPerfStats perf_stats() const { return {}; }
    virtual void reset_perf_stats() {}
};

/* Factory for the default QuickJS-NG backend. */
std::unique_ptr<JsEngine> create_quickjs_engine();

} // namespace ft
