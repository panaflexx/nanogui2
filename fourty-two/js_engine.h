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
#include <memory>
#include <string>

namespace ft {

enum class ConsoleLevel : uint8_t { Log, Info, Warn, Error };

struct JsEvalResult {
    bool        ok = false;
    std::string value;
    std::string error;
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
};

class JsEngine {
public:
    virtual ~JsEngine() = default;

    virtual void set_callbacks(JsHostCallbacks cb) = 0;

    /* Reset JS realm and bind it to `doc` (may be nullptr to clear). */
    virtual void reset(DomDocument *doc) = 0;

    /* Set/clear document.currentScript around inline/external script eval. */
    virtual void set_current_script(DomNode *script_node) = 0;

    /* Evaluate JS code in the current realm, then drain microtasks. */
    virtual JsEvalResult eval(const std::string &code,
                              const std::string &filename = "<script>",
                              bool as_module = false) = 0;

    /* Dispatch a DOM event at `target` (bubbles to document & window).
     * Returns true if event.preventDefault() was called. */
    virtual bool dispatch_event(DomNode *target, const std::string &type) = 0;

    /* Dispatch a KeyboardEvent at `target` (bubbles to document & window). */
    virtual bool dispatch_key_event(DomNode *target, const std::string &type,
                                    const std::string &key, bool shift = false,
                                    bool ctrl = false, bool meta = false, bool alt = false) = 0;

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
};

/* Factory for the default QuickJS-NG backend. */
std::unique_ptr<JsEngine> create_quickjs_engine();

} // namespace ft
