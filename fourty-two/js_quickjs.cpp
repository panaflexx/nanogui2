/*
 * fourty-two/js_quickjs.cpp — QuickJS-NG implementation of JsEngine with
 * mutable DOM bindings, CSS style Proxy, events, timers, localStorage,
 * and Promise-based fetch().
 */
#include "js_engine.h"
#include "css.h"
#include "url.h"

#include <quickjs.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <unordered_map>
#include <vector>

namespace ft {

namespace {

using Clock = std::chrono::steady_clock;

static std::string guess_mime_type(const std::string &filename) {
    size_t dot = filename.rfind('.');
    if (dot == std::string::npos || dot + 1 >= filename.size())
        return "application/octet-stream";
    std::string ext = filename.substr(dot + 1);
    for (char &c : ext) c = (char)std::tolower((unsigned char)c);
    if (ext == "txt" || ext == "log" || ext == "c" || ext == "h" || ext == "cc" ||
        ext == "cpp" || ext == "hpp" || ext == "rs" || ext == "go" || ext == "java" ||
        ext == "sh" || ext == "bash" || ext == "zsh" || ext == "py" || ext == "rb" ||
        ext == "yaml" || ext == "yml" || ext == "toml" || ext == "ini" || ext == "cfg" ||
        ext == "sql" || ext == "cmake")
        return "text/plain";
    if (ext == "md" || ext == "markdown") return "text/markdown";
    if (ext == "json") return "application/json";
    if (ext == "js" || ext == "mjs" || ext == "cjs") return "text/javascript";
    if (ext == "ts" || ext == "tsx") return "text/typescript";
    if (ext == "html" || ext == "htm") return "text/html";
    if (ext == "css") return "text/css";
    if (ext == "csv") return "text/csv";
    if (ext == "xml") return "application/xml";
    if (ext == "png") return "image/png";
    if (ext == "jpg" || ext == "jpeg") return "image/jpeg";
    if (ext == "gif") return "image/gif";
    if (ext == "webp") return "image/webp";
    if (ext == "svg") return "image/svg+xml";
    if (ext == "pdf") return "application/pdf";
    if (ext == "mp3") return "audio/mpeg";
    if (ext == "wav") return "audio/wav";
    if (ext == "ogg") return "audio/ogg";
    if (ext == "mp4") return "video/mp4";
    if (ext == "webm") return "video/webm";
    return "application/octet-stream";
}

struct NodeBox {
    DomNode::Ptr node;
};

struct ListenerEntry {
    uint64_t    id = 0;
    std::string type;
    JSValue     func = JS_UNDEFINED;
    bool        capture = false;
    bool        once = false;
    bool        passive = false;
};

struct TaskEntry {
    uint64_t seq = 0;
    JSValue  func = JS_UNDEFINED;
};

struct TimerEntry {
    uint64_t             id = 0;
    uint64_t             seq = 0;
    JSValue              func = JS_UNDEFINED;
    std::vector<JSValue> args;
    Clock::time_point    fire_at;
    int                  interval_ms = 0; // 0 = one-shot
    bool                 cancelled = false;
};

struct RafEntry {
    uint64_t          id = 0;
    JSValue           func = JS_UNDEFINED;
    Clock::time_point fire_at;
    bool              cancelled = false;
};

struct PendingFetch {
    JSValue resolve = JS_UNDEFINED;
    JSValue reject  = JS_UNDEFINED;
    JSValue push_fn = JS_UNDEFINED;
    JSValue end_fn  = JS_UNDEFINED;
    bool    headers_sent = false;
};

class QuickJsEngine final : public JsEngine {
public:
    QuickJsEngine() = default;
    ~QuickJsEngine() override { teardown(); }

    void set_callbacks(JsHostCallbacks cb) override { m_cb = std::move(cb); }

    void reset(DomDocument *doc) override {
        teardown();
        m_doc = doc;
        if (!m_doc) return;

        m_rt = JS_NewRuntime();
        if (!m_rt) return;
        JS_SetMemoryLimit(m_rt, 128u * 1024u * 1024u);
        JS_SetMaxStackSize(m_rt, 2u * 1024u * 1024u);
        JS_SetInterruptHandler(m_rt, &QuickJsEngine::interrupt_cb, this);
        JS_SetModuleLoaderFunc(m_rt, &QuickJsEngine::module_normalize,
                               &QuickJsEngine::module_loader, this);
        JS_SetHostPromiseRejectionTracker(m_rt, &QuickJsEngine::promise_rejection_cb, this);

        m_ctx = JS_NewContext(m_rt);
        if (!m_ctx) {
            JS_FreeRuntime(m_rt);
            m_rt = nullptr;
            return;
        }
        JS_SetContextOpaque(m_ctx, this);

        register_classes();
        install_globals();
    }

    void set_current_script(DomNode *script_node) override {
        m_current_script = script_node;
    }

    JsEvalResult eval(const std::string &code,
                      const std::string &filename,
                      bool as_module) override {
        JsEvalResult res;
        if (!m_ctx) {
            res.error = "No JS context";
            return res;
        }
        JSValue val = JS_UNDEFINED;
        {
            ExecScope scope(this, 3000);
            int flags = as_module ? JS_EVAL_TYPE_MODULE : JS_EVAL_TYPE_GLOBAL;
            if (as_module) {
                val = JS_Eval(m_ctx, code.c_str(), code.size(), filename.c_str(),
                              flags | JS_EVAL_FLAG_COMPILE_ONLY);
                if (!JS_IsException(val)) {
                    JSModuleDef *m = (JSModuleDef *)JS_VALUE_GET_PTR(val);
                    JSValue meta = JS_GetImportMeta(m_ctx, m);
                    if (!JS_IsException(meta)) {
                        JS_DefinePropertyValueStr(m_ctx, meta, "url",
                                                  JS_NewString(m_ctx, filename.c_str()), JS_PROP_C_W_E);
                        JS_FreeValue(m_ctx, meta);
                        val = JS_EvalFunction(m_ctx, val);
                    } else {
                        JS_FreeValue(m_ctx, val);
                        val = JS_EXCEPTION;
                    }
                }
            } else {
                val = JS_Eval(m_ctx, code.c_str(), code.size(), filename.c_str(), flags);
            }
        }

        if (JS_IsException(val)) {
            res.ok = false;
            res.error = format_exception();
            emit_console(ConsoleLevel::Error, res.error);
            JS_FreeValue(m_ctx, val);
            perform_microtask_checkpoint();
            return res;
        }
        res.ok = true;
        if (!JS_IsUndefined(val)) {
            const char *s = JS_ToCString(m_ctx, val);
            if (s) { res.value = s; JS_FreeCString(m_ctx, s); }
        }
        JS_FreeValue(m_ctx, val);
        perform_microtask_checkpoint();
        return res;
    }

    bool dispatch_event(DomNode *target, const std::string &type) override {
        if (!m_ctx || !m_doc || !target) return false;
        JSValue ev = create_dom_event(type, /*bubbles=*/true, /*cancelable=*/true);
        bool prevented = dispatch_event_impl(target, target->uid, wrap_raw(target), ev, /*is_trusted=*/true);
        JS_FreeValue(m_ctx, ev);
        return prevented;
    }

    bool dispatch_key_event(DomNode *target, const std::string &type,
                            const std::string &key, bool shift,
                            bool ctrl, bool meta, bool alt) override {
        if (!m_ctx || !m_doc) return false;
        DomNode *t = target;
        if (!t) {
            if (auto act = m_active_element.lock()) {
                if (m_doc->root() && m_doc->root()->contains_node(act.get()))
                    t = act.get();
            }
            if (!t) t = m_doc->body();
        }
        JSValue ev = create_keyboard_event(type, key, shift, ctrl, meta, alt);
        bool prevented = false;
        if (t) {
            prevented = dispatch_event_impl(t, t->uid, wrap_raw(t), ev, /*is_trusted=*/true);
        } else {
            JSValue doc_obj = get_global_prop("document");
            prevented = dispatch_event_impl(nullptr, kDocTargetId, doc_obj, ev, /*is_trusted=*/true);
        }
        JS_FreeValue(m_ctx, ev);
        return prevented;
    }

    bool dispatch_pointer_event(DomNode *target, const std::string &type,
                                float client_x, float client_y,
                                int button, int buttons, int detail,
                                bool shift, bool ctrl, bool meta, bool alt) override {
        if (!m_ctx || !m_doc) return false;
        DomNode *t = target ? target : m_doc->body();
        bool non_bubbling = (type == "mouseenter" || type == "mouseleave" ||
                             type == "pointerenter" || type == "pointerleave");
        if (non_bubbling && t && !m_has_enter_capture && !has_direct_listener(t, type))
            return false;
        JSValue ev = create_pointer_event(type, client_x, client_y, button, buttons, detail,
                                          shift, ctrl, meta, alt);
        bool prevented = false;
        if (t) {
            prevented = dispatch_event_impl(t, t->uid, wrap_raw(t), ev, /*is_trusted=*/true);
        } else {
            JSValue doc_obj = get_global_prop("document");
            prevented = dispatch_event_impl(nullptr, kDocTargetId, doc_obj, ev, /*is_trusted=*/true);
        }
        JS_FreeValue(m_ctx, ev);
        return prevented;
    }

    void notify_resize_observers() override {
        if (!m_ctx || JS_IsUndefined(m_check_ro_fn)) return;
        {
            ExecScope scope(this, 1000);
            JSValue r = JS_Call(m_ctx, m_check_ro_fn, JS_UNDEFINED, 0, nullptr);
            if (JS_IsException(r)) emit_console(ConsoleLevel::Error, format_exception());
            JS_FreeValue(m_ctx, r);
        }
        perform_microtask_checkpoint();
    }

    void notify_viewport_changed() override {
        if (!m_ctx || JS_IsUndefined(m_viewport_change_fn)) return;
        {
            ExecScope scope(this, 1000);
            JSValue r = JS_Call(m_ctx, m_viewport_change_fn, JS_UNDEFINED, 0, nullptr);
            if (JS_IsException(r)) emit_console(ConsoleLevel::Error, format_exception());
            JS_FreeValue(m_ctx, r);
        }
        perform_microtask_checkpoint();
    }

    void sync_contenteditable(DomNode *target, const std::string &text) override {
        if (!m_ctx || !m_doc || !target) return;
        JSValue el = wrap_raw(target);
        if (JS_IsNull(el) || JS_IsUndefined(el)) {
            JS_FreeValue(m_ctx, el);
            return;
        }
        JSValue txt = JS_NewStringLen(m_ctx, text.data(), text.size());
        {
            ExecScope scope(this, 2000);
            if (!JS_IsUndefined(m_sync_ce_fn)) {
                JSValue args[2] = { el, txt };
                JSValue ret = JS_Call(m_ctx, m_sync_ce_fn, JS_UNDEFINED, 2, args);
                if (JS_IsException(ret)) emit_console(ConsoleLevel::Error, format_exception());
                JS_FreeValue(m_ctx, ret);
            }
        }
        JS_FreeValue(m_ctx, txt);
        JS_FreeValue(m_ctx, el);
        target->form_value = text;
        target->form_value_dirty = true;
        perform_microtask_checkpoint();
    }

    void dispatch_lifecycle(const std::string &type) override {
        if (!m_ctx || !m_doc) return;
        JSValue doc_obj = get_global_prop("document");
        if (type == "DOMContentLoaded") {
            JS_SetPropertyStr(m_ctx, doc_obj, "readyState", JS_NewString(m_ctx, "interactive"));
            JSValue rsc = create_dom_event("readystatechange", false, false);
            dispatch_event_impl(nullptr, kDocTargetId, JS_DupValue(m_ctx, doc_obj), rsc, /*is_trusted=*/true);
            JS_FreeValue(m_ctx, rsc);
        } else if (type == "load") {
            JS_SetPropertyStr(m_ctx, doc_obj, "readyState", JS_NewString(m_ctx, "complete"));
            JSValue rsc = create_dom_event("readystatechange", false, false);
            dispatch_event_impl(nullptr, kDocTargetId, JS_DupValue(m_ctx, doc_obj), rsc, /*is_trusted=*/true);
            JS_FreeValue(m_ctx, rsc);
        }
        bool bubbles = (type == "DOMContentLoaded");
        JSValue ev = create_dom_event(type, bubbles, /*cancelable=*/false);
        dispatch_event_impl(nullptr, kDocTargetId, doc_obj, ev, /*is_trusted=*/true);
        if (!bubbles) {
            JSValue win_obj = JS_GetGlobalObject(m_ctx);
            dispatch_event_impl(nullptr, kWinTargetId, win_obj, ev, /*is_trusted=*/true);
        }
        JS_FreeValue(m_ctx, ev);
    }

    void pump_microtasks() override {
        perform_microtask_checkpoint();
    }

    bool tick_timers() override {
        if (!m_ctx) return false;
        if (m_tasks.empty() && m_timers.empty() && m_rafs.empty()) return false;

        auto start = Clock::now();
        bool any = false;
        int turns = 0;
        constexpr int kMaxTurnsPerTick = 64;
        constexpr auto kMaxSlice = std::chrono::milliseconds(12);

        while (turns < kMaxTurnsPerTick) {
            if (turns > 0 && (Clock::now() - start) >= kMaxSlice)
                break;

            auto now = Clock::now();

            int best_timer_idx = -1;
            for (int i = 0; i < (int)m_timers.size(); ++i) {
                const auto &t = m_timers[(size_t)i];
                if (t.cancelled || t.fire_at > now) continue;
                if (best_timer_idx < 0 ||
                    t.fire_at < m_timers[(size_t)best_timer_idx].fire_at ||
                    (t.fire_at == m_timers[(size_t)best_timer_idx].fire_at &&
                     t.seq < m_timers[(size_t)best_timer_idx].seq)) {
                    best_timer_idx = i;
                }
            }

            bool has_task = !m_tasks.empty();
            bool has_timer = (best_timer_idx >= 0);
            if (!has_task && !has_timer)
                break;

            bool run_task = has_task && (!has_timer || m_tasks.front().seq <= m_timers[(size_t)best_timer_idx].seq);

            if (run_task) {
                TaskEntry te = m_tasks.front();
                m_tasks.pop_front();
                any = true;
                ++turns;
                auto tt0 = m_perf_enabled ? Clock::now() : Clock::time_point{};
                {
                    ExecScope scope(this, 2000);
                    JSValue ret = JS_Call(m_ctx, te.func, JS_UNDEFINED, 0, nullptr);
                    if (JS_IsException(ret))
                        emit_console(ConsoleLevel::Error, format_exception());
                    JS_FreeValue(m_ctx, ret);
                    JS_FreeValue(m_ctx, te.func);
                }
                perform_microtask_checkpoint();
                if (m_perf_enabled) {
                    double ms = std::chrono::duration<double, std::milli>(Clock::now() - tt0).count();
                    if (ms > m_perf_stats.task_max_ms) m_perf_stats.task_max_ms = ms;
                }
            } else {
                TimerEntry &t = m_timers[(size_t)best_timer_idx];
                JSValue fn = JS_DupValue(m_ctx, t.func);
                std::vector<JSValue> call_args;
                call_args.reserve(t.args.size());
                for (const auto &a : t.args)
                    call_args.push_back(JS_DupValue(m_ctx, a));

                if (t.interval_ms > 0) {
                    t.fire_at = now + std::chrono::milliseconds(t.interval_ms);
                    t.seq = ++m_next_seq;
                } else {
                    t.cancelled = true;
                }

                any = true;
                ++turns;
                auto tt0 = m_perf_enabled ? Clock::now() : Clock::time_point{};
                {
                    ExecScope scope(this, 2000);
                    JSValue ret = JS_Call(m_ctx, fn, JS_UNDEFINED,
                                          (int)call_args.size(),
                                          call_args.empty() ? nullptr : call_args.data());
                    if (JS_IsException(ret))
                        emit_console(ConsoleLevel::Error, format_exception());
                    JS_FreeValue(m_ctx, ret);
                    JS_FreeValue(m_ctx, fn);
                    for (auto &a : call_args) JS_FreeValue(m_ctx, a);
                }
                perform_microtask_checkpoint();
                if (m_perf_enabled) {
                    double ms = std::chrono::duration<double, std::milli>(Clock::now() - tt0).count();
                    if (ms > m_perf_stats.timer_max_ms) m_perf_stats.timer_max_ms = ms;
                }
            }
        }

        // Garbage-collect cancelled timers
        for (auto it = m_timers.begin(); it != m_timers.end(); ) {
            if (it->cancelled) {
                JS_FreeValue(m_ctx, it->func);
                for (auto &a : it->args) JS_FreeValue(m_ctx, a);
                it = m_timers.erase(it);
            } else {
                ++it;
            }
        }

        // Run one frame batch of due requestAnimationFrame callbacks
        if (!m_rafs.empty()) {
            auto now = Clock::now();
            std::vector<uint64_t> due_rafs;
            for (const auto &r : m_rafs) {
                if (!r.cancelled && r.fire_at <= now)
                    due_rafs.push_back(r.id);
            }
            if (!due_rafs.empty()) {
                double ts = perf_now_ms();
                for (uint64_t id : due_rafs) {
                    auto it = std::find_if(m_rafs.begin(), m_rafs.end(),
                                           [id](const RafEntry &r) { return r.id == id; });
                    if (it == m_rafs.end() || it->cancelled) continue;
                    JSValue fn = JS_DupValue(m_ctx, it->func);
                    it->cancelled = true;
                    any = true;
                    auto rf0 = m_perf_enabled ? Clock::now() : Clock::time_point{};
                    {
                        ExecScope scope(this, 2000);
                        JSValue arg = JS_NewFloat64(m_ctx, ts);
                        JSValue ret = JS_Call(m_ctx, fn, JS_UNDEFINED, 1, &arg);
                        if (JS_IsException(ret))
                            emit_console(ConsoleLevel::Error, format_exception());
                        JS_FreeValue(m_ctx, ret);
                        JS_FreeValue(m_ctx, arg);
                        JS_FreeValue(m_ctx, fn);
                    }
                    perform_microtask_checkpoint();
                    if (m_perf_enabled) {
                        double ms = std::chrono::duration<double, std::milli>(Clock::now() - rf0).count();
                        if (ms > m_perf_stats.raf_max_ms) m_perf_stats.raf_max_ms = ms;
                    }
                }
                for (auto it = m_rafs.begin(); it != m_rafs.end(); ) {
                    if (it->cancelled) {
                        JS_FreeValue(m_ctx, it->func);
                        it = m_rafs.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
        }

        return any;
    }

    int next_timer_ms() const override {
        if (!m_tasks.empty()) return 0;
        if (m_timers.empty() && m_rafs.empty()) return -1;
        auto now = Clock::now();
        int best = -1;
        for (const auto &t : m_timers) {
            if (t.cancelled) continue;
            auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(t.fire_at - now).count();
            int ms = diff <= 0 ? 0 : (int)std::min<long long>(diff, 60000);
            if (best < 0 || ms < best) best = ms;
        }
        for (const auto &r : m_rafs) {
            if (r.cancelled) continue;
            auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(r.fire_at - now).count();
            int ms = diff <= 0 ? 0 : (int)std::min<long long>(diff, 60000);
            if (best < 0 || ms < best) best = ms;
        }
        return best;
    }

    void deliver_fetch(uint64_t fetch_id, const NetResponse &resp) override {
        if (!m_ctx) return;
        if (!resp.ok) {
            deliver_fetch_end(fetch_id, false, resp.error.empty() ? "Network error" : resp.error);
            return;
        }
        deliver_fetch_headers(fetch_id, resp.status, resp.final_url, resp.headers);
        if (!resp.body.empty())
            deliver_fetch_chunk(fetch_id, resp.body.data(), resp.body.size());
        deliver_fetch_end(fetch_id, true, "");
    }

    void deliver_fetch_headers(uint64_t fetch_id, int status, const std::string &final_url,
                               const std::vector<std::pair<std::string, std::string>> &headers) override {
        if (!m_ctx) return;
        auto it = m_fetches.find(fetch_id);
        if (it == m_fetches.end() || it->second.headers_sent) return;
        it->second.headers_sent = true;

        int code = status > 0 ? status : 200;
        const char *st_text = "";
        switch (code) {
            case 200: st_text = "OK"; break;
            case 201: st_text = "Created"; break;
            case 204: st_text = "No Content"; break;
            case 400: st_text = "Bad Request"; break;
            case 401: st_text = "Unauthorized"; break;
            case 403: st_text = "Forbidden"; break;
            case 404: st_text = "Not Found"; break;
            case 410: st_text = "Gone"; break;
            case 500: st_text = "Internal Server Error"; break;
            default: break;
        }

        JSValue meta = JS_NewObject(m_ctx);
        JS_SetPropertyStr(m_ctx, meta, "status", JS_NewInt32(m_ctx, code));
        JS_SetPropertyStr(m_ctx, meta, "statusText", JS_NewString(m_ctx, st_text));
        JS_SetPropertyStr(m_ctx, meta, "url", JS_NewString(m_ctx, final_url.c_str()));
        JSValue hdrs = JS_NewArray(m_ctx);
        for (uint32_t i = 0; i < (uint32_t)headers.size(); ++i) {
            JSValue pair = JS_NewArray(m_ctx);
            JS_SetPropertyUint32(m_ctx, pair, 0, JS_NewString(m_ctx, headers[i].first.c_str()));
            JS_SetPropertyUint32(m_ctx, pair, 1, JS_NewString(m_ctx, headers[i].second.c_str()));
            JS_SetPropertyUint32(m_ctx, hdrs, i, pair);
        }
        JS_SetPropertyStr(m_ctx, meta, "headers", hdrs);

        JSValue resolve_fn = JS_DupValue(m_ctx, it->second.resolve);
        {
            ExecScope scope(this, 2000);
            JSValue args[2] = { meta, JS_NewInt64(m_ctx, (int64_t)fetch_id) };
            JSValue bundle = JS_Call(m_ctx, m_make_stream_resp_fn, JS_UNDEFINED, 2, args);
            JS_FreeValue(m_ctx, args[1]);
            JS_FreeValue(m_ctx, meta);

            if (!JS_IsException(bundle)) {
                JSValue res_obj = JS_GetPropertyStr(m_ctx, bundle, "res");
                auto it2 = m_fetches.find(fetch_id);
                if (it2 != m_fetches.end()) {
                    it2->second.push_fn = JS_GetPropertyStr(m_ctx, bundle, "push");
                    it2->second.end_fn  = JS_GetPropertyStr(m_ctx, bundle, "end");
                }
                JSValue ret = JS_Call(m_ctx, resolve_fn, JS_UNDEFINED, 1, &res_obj);
                if (JS_IsException(ret)) emit_console(ConsoleLevel::Error, format_exception());
                JS_FreeValue(m_ctx, ret);
                JS_FreeValue(m_ctx, res_obj);
            } else {
                emit_console(ConsoleLevel::Error, format_exception());
            }
            JS_FreeValue(m_ctx, bundle);
        }
        JS_FreeValue(m_ctx, resolve_fn);
        perform_microtask_checkpoint();
    }

    void deliver_fetch_chunk(uint64_t fetch_id, const char *data, size_t len) override {
        if (!m_ctx || !data || len == 0) return;
        auto it = m_fetches.find(fetch_id);
        if (it == m_fetches.end() || JS_IsUndefined(it->second.push_fn)) return;
        JSValue push_fn = JS_DupValue(m_ctx, it->second.push_fn);
        JSValue u8 = JS_NewUint8ArrayCopy(m_ctx, reinterpret_cast<const uint8_t *>(data), len);
        if (!JS_IsException(u8)) {
            ExecScope scope(this, 2000);
            JSValue ret = JS_Call(m_ctx, push_fn, JS_UNDEFINED, 1, &u8);
            if (JS_IsException(ret)) emit_console(ConsoleLevel::Error, format_exception());
            JS_FreeValue(m_ctx, ret);
        }
        JS_FreeValue(m_ctx, u8);
        JS_FreeValue(m_ctx, push_fn);
        perform_microtask_checkpoint();
    }

    void deliver_fetch_end(uint64_t fetch_id, bool ok, const std::string &error) override {
        if (!m_ctx) return;
        auto it = m_fetches.find(fetch_id);
        if (it == m_fetches.end()) return;
        PendingFetch pf = it->second;
        m_fetches.erase(it);

        {
            ExecScope scope(this, 2000);
            if (!pf.headers_sent) {
                JSValue err_arg = JS_NewString(m_ctx, error.empty() ? "Network error" : error.c_str());
                JSValue err_obj = JS_Call(m_ctx, m_make_fetch_err_fn, JS_UNDEFINED, 1, &err_arg);
                JS_FreeValue(m_ctx, err_arg);
                if (!JS_IsException(err_obj)) {
                    JSValue ret = JS_Call(m_ctx, pf.reject, JS_UNDEFINED, 1, &err_obj);
                    if (JS_IsException(ret)) emit_console(ConsoleLevel::Error, format_exception());
                    JS_FreeValue(m_ctx, ret);
                }
                JS_FreeValue(m_ctx, err_obj);
            } else if (!JS_IsUndefined(pf.end_fn)) {
                JSValue args[2] = { JS_NewBool(m_ctx, ok), JS_NewString(m_ctx, error.c_str()) };
                JSValue ret = JS_Call(m_ctx, pf.end_fn, JS_UNDEFINED, 2, args);
                if (JS_IsException(ret)) emit_console(ConsoleLevel::Error, format_exception());
                JS_FreeValue(m_ctx, ret);
                JS_FreeValue(m_ctx, args[0]);
                JS_FreeValue(m_ctx, args[1]);
            }
        }

        JS_FreeValue(m_ctx, pf.resolve);
        JS_FreeValue(m_ctx, pf.reject);
        JS_FreeValue(m_ctx, pf.push_fn);
        JS_FreeValue(m_ctx, pf.end_fn);
        perform_microtask_checkpoint();
    }

    void set_perf_enabled(bool en) override { m_perf_enabled = en; }
    JsPerfStats perf_stats() const override {
        JsPerfStats out = m_perf_stats;
        out.node_wrappers = m_node_wrappers.size();
        return out;
    }
    void reset_perf_stats() override { m_perf_stats = JsPerfStats{}; }

private:
    static constexpr uint64_t kDocTargetId = 0;
    static constexpr uint64_t kWinTargetId = ~0ULL;

    static QuickJsEngine *from_ctx(JSContext *ctx) {
        return static_cast<QuickJsEngine *>(JS_GetContextOpaque(ctx));
    }

    static char *module_normalize(JSContext *ctx, const char *base_name,
                                  const char *module_name, void *opaque) {
        auto *self = static_cast<QuickJsEngine *>(opaque);
        std::string base = (base_name && base_name[0]) ? base_name : "";
        if (base.empty() || base[0] == '<')
            base = self->m_doc ? self->m_doc->base_url() : "";
        std::string resolved = resolve_url(base, module_name ? module_name : "");
        char *out = (char *)js_malloc(ctx, resolved.size() + 1);
        if (out) std::memcpy(out, resolved.c_str(), resolved.size() + 1);
        return out;
    }

    static JSModuleDef *module_loader(JSContext *ctx, const char *module_name, void *opaque) {
        auto *self = static_cast<QuickJsEngine *>(opaque);
        if (!self->m_cb.on_fetch_module || !module_name) {
            JS_ThrowReferenceError(ctx, "Module loader unavailable for '%s'", module_name ? module_name : "");
            return nullptr;
        }
        std::string code;
        // Pause script deadline while fetching module over network
        bool was_armed = self->m_deadline_armed;
        self->m_deadline_armed = false;
        bool ok = self->m_cb.on_fetch_module(module_name, code);
        if (was_armed) self->arm_deadline(5000);

        if (!ok) {
            JS_ThrowReferenceError(ctx, "Failed to fetch ES module '%s'", module_name);
            return nullptr;
        }
        JSValue func_val = JS_Eval(ctx, code.c_str(), code.size(), module_name,
                                   JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
        if (JS_IsException(func_val))
            return nullptr;
        JSModuleDef *m = (JSModuleDef *)JS_VALUE_GET_PTR(func_val);
        JSValue meta = JS_GetImportMeta(ctx, m);
        if (!JS_IsException(meta)) {
            JS_DefinePropertyValueStr(ctx, meta, "url", JS_NewString(ctx, module_name), JS_PROP_C_W_E);
            JS_FreeValue(ctx, meta);
        }
        JS_FreeValue(ctx, func_val);
        return m;
    }

    static void promise_rejection_cb(JSContext *ctx, JSValueConst, JSValueConst reason,
                                     bool is_handled, void *opaque) {
        if (is_handled) return;
        auto *self = static_cast<QuickJsEngine *>(opaque);
        std::string out = "UnhandledRejection: ";
        const char *msg = JS_ToCString(ctx, reason);
        if (msg) { out += msg; JS_FreeCString(ctx, msg); }
        if (JS_IsError(reason)) {
            JSValue st = JS_GetPropertyStr(ctx, reason, "stack");
            if (JS_IsString(st)) {
                const char *ss = JS_ToCString(ctx, st);
                if (ss && ss[0]) { out += "\n"; out += ss; }
                if (ss) JS_FreeCString(ctx, ss);
            }
            JS_FreeValue(ctx, st);
        }
        self->emit_console(ConsoleLevel::Error, out);
    }

    static int interrupt_cb(JSRuntime *, void *opaque) {
        auto *self = static_cast<QuickJsEngine *>(opaque);
        if (!self->m_deadline_armed) return 0;
        return Clock::now() >= self->m_deadline ? 1 : 0;
    }

    struct ExecScope {
        QuickJsEngine *eng;
        bool armed_here = false;
        ExecScope(QuickJsEngine *e, int deadline_ms) : eng(e) {
            if (eng->m_js_depth++ == 0 && !eng->m_deadline_armed) {
                eng->arm_deadline(deadline_ms);
                armed_here = true;
            }
        }
        ~ExecScope() {
            --eng->m_js_depth;
            if (armed_here) eng->clear_deadline();
        }
    };

    static double perf_now_ms() {
        static auto t0 = Clock::now();
        return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
    }

    void perform_microtask_checkpoint() {
        if (!m_rt || !m_ctx) return;
        if (m_js_depth > 0 || m_in_microtask_checkpoint) return;
        m_in_microtask_checkpoint = true;
        bool armed_here = !m_deadline_armed;
        if (armed_here) arm_deadline(3000);

        auto drain_jobs = [this]() {
            JSContext *jctx = nullptr;
            int safety = 0;
            while (safety++ < 50000) {
                int rc = JS_ExecutePendingJob(m_rt, &jctx);
                if (rc <= 0) {
                    if (rc < 0)
                        emit_console(ConsoleLevel::Error, format_exception(jctx));
                    break;
                }
            }
            if (safety >= 50000)
                emit_console(ConsoleLevel::Warn, "Microtask checkpoint iteration limit reached");
        };

        drain_jobs();

        if (!JS_IsUndefined(m_idb_cleanup_fn)) {
            JSValue r = JS_Call(m_ctx, m_idb_cleanup_fn, JS_UNDEFINED, 0, nullptr);
            if (JS_IsException(r))
                emit_console(ConsoleLevel::Error, format_exception());
            JS_FreeValue(m_ctx, r);
            drain_jobs();
        }

        if (armed_here) clear_deadline();
        m_in_microtask_checkpoint = false;
    }

    void arm_deadline(int ms) {
        m_deadline = Clock::now() + std::chrono::milliseconds(ms);
        m_deadline_armed = true;
    }
    void clear_deadline() { m_deadline_armed = false; }

    void teardown() {
        if (m_ctx) {
            for (auto &kv : m_listeners)
                for (auto &e : kv.second)
                    JS_FreeValue(m_ctx, e.func);
            m_listeners.clear();

            for (auto &te : m_tasks)
                JS_FreeValue(m_ctx, te.func);
            m_tasks.clear();

            for (auto &t : m_timers) {
                JS_FreeValue(m_ctx, t.func);
                for (auto &a : t.args) JS_FreeValue(m_ctx, a);
            }
            m_timers.clear();

            for (auto &r : m_rafs)
                JS_FreeValue(m_ctx, r.func);
            m_rafs.clear();

            for (auto &kv : m_fetches) {
                JS_FreeValue(m_ctx, kv.second.resolve);
                JS_FreeValue(m_ctx, kv.second.reject);
                JS_FreeValue(m_ctx, kv.second.push_fn);
                JS_FreeValue(m_ctx, kv.second.end_fn);
            }
            m_fetches.clear();

            for (auto &kv : m_node_wrappers)
                JS_FreeValue(m_ctx, kv.second);
            m_node_wrappers.clear();

            for (auto &kv : m_tag_protos)
                JS_FreeValue(m_ctx, kv.second);
            m_tag_protos.clear();

            auto free_cached = [this](JSValue &v) {
                if (!JS_IsUndefined(v)) {
                    JS_FreeValue(m_ctx, v);
                    v = JS_UNDEFINED;
                }
            };
            free_cached(m_style_proxy_fn);
            free_cached(m_idb_cleanup_fn);
            free_cached(m_make_event_fn);
            free_cached(m_make_stream_resp_fn);
            free_cached(m_make_fetch_err_fn);
            free_cached(m_sync_ce_fn);
            free_cached(m_wire_abort_fn);
            free_cached(m_wire_listener_signal_fn);
            free_cached(m_check_ro_fn);
            free_cached(m_viewport_change_fn);
            free_cached(m_make_dom_rect_fn);
            free_cached(m_classlist_fn);
            free_cached(m_dataset_fn);
            free_cached(m_attributes_fn);
            free_cached(m_sheet_fn);
            free_cached(m_custom_constructing);

            JS_FreeContext(m_ctx);
            m_ctx = nullptr;
        }
        if (m_rt) {
            JS_FreeRuntime(m_rt);
            m_rt = nullptr;
        }
        m_active_element.reset();
        m_mem_cookies.clear();
        m_js_depth = 0;
        m_in_microtask_checkpoint = false;
        m_has_enter_capture = false;
        m_doc = nullptr;
    }

    void emit_console(ConsoleLevel lvl, const std::string &msg) {
        if (m_cb.on_console)
            m_cb.on_console(lvl, msg);
        else
            fprintf(lvl == ConsoleLevel::Error ? stderr : stdout, "[js] %s\n", msg.c_str());
    }

    std::string format_exception(JSContext *ctx = nullptr) {
        if (!ctx) ctx = m_ctx;
        JSValue exc = JS_GetException(ctx);
        std::string out;
        const char *msg = JS_ToCString(ctx, exc);
        if (msg) { out = msg; JS_FreeCString(ctx, msg); }
        if (JS_IsError(exc)) {
            JSValue st = JS_GetPropertyStr(ctx, exc, "stack");
            if (!JS_IsUndefined(st)) {
                const char *s = JS_ToCString(ctx, st);
                if (s && *s) { out += "\n"; out += s; }
                if (s) JS_FreeCString(ctx, s);
            }
            JS_FreeValue(ctx, st);
        }
        JS_FreeValue(ctx, exc);
        return out.empty() ? "Uncaught JS exception" : out;
    }

    JSValue get_global_prop(const char *name) {
        JSValue g = JS_GetGlobalObject(m_ctx);
        JSValue v = JS_GetPropertyStr(m_ctx, g, name);
        JS_FreeValue(m_ctx, g);
        return v;
    }

    // -----------------------------------------------------------------------
    // DomNode JS class wrapper
    // -----------------------------------------------------------------------
    static void node_finalizer(JSRuntime *, JSValue val) {
        auto *box = static_cast<NodeBox *>(JS_GetOpaque(val, s_node_class_id));
        delete box;
    }

    JSValue wrap_node(const DomNode::Ptr &node) {
        if (!node) return JS_NULL;
        if (node->is_doc()) return get_global_prop("document");
        if (node->uid != 0) {
            auto it = m_node_wrappers.find(node->uid);
            if (it != m_node_wrappers.end())
                return JS_DupValue(m_ctx, it->second);
        }
        JSValue obj = JS_NewObjectClass(m_ctx, s_node_class_id);
        if (JS_IsException(obj)) return obj;
        if (node->is_element()) {
            auto pit = m_tag_protos.find(node->tag);
            if (pit != m_tag_protos.end())
                JS_SetPrototype(m_ctx, obj, pit->second);
        }
        JS_SetOpaque(obj, new NodeBox{ node });
        if (node->uid != 0)
            m_node_wrappers[node->uid] = JS_DupValue(m_ctx, obj);
        return obj;
    }

    JSValue wrap_raw(DomNode *node) {
        if (!node) return JS_NULL;
        try { return wrap_node(node->shared_from_this()); }
        catch (...) { return JS_NULL; }
    }

    static DomNode::Ptr unwrap_node(JSContext *ctx, JSValueConst v) {
        auto *box = static_cast<NodeBox *>(JS_GetOpaque2(ctx, v, s_node_class_id));
        return box ? box->node : nullptr;
    }

    JSValue wrap_node_list(const std::vector<DomNode *> &nodes) {
        JSValue arr = JS_NewArray(m_ctx);
        for (uint32_t i = 0; i < (uint32_t)nodes.size(); ++i)
            JS_SetPropertyUint32(m_ctx, arr, i, wrap_raw(nodes[i]));
        return arr;
    }

    // -----------------------------------------------------------------------
    // Unified DOM Event Dispatch (Capture -> At-Target -> Bubble)
    // -----------------------------------------------------------------------
    struct EventTargetStep {
        uint64_t     id = 0;
        DomNode::Ptr node;
        JSValue      obj = JS_UNDEFINED;
    };

    JSValue create_dom_event(const std::string &type, bool bubbles, bool cancelable) {
        JSValue args[3] = {
            JS_NewString(m_ctx, type.c_str()),
            JS_NewBool(m_ctx, bubbles),
            JS_NewBool(m_ctx, cancelable)
        };
        JSValue ev = JS_Call(m_ctx, m_make_event_fn, JS_UNDEFINED, 3, args);
        JS_FreeValue(m_ctx, args[0]);
        JS_FreeValue(m_ctx, args[1]);
        JS_FreeValue(m_ctx, args[2]);
        if (JS_IsException(ev)) {
            emit_console(ConsoleLevel::Error, format_exception());
            JS_FreeValue(m_ctx, ev);
            return JS_NewObject(m_ctx);
        }
        return ev;
    }

    JSValue create_keyboard_event(const std::string &type, const std::string &key,
                                  bool shift, bool ctrl, bool meta, bool alt) {
        JSValue ctor = get_global_prop("KeyboardEvent");
        JSValue init = JS_NewObject(m_ctx);
        JS_SetPropertyStr(m_ctx, init, "bubbles", JS_NewBool(m_ctx, true));
        JS_SetPropertyStr(m_ctx, init, "cancelable", JS_NewBool(m_ctx, true));
        JS_SetPropertyStr(m_ctx, init, "composed", JS_NewBool(m_ctx, true));
        JS_SetPropertyStr(m_ctx, init, "key", JS_NewString(m_ctx, key.c_str()));
        std::string code = key;
        if (key == "Enter") code = "Enter";
        else if (key == "Escape") code = "Escape";
        else if (key == "Backspace") code = "Backspace";
        else if (key == "Tab") code = "Tab";
        else if (key == " ") code = "Space";
        JS_SetPropertyStr(m_ctx, init, "code", JS_NewString(m_ctx, code.c_str()));
        int kc = (key == "Enter") ? 13 : (key == "Escape") ? 27 : (key == "Backspace") ? 8 :
                 (key == "Tab") ? 9 : (key.size() == 1 ? (unsigned char)key[0] : 0);
        JS_SetPropertyStr(m_ctx, init, "keyCode", JS_NewInt32(m_ctx, kc));
        JS_SetPropertyStr(m_ctx, init, "which", JS_NewInt32(m_ctx, kc));
        JS_SetPropertyStr(m_ctx, init, "shiftKey", JS_NewBool(m_ctx, shift));
        JS_SetPropertyStr(m_ctx, init, "ctrlKey", JS_NewBool(m_ctx, ctrl));
        JS_SetPropertyStr(m_ctx, init, "metaKey", JS_NewBool(m_ctx, meta));
        JS_SetPropertyStr(m_ctx, init, "altKey", JS_NewBool(m_ctx, alt));
        JS_SetPropertyStr(m_ctx, init, "repeat", JS_NewBool(m_ctx, false));
        JS_SetPropertyStr(m_ctx, init, "isComposing", JS_NewBool(m_ctx, false));
        JSValue argv[2] = { JS_NewString(m_ctx, type.c_str()), init };
        JSValue ev = JS_CallConstructor(m_ctx, ctor, 2, argv);
        JS_FreeValue(m_ctx, argv[0]);
        JS_FreeValue(m_ctx, init);
        JS_FreeValue(m_ctx, ctor);
        if (JS_IsException(ev)) {
            emit_console(ConsoleLevel::Error, format_exception());
            JS_FreeValue(m_ctx, ev);
            return JS_NewObject(m_ctx);
        }
        return ev;
    }

    JSValue create_pointer_event(const std::string &type, float client_x, float client_y,
                                 int button, int buttons, int detail,
                                 bool shift, bool ctrl, bool meta, bool alt) {
        bool is_pointer = (type.rfind("pointer", 0) == 0);
        bool non_bubbling = (type == "pointerenter" || type == "pointerleave" ||
                             type == "mouseenter" || type == "mouseleave");
        bool cancelable = !non_bubbling && type != "pointercancel";
        JSValue ctor = get_global_prop(is_pointer ? "PointerEvent" : "MouseEvent");
        JSValue init = JS_NewObject(m_ctx);
        JS_SetPropertyStr(m_ctx, init, "bubbles", JS_NewBool(m_ctx, !non_bubbling));
        JS_SetPropertyStr(m_ctx, init, "cancelable", JS_NewBool(m_ctx, cancelable));
        JS_SetPropertyStr(m_ctx, init, "composed", JS_NewBool(m_ctx, true));
        JS_SetPropertyStr(m_ctx, init, "clientX", JS_NewFloat64(m_ctx, client_x));
        JS_SetPropertyStr(m_ctx, init, "clientY", JS_NewFloat64(m_ctx, client_y));
        JS_SetPropertyStr(m_ctx, init, "pageX", JS_NewFloat64(m_ctx, client_x));
        JS_SetPropertyStr(m_ctx, init, "pageY", JS_NewFloat64(m_ctx, client_y));
        JS_SetPropertyStr(m_ctx, init, "screenX", JS_NewFloat64(m_ctx, client_x));
        JS_SetPropertyStr(m_ctx, init, "screenY", JS_NewFloat64(m_ctx, client_y));
        JS_SetPropertyStr(m_ctx, init, "button", JS_NewInt32(m_ctx, button));
        JS_SetPropertyStr(m_ctx, init, "buttons", JS_NewInt32(m_ctx, buttons));
        JS_SetPropertyStr(m_ctx, init, "detail", JS_NewInt32(m_ctx, detail));
        JS_SetPropertyStr(m_ctx, init, "shiftKey", JS_NewBool(m_ctx, shift));
        JS_SetPropertyStr(m_ctx, init, "ctrlKey", JS_NewBool(m_ctx, ctrl));
        JS_SetPropertyStr(m_ctx, init, "metaKey", JS_NewBool(m_ctx, meta));
        JS_SetPropertyStr(m_ctx, init, "altKey", JS_NewBool(m_ctx, alt));
        if (is_pointer) {
            JS_SetPropertyStr(m_ctx, init, "pointerId", JS_NewInt32(m_ctx, 1));
            JS_SetPropertyStr(m_ctx, init, "pointerType", JS_NewString(m_ctx, "mouse"));
            JS_SetPropertyStr(m_ctx, init, "isPrimary", JS_NewBool(m_ctx, true));
            JS_SetPropertyStr(m_ctx, init, "width", JS_NewInt32(m_ctx, 1));
            JS_SetPropertyStr(m_ctx, init, "height", JS_NewInt32(m_ctx, 1));
            JS_SetPropertyStr(m_ctx, init, "pressure", JS_NewFloat64(m_ctx, buttons ? 0.5 : 0.0));
        }
        JSValue argv[2] = { JS_NewString(m_ctx, type.c_str()), init };
        JSValue ev = JS_CallConstructor(m_ctx, ctor, 2, argv);
        JS_FreeValue(m_ctx, argv[0]);
        JS_FreeValue(m_ctx, init);
        JS_FreeValue(m_ctx, ctor);
        if (JS_IsException(ev)) {
            emit_console(ConsoleLevel::Error, format_exception());
            JS_FreeValue(m_ctx, ev);
            return JS_NewObject(m_ctx);
        }
        return ev;
    }

    bool has_direct_listener(DomNode *t, const std::string &type) {
        if (!t) return false;
        auto it = m_listeners.find(t->uid);
        if (it != m_listeners.end()) {
            for (const auto &e : it->second)
                if (e.type == type) return true;
        }
        std::string on_attr = "on" + type;
        if (t->find_attr(on_attr) != nullptr) return true;
        auto wit = m_node_wrappers.find(t->uid);
        if (wit != m_node_wrappers.end()) {
            JSValue idl = JS_GetPropertyStr(m_ctx, wit->second, on_attr.c_str());
            bool fn = JS_IsFunction(m_ctx, idl);
            JS_FreeValue(m_ctx, idl);
            if (fn) return true;
        }
        return false;
    }

    bool listener_still_registered(uint64_t target_id, uint64_t listener_id) const {
        auto it = m_listeners.find(target_id);
        if (it == m_listeners.end()) return false;
        for (const auto &e : it->second)
            if (e.id == listener_id) return true;
        return false;
    }

    void remove_listener_by_id(uint64_t target_id, uint64_t listener_id) {
        auto it = m_listeners.find(target_id);
        if (it == m_listeners.end()) return;
        auto &vec = it->second;
        for (auto vit = vec.begin(); vit != vec.end(); ++vit) {
            if (vit->id == listener_id) {
                JS_FreeValue(m_ctx, vit->func);
                vec.erase(vit);
                return;
            }
        }
    }

    void invoke_target_phase(const EventTargetStep &step, const std::string &type,
                             int phase, JSValue ev, bool &stopped, bool &immediate_stopped) {
        auto read_flags = [&]() {
            JSValue st = JS_GetPropertyStr(m_ctx, ev, "_stopped");
            if (JS_ToBool(m_ctx, st) > 0) stopped = true;
            JS_FreeValue(m_ctx, st);
            JSValue ist = JS_GetPropertyStr(m_ctx, ev, "_immediateStopped");
            if (JS_ToBool(m_ctx, ist) > 0) { stopped = true; immediate_stopped = true; }
            JS_FreeValue(m_ctx, ist);
        };

        // 1. Inline HTML attribute handler & IDL on<type> property (AT_TARGET and BUBBLING_PHASE)
        if (phase != 1) {
            if (step.node && step.node->is_element()) {
                std::string inline_code = step.node->get_attr("on" + type);
                if (!inline_code.empty()) {
                    std::string wrapped = "(function(event){" + inline_code + "})";
                    JSValue fn = JS_Eval(m_ctx, wrapped.c_str(), wrapped.size(), "<inline-handler>", JS_EVAL_TYPE_GLOBAL);
                    if (!JS_IsException(fn)) {
                        JSValue argv[1] = { ev };
                        JSValue ret = JS_Call(m_ctx, fn, step.obj, 1, argv);
                        if (JS_IsException(ret)) {
                            emit_console(ConsoleLevel::Error, format_exception());
                        } else if (JS_IsBool(ret) && !JS_ToBool(m_ctx, ret)) {
                            JS_SetPropertyStr(m_ctx, ev, "_defaultPrevented", JS_NewBool(m_ctx, true));
                        }
                        JS_FreeValue(m_ctx, ret);
                    } else {
                        emit_console(ConsoleLevel::Error, format_exception());
                    }
                    JS_FreeValue(m_ctx, fn);
                    read_flags();
                    if (immediate_stopped) return;
                }
            }
            // JS IDL property handler (e.g. el.onclick = fn, window.onkeydown = fn)
            std::string prop_name = "on" + type;
            JSValue idl_fn = JS_GetPropertyStr(m_ctx, step.obj, prop_name.c_str());
            if (JS_IsFunction(m_ctx, idl_fn)) {
                JSValue argv[1] = { ev };
                JSValue ret = JS_Call(m_ctx, idl_fn, step.obj, 1, argv);
                if (JS_IsException(ret)) {
                    emit_console(ConsoleLevel::Error, format_exception());
                } else if (JS_IsBool(ret) && !JS_ToBool(m_ctx, ret)) {
                    JS_SetPropertyStr(m_ctx, ev, "_defaultPrevented", JS_NewBool(m_ctx, true));
                }
                JS_FreeValue(m_ctx, ret);
                read_flags();
            }
            JS_FreeValue(m_ctx, idl_fn);
            if (immediate_stopped) return;
        }

        // 2. Registered addEventListener callbacks on this target
        auto it = m_listeners.find(step.id);
        if (it == m_listeners.end()) return;

        struct Snap {
            uint64_t id;
            JSValue  func;
            bool     once;
            bool     passive;
        };
        std::vector<Snap> snaps;
        for (const auto &e : it->second) {
            if (e.type != type) continue;
            if (phase == 1 && !e.capture) continue;
            if (phase == 3 && e.capture) continue;
            // phase == 2 (AT_TARGET) invokes both capture and bubble listeners in registration order
            snaps.push_back(Snap{ e.id, JS_DupValue(m_ctx, e.func), e.once, e.passive });
        }

        for (auto &sn : snaps) {
            if (immediate_stopped) {
                JS_FreeValue(m_ctx, sn.func);
                continue;
            }
            if (!listener_still_registered(step.id, sn.id)) {
                JS_FreeValue(m_ctx, sn.func);
                continue;
            }
            if (sn.once)
                remove_listener_by_id(step.id, sn.id);

            JS_SetPropertyStr(m_ctx, ev, "_inPassiveListener", JS_NewBool(m_ctx, sn.passive));
            JSValue argv[1] = { ev };
            JSValue ret = JS_UNDEFINED;
            if (JS_IsFunction(m_ctx, sn.func)) {
                ret = JS_Call(m_ctx, sn.func, step.obj, 1, argv);
            } else if (JS_IsObject(sn.func)) {
                JSValue he = JS_GetPropertyStr(m_ctx, sn.func, "handleEvent");
                if (JS_IsFunction(m_ctx, he))
                    ret = JS_Call(m_ctx, he, sn.func, 1, argv);
                JS_FreeValue(m_ctx, he);
            }
            JS_SetPropertyStr(m_ctx, ev, "_inPassiveListener", JS_NewBool(m_ctx, false));

            if (JS_IsException(ret))
                emit_console(ConsoleLevel::Error, format_exception());
            JS_FreeValue(m_ctx, ret);
            JS_FreeValue(m_ctx, sn.func);

            read_flags();
        }
    }

    // Takes ownership of `target_obj` (frees it before returning).
    // Returns true if event.defaultPrevented is true.
    bool dispatch_event_impl(DomNode *target_node, uint64_t target_id,
                             JSValue target_obj, JSValue ev, bool is_trusted) {
        JSValue tv = JS_GetPropertyStr(m_ctx, ev, "type");
        const char *ts = JS_ToCString(m_ctx, tv);
        std::string type = ts ? ts : "";
        if (ts) JS_FreeCString(m_ctx, ts);
        JS_FreeValue(m_ctx, tv);
        if (type.empty()) {
            JS_FreeValue(m_ctx, target_obj);
            return false;
        }

        // Build propagation path: [target, parent, ..., html, (document, window if connected)]
        std::vector<EventTargetStep> path;
        if (target_node) {
            bool reaches_doc = false;
            for (DomNode *cur = target_node; cur; cur = cur->parent) {
                if (cur->is_doc()) {
                    reaches_doc = true;
                    break;
                }
                DomNode::Ptr sp;
                try { sp = cur->shared_from_this(); }
                catch (...) { break; }
                JSValue obj = (cur == target_node) ? JS_DupValue(m_ctx, target_obj) : wrap_node(sp);
                path.push_back(EventTargetStep{ cur->uid, sp, obj });
            }
            if (reaches_doc) {
                path.push_back(EventTargetStep{ kDocTargetId, nullptr, get_global_prop("document") });
                // HTML spec: element `load` events stop at Document and never propagate to Window
                if (type != "load")
                    path.push_back(EventTargetStep{ kWinTargetId, nullptr, JS_GetGlobalObject(m_ctx) });
            }
            JS_FreeValue(m_ctx, target_obj);
        } else if (target_id == kDocTargetId) {
            path.push_back(EventTargetStep{ kDocTargetId, nullptr, target_obj });
            path.push_back(EventTargetStep{ kWinTargetId, nullptr, JS_GetGlobalObject(m_ctx) });
        } else {
            path.push_back(EventTargetStep{ target_id, nullptr, target_obj });
        }

        if (path.empty()) return false;

        JSValue path_arr = JS_NewArray(m_ctx);
        for (uint32_t i = 0; i < (uint32_t)path.size(); ++i)
            JS_SetPropertyUint32(m_ctx, path_arr, i, JS_DupValue(m_ctx, path[i].obj));
        JS_SetPropertyStr(m_ctx, ev, "_composedPath", path_arr);
        JS_SetPropertyStr(m_ctx, ev, "_target", JS_DupValue(m_ctx, path[0].obj));
        JS_SetPropertyStr(m_ctx, ev, "_currentTarget", JS_NULL);
        JS_SetPropertyStr(m_ctx, ev, "_stopped", JS_NewBool(m_ctx, false));
        JS_SetPropertyStr(m_ctx, ev, "_immediateStopped", JS_NewBool(m_ctx, false));
        JS_SetPropertyStr(m_ctx, ev, "_isTrusted", JS_NewBool(m_ctx, is_trusted));

        JSValue bv = JS_GetPropertyStr(m_ctx, ev, "bubbles");
        bool bubbles = JS_ToBool(m_ctx, bv) > 0;
        JS_FreeValue(m_ctx, bv);

#ifdef FT_DEBUG_EVENTS
        {
            fprintf(stderr, "[event] %s target_id=%llu bubbles=%d path_len=%zu\n",
                    type.c_str(), (unsigned long long)path[0].id, bubbles ? 1 : 0, path.size());
        }
#endif

        bool stopped = false;
        bool immediate_stopped = false;
        {
            ExecScope scope(this, 2000);

            // Phase 1: CAPTURING_PHASE (outermost -> target.parent)
            for (int i = (int)path.size() - 1; i >= 1 && !stopped; --i) {
                immediate_stopped = false;
                JS_SetPropertyStr(m_ctx, ev, "_eventPhase", JS_NewInt32(m_ctx, 1));
                JS_SetPropertyStr(m_ctx, ev, "_currentTarget", JS_DupValue(m_ctx, path[(size_t)i].obj));
                invoke_target_phase(path[(size_t)i], type, 1, ev, stopped, immediate_stopped);
            }

            // Phase 2: AT_TARGET (path[0])
            if (!stopped) {
                immediate_stopped = false;
                JS_SetPropertyStr(m_ctx, ev, "_eventPhase", JS_NewInt32(m_ctx, 2));
                JS_SetPropertyStr(m_ctx, ev, "_currentTarget", JS_DupValue(m_ctx, path[0].obj));
                invoke_target_phase(path[0], type, 2, ev, stopped, immediate_stopped);
            }

            // Phase 3: BUBBLING_PHASE (target.parent -> outermost)
            if (bubbles && !stopped) {
                for (size_t i = 1; i < path.size() && !stopped; ++i) {
                    immediate_stopped = false;
                    JS_SetPropertyStr(m_ctx, ev, "_eventPhase", JS_NewInt32(m_ctx, 3));
                    JS_SetPropertyStr(m_ctx, ev, "_currentTarget", JS_DupValue(m_ctx, path[i].obj));
                    invoke_target_phase(path[i], type, 3, ev, stopped, immediate_stopped);
                }
            }

            JS_SetPropertyStr(m_ctx, ev, "_eventPhase", JS_NewInt32(m_ctx, 0));
            JS_SetPropertyStr(m_ctx, ev, "_currentTarget", JS_NULL);
            JS_SetPropertyStr(m_ctx, ev, "_inPassiveListener", JS_NewBool(m_ctx, false));
        }

        JSValue dp = JS_GetPropertyStr(m_ctx, ev, "defaultPrevented");
        bool prevented = JS_ToBool(m_ctx, dp) > 0;
        JS_FreeValue(m_ctx, dp);

        for (auto &step : path)
            JS_FreeValue(m_ctx, step.obj);

        perform_microtask_checkpoint();
        return prevented;
    }

    struct ListenerOpts {
        bool capture = false;
        bool once = false;
        bool passive = false;
        JSValue signal = JS_UNDEFINED; // borrowed (caller must free if not undefined)
    };

    ListenerOpts parse_listener_opts(int argc, JSValueConst *argv) {
        ListenerOpts o;
        if (argc < 3 || JS_IsUndefined(argv[2]) || JS_IsNull(argv[2]))
            return o;
        if (JS_IsBool(argv[2])) {
            o.capture = JS_ToBool(m_ctx, argv[2]) > 0;
            return o;
        }
        if (JS_IsObject(argv[2])) {
            JSValue c = JS_GetPropertyStr(m_ctx, argv[2], "capture");
            o.capture = JS_ToBool(m_ctx, c) > 0;
            JS_FreeValue(m_ctx, c);
            JSValue on = JS_GetPropertyStr(m_ctx, argv[2], "once");
            o.once = JS_ToBool(m_ctx, on) > 0;
            JS_FreeValue(m_ctx, on);
            JSValue pa = JS_GetPropertyStr(m_ctx, argv[2], "passive");
            o.passive = JS_ToBool(m_ctx, pa) > 0;
            JS_FreeValue(m_ctx, pa);
            JSValue sig = JS_GetPropertyStr(m_ctx, argv[2], "signal");
            if (JS_IsObject(sig)) o.signal = sig;
            else JS_FreeValue(m_ctx, sig);
        }
        return o;
    }

    bool parse_capture_opt(int argc, JSValueConst *argv) {
        if (argc < 3 || JS_IsUndefined(argv[2]) || JS_IsNull(argv[2]))
            return false;
        if (JS_IsBool(argv[2]))
            return JS_ToBool(m_ctx, argv[2]) > 0;
        if (JS_IsObject(argv[2])) {
            JSValue c = JS_GetPropertyStr(m_ctx, argv[2], "capture");
            bool cap = JS_ToBool(m_ctx, c) > 0;
            JS_FreeValue(m_ctx, c);
            return cap;
        }
        return false;
    }

    void add_listener(uint64_t target_id, JSValueConst target_obj,
                      const std::string &type, JSValueConst fn, int argc, JSValueConst *argv) {
        if (!JS_IsFunction(m_ctx, fn) && !JS_IsObject(fn)) return;
        ListenerOpts o = parse_listener_opts(argc, argv);

        // If AbortSignal is already aborted, do not register
        if (!JS_IsUndefined(o.signal)) {
            JSValue ab = JS_GetPropertyStr(m_ctx, o.signal, "aborted");
            bool aborted = JS_ToBool(m_ctx, ab) > 0;
            JS_FreeValue(m_ctx, ab);
            if (aborted) {
                JS_FreeValue(m_ctx, o.signal);
                return;
            }
        }

        // Deduplicate (type, fn, capture) per DOM spec
        auto &vec = m_listeners[target_id];
        for (const auto &existing : vec) {
            if (existing.type == type && existing.capture == o.capture &&
                JS_IsStrictEqual(m_ctx, existing.func, fn)) {
                JS_FreeValue(m_ctx, o.signal);
                return;
            }
        }

        vec.push_back(ListenerEntry{
            ++m_next_listener_id, type, JS_DupValue(m_ctx, fn),
            o.capture, o.once, o.passive
        });
        if (o.capture && (type == "mouseenter" || type == "mouseleave" ||
                          type == "pointerenter" || type == "pointerleave")) {
            m_has_enter_capture = true;
        }

        if (!JS_IsUndefined(o.signal)) {
            if (!JS_IsUndefined(m_wire_listener_signal_fn)) {
                JSValue args[5] = {
                    target_obj,
                    JS_NewString(m_ctx, type.c_str()),
                    fn,
                    JS_NewBool(m_ctx, o.capture),
                    o.signal
                };
                JSValue r = JS_Call(m_ctx, m_wire_listener_signal_fn, JS_UNDEFINED, 5, args);
                if (JS_IsException(r)) emit_console(ConsoleLevel::Error, format_exception());
                JS_FreeValue(m_ctx, r);
                JS_FreeValue(m_ctx, args[1]);
                JS_FreeValue(m_ctx, args[3]);
            }
            JS_FreeValue(m_ctx, o.signal);
        }
    }

    void remove_listener(uint64_t target_id, const std::string &type,
                         JSValueConst fn, int argc, JSValueConst *argv) {
        auto it = m_listeners.find(target_id);
        if (it == m_listeners.end()) return;
        bool cap = parse_capture_opt(argc, argv);
        auto &vec = it->second;
        for (auto vit = vec.begin(); vit != vec.end(); ++vit) {
            if (vit->type == type && vit->capture == cap && JS_IsStrictEqual(m_ctx, vit->func, fn)) {
                JS_FreeValue(m_ctx, vit->func);
                vec.erase(vit);
                return;
            }
        }
    }

    // -----------------------------------------------------------------------
    // Element prototype getters / setters / methods
    // -----------------------------------------------------------------------
    static JSValue el_get_tagName(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        std::string u = n->tag;
        if (n->is_element())
            for (char &c : u) c = (char)std::toupper((unsigned char)c);
        return JS_NewString(ctx, u.c_str());
    }
    static JSValue el_get_nodeType(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_NewInt32(ctx, 0);
        switch (n->type) {
            case NodeType::Element:          return JS_NewInt32(ctx, 1);
            case NodeType::Text:             return JS_NewInt32(ctx, 3);
            case NodeType::Comment:          return JS_NewInt32(ctx, 8);
            case NodeType::Document:         return JS_NewInt32(ctx, 9);
            case NodeType::DocumentFragment: return JS_NewInt32(ctx, 11);
        }
        return JS_NewInt32(ctx, 0);
    }
    static JSValue el_get_id(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return n ? JS_NewString(ctx, n->id().c_str()) : JS_NewString(ctx, "");
    }
    static JSValue el_set_id(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        const char *s = JS_ToCString(ctx, val);
        if (s) { n->set_attr("id", s); JS_FreeCString(ctx, s); }
        return JS_UNDEFINED;
    }
    static JSValue el_get_className(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return n ? JS_NewString(ctx, n->class_name().c_str()) : JS_NewString(ctx, "");
    }
    static JSValue el_set_className(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        const char *s = JS_ToCString(ctx, val);
        if (s) { n->set_attr("class", s); JS_FreeCString(ctx, s); }
        return JS_UNDEFINED;
    }
    static JSValue el_get_textContent(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return n ? JS_NewString(ctx, n->text_content().c_str()) : JS_NewString(ctx, "");
    }
    static JSValue el_set_textContent(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        const char *s = JS_ToCString(ctx, val);
        if (s) { n->set_text_content(s); JS_FreeCString(ctx, s); }
        return JS_UNDEFINED;
    }
    static JSValue el_get_innerHTML(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return n ? JS_NewString(ctx, n->inner_html().c_str()) : JS_NewString(ctx, "");
    }
    static JSValue el_set_innerHTML(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        const char *s = JS_ToCString(ctx, val);
        if (s) {
            auto *self = from_ctx(ctx);
            auto t0 = self->m_perf_enabled ? Clock::now() : Clock::time_point{};
            n->set_inner_html(s);
            if (self->m_perf_enabled) {
                double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
                ++self->m_perf_stats.inner_html_calls;
                self->m_perf_stats.inner_html_ms += ms;
                if (ms > self->m_perf_stats.inner_html_max_ms) self->m_perf_stats.inner_html_max_ms = ms;
            }
            JS_FreeCString(ctx, s);
        }
        return JS_UNDEFINED;
    }
    static JSValue el_get_outerHTML(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return n ? JS_NewString(ctx, n->outer_html().c_str()) : JS_NewString(ctx, "");
    }
    static JSValue el_get_value(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return n ? JS_NewString(ctx, n->current_value().c_str()) : JS_NewString(ctx, "");
    }
    static JSValue el_set_value(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        const char *s = JS_ToCString(ctx, val);
        if (s) {
            std::string sv(s);
            n->set_current_value(sv);
            if (sv.empty() && n->tag == "input") {
                std::string t = n->get_attr("type");
                for (char &c : t) c = (char)std::tolower((unsigned char)c);
                if (t == "file") {
                    JSValue empty = JS_NewArray(ctx);
                    JS_SetPropertyStr(ctx, this_val, "_ftFiles", empty);
                }
            }
            JS_FreeCString(ctx, s);
        }
        return JS_UNDEFINED;
    }
    static JSValue el_get_checked(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return JS_NewBool(ctx, n ? n->current_checked() : false);
    }
    static JSValue el_set_checked(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (n) n->set_current_checked(JS_ToBool(ctx, val) > 0);
        return JS_UNDEFINED;
    }
    static JSValue el_get_href(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        auto *self = from_ctx(ctx);
        if (!n) return JS_NewString(ctx, "");
        std::string h = n->get_attr("href");
        if (!h.empty() && self->m_doc)
            h = resolve_url(self->m_doc->base_url(), h);
        return JS_NewString(ctx, h.c_str());
    }
    static JSValue el_set_href(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        const char *s = JS_ToCString(ctx, val);
        if (s) { n->set_attr("href", s); JS_FreeCString(ctx, s); }
        return JS_UNDEFINED;
    }
    static JSValue el_get_src(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        auto *self = from_ctx(ctx);
        if (!n) return JS_NewString(ctx, "");
        std::string h = n->get_attr("src");
        if (!h.empty() && self->m_doc)
            h = resolve_url(self->m_doc->base_url(), h);
        return JS_NewString(ctx, h.c_str());
    }
    static JSValue el_set_src(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        const char *s = JS_ToCString(ctx, val);
        if (s) { n->set_attr("src", s); JS_FreeCString(ctx, s); }
        return JS_UNDEFINED;
    }
    static JSValue el_get_srcdoc(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return n ? JS_NewString(ctx, n->get_attr("srcdoc").c_str()) : JS_NewString(ctx, "");
    }
    static JSValue el_set_srcdoc(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        const char *s = JS_ToCString(ctx, val);
        if (s) { n->set_attr("srcdoc", s); JS_FreeCString(ctx, s); }
        return JS_UNDEFINED;
    }
    static JSValue el_get_rel(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return n ? JS_NewString(ctx, n->get_attr("rel").c_str()) : JS_NewString(ctx, "");
    }
    static JSValue el_set_rel(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        const char *s = JS_ToCString(ctx, val);
        if (s) { n->set_attr("rel", s); JS_FreeCString(ctx, s); }
        return JS_UNDEFINED;
    }
    static JSValue el_get_type(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return n ? JS_NewString(ctx, n->get_attr("type").c_str()) : JS_NewString(ctx, "");
    }
    static JSValue el_set_type(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        const char *s = JS_ToCString(ctx, val);
        if (s) { n->set_attr("type", s); JS_FreeCString(ctx, s); }
        return JS_UNDEFINED;
    }
    static JSValue el_get_name(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return n ? JS_NewString(ctx, n->get_attr("name").c_str()) : JS_NewString(ctx, "");
    }
    static JSValue el_set_name(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        const char *s = JS_ToCString(ctx, val);
        if (s) { n->set_attr("name", s); JS_FreeCString(ctx, s); }
        return JS_UNDEFINED;
    }
    static JSValue el_get_target(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return n ? JS_NewString(ctx, n->get_attr("target").c_str()) : JS_NewString(ctx, "");
    }
    static JSValue el_set_target(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        const char *s = JS_ToCString(ctx, val);
        if (s) { n->set_attr("target", s); JS_FreeCString(ctx, s); }
        return JS_UNDEFINED;
    }
    static JSValue el_get_disabled(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return JS_NewBool(ctx, n ? n->has_attr("disabled") : false);
    }
    static JSValue el_set_disabled(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        if (JS_ToBool(ctx, val) > 0) n->set_attr("disabled", "");
        else n->remove_attr("disabled");
        return JS_UNDEFINED;
    }
    static JSValue el_get_hidden(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return JS_NewBool(ctx, n ? n->has_attr("hidden") : false);
    }
    static JSValue el_set_hidden(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        if (JS_ToBool(ctx, val) > 0) n->set_attr("hidden", "");
        else n->remove_attr("hidden");
        return JS_UNDEFINED;
    }
    static JSValue el_get_inert(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return JS_NewBool(ctx, n ? n->has_attr("inert") : false);
    }
    static JSValue el_set_inert(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        if (JS_ToBool(ctx, val) > 0) n->set_attr("inert", "");
        else n->remove_attr("inert");
        return JS_UNDEFINED;
    }
    static JSValue el_get_open(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return JS_NewBool(ctx, n ? n->has_attr("open") : false);
    }
    static JSValue el_set_open(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        if (JS_ToBool(ctx, val) > 0) n->set_attr("open", "");
        else n->remove_attr("open");
        return JS_UNDEFINED;
    }
    static JSValue el_get_readOnly(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return JS_NewBool(ctx, n ? n->has_attr("readonly") : false);
    }
    static JSValue el_set_readOnly(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        if (JS_ToBool(ctx, val) > 0) n->set_attr("readonly", "");
        else n->remove_attr("readonly");
        return JS_UNDEFINED;
    }
    static JSValue el_get_required(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return JS_NewBool(ctx, n ? n->has_attr("required") : false);
    }
    static JSValue el_set_required(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        if (JS_ToBool(ctx, val) > 0) n->set_attr("required", "");
        else n->remove_attr("required");
        return JS_UNDEFINED;
    }
    static JSValue el_get_selected(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return JS_NewBool(ctx, n ? n->has_attr("selected") : false);
    }
    static JSValue el_set_selected(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        if (JS_ToBool(ctx, val) > 0) n->set_attr("selected", "");
        else n->remove_attr("selected");
        return JS_UNDEFINED;
    }
    static JSValue el_get_placeholder(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return JS_NewString(ctx, n ? n->get_attr("placeholder").c_str() : "");
    }
    static JSValue el_set_placeholder(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        const char *s = JS_ToCString(ctx, val);
        if (s) { n->set_attr("placeholder", s); JS_FreeCString(ctx, s); }
        return JS_UNDEFINED;
    }
    static JSValue el_get_multiple(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return JS_NewBool(ctx, n ? n->has_attr("multiple") : false);
    }
    static JSValue el_set_multiple(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        if (JS_ToBool(ctx, val) > 0) n->set_attr("multiple", "");
        else n->remove_attr("multiple");
        return JS_UNDEFINED;
    }
    static JSValue el_get_accept(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return n ? JS_NewString(ctx, n->get_attr("accept").c_str()) : JS_NewString(ctx, "");
    }
    static JSValue el_set_accept(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        const char *s = JS_ToCString(ctx, val);
        if (s) { n->set_attr("accept", s); JS_FreeCString(ctx, s); }
        return JS_UNDEFINED;
    }
    static JSValue el_get_nonce(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return n ? JS_NewString(ctx, n->get_attr("nonce").c_str()) : JS_NewString(ctx, "");
    }
    static JSValue el_set_nonce(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        const char *s = JS_ToCString(ctx, val);
        if (s) { n->set_attr("nonce", s); JS_FreeCString(ctx, s); }
        return JS_UNDEFINED;
    }
    static JSValue el_get_sheet(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        auto *self = from_ctx(ctx);
        if (!n || !n->is_element() || !self->m_doc || !self->m_doc->root())
            return JS_NULL;
        bool is_sheet_el = (n->tag == "style");
        if (!is_sheet_el && n->tag == "link") {
            std::string rel = n->get_attr("rel");
            for (char &c : rel) c = (char)std::tolower((unsigned char)c);
            is_sheet_el = (rel.find("stylesheet") != std::string::npos);
        }
        if (!is_sheet_el || !self->m_doc->root()->contains_node(n.get()))
            return JS_NULL;
        JSValue cached = JS_GetPropertyStr(ctx, this_val, "_ftSheet");
        if (JS_IsObject(cached)) return cached;
        JS_FreeValue(ctx, cached);
        if (JS_IsUndefined(self->m_sheet_fn)) return JS_NULL;
        JSValue arg = JS_DupValue(ctx, this_val);
        JSValue sheet = JS_Call(ctx, self->m_sheet_fn, JS_UNDEFINED, 1, &arg);
        JS_FreeValue(ctx, arg);
        if (JS_IsObject(sheet)) {
            JS_DefinePropertyValueStr(ctx, (JSValue)this_val, "_ftSheet",
                                      JS_DupValue(ctx, sheet), JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
        }
        return sheet;
    }
    static JSValue el_cssInsertRule(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1) return JS_NewInt32(ctx, 0);
        const char *rule = JS_ToCString(ctx, argv[0]);
        if (!rule) return JS_NewInt32(ctx, 0);
        int32_t idx = 0;
        if (argc >= 2 && !JS_IsUndefined(argv[1]))
            JS_ToInt32(ctx, &idx, argv[1]);
        if (idx < 0 || (size_t)idx > n->cssom_rules.size()) {
            JS_FreeCString(ctx, rule);
            return JS_ThrowRangeError(ctx, "IndexSizeError: insertRule index out of bounds");
        }
        size_t pos = n->cssom_insert_rule(rule, (size_t)idx);
        JS_FreeCString(ctx, rule);
        return JS_NewUint32(ctx, (uint32_t)pos);
    }
    static JSValue el_cssDeleteRule(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1) return JS_UNDEFINED;
        int32_t idx = 0;
        JS_ToInt32(ctx, &idx, argv[0]);
        if (idx < 0 || (size_t)idx >= n->cssom_rules.size())
            return JS_ThrowRangeError(ctx, "IndexSizeError: deleteRule index out of bounds");
        n->cssom_delete_rule((size_t)idx);
        return JS_UNDEFINED;
    }
    static JSValue el_cssRuleCount(JSContext *ctx, JSValueConst this_val, int, JSValueConst *) {
        auto n = unwrap_node(ctx, this_val);
        return JS_NewUint32(ctx, n ? (uint32_t)n->cssom_rules.size() : 0u);
    }
    static JSValue el_cssRuleText(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1) return JS_NewString(ctx, "");
        int32_t idx = 0;
        JS_ToInt32(ctx, &idx, argv[0]);
        if (idx < 0 || (size_t)idx >= n->cssom_rules.size()) return JS_NewString(ctx, "");
        return JS_NewString(ctx, n->cssom_rules[(size_t)idx].c_str());
    }
    static JSValue el_cssReplaceRules(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1) return JS_UNDEFINED;
        std::vector<std::string> rules;
        if (JS_IsArray(argv[0])) {
            JSValue lv = JS_GetPropertyStr(ctx, argv[0], "length");
            int32_t len = 0;
            JS_ToInt32(ctx, &len, lv);
            JS_FreeValue(ctx, lv);
            for (int32_t i = 0; i < len; ++i) {
                JSValue rv = JS_GetPropertyUint32(ctx, argv[0], (uint32_t)i);
                const char *s = JS_ToCString(ctx, rv);
                if (s) { rules.emplace_back(s); JS_FreeCString(ctx, s); }
                JS_FreeValue(ctx, rv);
            }
        }
        n->cssom_replace_rules(std::move(rules));
        return JS_UNDEFINED;
    }
    static JSValue el_get_tabIndex(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || !n->is_element()) return JS_NewInt32(ctx, -1);
        if (const std::string *ti = n->find_attr("tabindex")) {
            char *end = nullptr;
            long v = std::strtol(ti->c_str(), &end, 10);
            if (end != ti->c_str()) return JS_NewInt32(ctx, (int32_t)v);
        }
        if (n->tag == "button" || n->tag == "input" || n->tag == "textarea" ||
            n->tag == "select" || (n->tag == "a" && n->has_attr("href")) ||
            n->get_attr("contenteditable") == "true")
            return JS_NewInt32(ctx, 0);
        return JS_NewInt32(ctx, -1);
    }
    static JSValue el_set_tabIndex(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        int32_t v = -1;
        if (JS_ToInt32(ctx, &v, val) == 0)
            n->set_attr("tabindex", std::to_string(v));
        return JS_UNDEFINED;
    }
    static JSValue el_get_files(JSContext *ctx, JSValueConst this_val) {
        JSValue cur = JS_GetPropertyStr(ctx, this_val, "_ftFiles");
        if (!JS_IsUndefined(cur) && !JS_IsNull(cur)) return cur;
        JS_FreeValue(ctx, cur);
        JSValue arr = JS_NewArray(ctx);
        static const char kItemFn[] = "(function(i){ return (i >= 0 && i < this.length) ? this[i] : null; })";
        JSValue item_fn = JS_Eval(ctx, kItemFn, std::strlen(kItemFn), "<filelist-item>", JS_EVAL_TYPE_GLOBAL);
        JS_SetPropertyStr(ctx, arr, "item", item_fn);
        return arr;
    }
    static JSValue el_set_files(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        JS_SetPropertyStr(ctx, this_val, "_ftFiles", JS_DupValue(ctx, val));
        return JS_UNDEFINED;
    }
    static JSValue el_get_attributes(JSContext *ctx, JSValueConst this_val) {
        auto *self = from_ctx(ctx);
        if (JS_IsUndefined(self->m_attributes_fn)) return JS_NewArray(ctx);
        JSValue arg = JS_DupValue(ctx, this_val);
        JSValue ret = JS_Call(ctx, self->m_attributes_fn, JS_UNDEFINED, 1, &arg);
        JS_FreeValue(ctx, arg);
        return ret;
    }
    static JSValue el_get_dataset(JSContext *ctx, JSValueConst this_val) {
        auto *self = from_ctx(ctx);
        if (JS_IsUndefined(self->m_dataset_fn)) return JS_NewObject(ctx);
        JSValue arg = JS_DupValue(ctx, this_val);
        JSValue ret = JS_Call(ctx, self->m_dataset_fn, JS_UNDEFINED, 1, &arg);
        JS_FreeValue(ctx, arg);
        return ret;
    }
    static JSValue el_get_parentNode(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return (n && n->parent) ? from_ctx(ctx)->wrap_raw(n->parent) : JS_NULL;
    }
    static JSValue el_get_children(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_NewArray(ctx);
        std::vector<DomNode *> kids;
        for (const auto &c : n->children)
            if (c->is_element()) kids.push_back(c.get());
        return from_ctx(ctx)->wrap_node_list(kids);
    }
    static JSValue el_get_childNodes(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_NewArray(ctx);
        std::vector<DomNode *> kids;
        for (const auto &c : n->children) kids.push_back(c.get());
        return from_ctx(ctx)->wrap_node_list(kids);
    }
    static JSValue el_get_firstChild(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || n->children.empty()) return JS_NULL;
        return from_ctx(ctx)->wrap_node(n->children.front());
    }
    static JSValue el_get_lastChild(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || n->children.empty()) return JS_NULL;
        return from_ctx(ctx)->wrap_node(n->children.back());
    }
    static JSValue el_get_firstElementChild(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return n ? from_ctx(ctx)->wrap_raw(n->first_element_child()) : JS_NULL;
    }
    static JSValue el_get_nextSibling(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return n ? from_ctx(ctx)->wrap_raw(n->next_sibling()) : JS_NULL;
    }
    static JSValue el_get_prevSibling(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return n ? from_ctx(ctx)->wrap_raw(n->prev_sibling()) : JS_NULL;
    }
    static JSValue el_get_nextElementSibling(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return n ? from_ctx(ctx)->wrap_raw(n->next_element_sibling()) : JS_NULL;
    }
    static JSValue el_get_prevElementSibling(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        return n ? from_ctx(ctx)->wrap_raw(n->prev_element_sibling()) : JS_NULL;
    }
    static JSValue el_get_nodeValue(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_NULL;
        if (n->is_text() || n->is_comment()) return JS_NewString(ctx, n->text.c_str());
        return JS_NULL;
    }
    static JSValue el_set_nodeValue(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        const char *s = JS_ToCString(ctx, val);
        if (s) {
            if (n->is_text() || n->is_comment()) n->set_text_content(s);
            JS_FreeCString(ctx, s);
        }
        return JS_UNDEFINED;
    }
    static JSValue el_get_content(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        if (n->tag == "template")
            return from_ctx(ctx)->wrap_node(n->get_template_content());
        if (n->tag == "meta")
            return JS_NewString(ctx, n->get_attr("content").c_str());
        return JS_UNDEFINED;
    }
    static JSValue el_set_content(JSContext *ctx, JSValueConst this_val, JSValueConst val) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || n->tag == "template") return JS_UNDEFINED;
        const char *s = JS_ToCString(ctx, val);
        if (s) {
            n->set_attr("content", s);
            JS_FreeCString(ctx, s);
        }
        return JS_UNDEFINED;
    }
    static JSValue el_get_ownerDocument(JSContext *ctx, JSValueConst) {
        return from_ctx(ctx)->get_global_prop("document");
    }
    static JSValue el_get_isConnected(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        auto *self = from_ctx(ctx);
        if (!n || !self->m_doc || !self->m_doc->root()) return JS_NewBool(ctx, false);
        return JS_NewBool(ctx, self->m_doc->root()->contains_node(n.get()));
    }
    static JSValue el_cloneNode(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_NULL;
        bool deep = (argc >= 1 && JS_ToBool(ctx, argv[0]) > 0);
        return from_ctx(ctx)->wrap_node(n->clone_node(deep));
    }
    static JSValue el_contains(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1) return JS_NewBool(ctx, false);
        auto o = unwrap_node(ctx, argv[0]);
        return JS_NewBool(ctx, o ? n->contains_node(o.get()) : false);
    }
    static JSValue el_replaceChild(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto p = unwrap_node(ctx, this_val);
        if (!p || argc < 2) return JS_NULL;
        auto neu = unwrap_node(ctx, argv[0]);
        auto old = unwrap_node(ctx, argv[1]);
        if (!neu || !old) return JS_NULL;
        p->insert_before(neu, old);
        p->remove_child(old);
        return JS_DupValue(ctx, argv[1]);
    }
    static JSValue el_insert_adj_nodes(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, int mode) {
        // mode: 0 = before, 1 = after, 2 = append, 3 = prepend, 4 = replaceWith
        auto self_node = unwrap_node(ctx, this_val);
        auto *eng = from_ctx(ctx);
        if (!self_node || !eng->m_doc) return JS_UNDEFINED;
        DomNode *target_parent = (mode == 2 || mode == 3) ? self_node.get() : self_node->parent;
        if (!target_parent) return JS_UNDEFINED;

        DomNode::Ptr ref = nullptr;
        if (mode == 0 || mode == 4) {
            ref = self_node;
        } else if (mode == 1) {
            DomNode *ns = self_node->next_sibling();
            if (ns) ref = ns->shared_from_this();
        } else if (mode == 3 && !target_parent->children.empty()) {
            ref = target_parent->children.front();
        }

        for (int i = 0; i < argc; ++i) {
            DomNode::Ptr child = unwrap_node(ctx, argv[i]);
            if (!child) {
                const char *s = JS_ToCString(ctx, argv[i]);
                child = eng->m_doc->create_text_node(s ? s : "");
                if (s) JS_FreeCString(ctx, s);
            }
            if (ref) target_parent->insert_before(child, ref);
            else     target_parent->append_child(child);
            if (child->is_element() && child->tag == "link")
                schedule_link_load(ctx, argv[i]);
        }
        if (mode == 4) target_parent->remove_child(self_node);
        return JS_UNDEFINED;
    }
    static JSValue el_closest(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1) return JS_NULL;
        const char *s = JS_ToCString(ctx, argv[0]);
        if (!s) return JS_NULL;
        Selector sel;
        bool ok = parse_selector(s, sel);
        JS_FreeCString(ctx, s);
        if (!ok) return JS_NULL;
        for (DomNode *cur = n.get(); cur; cur = cur->parent) {
            if (cur->is_element() && match_selector(cur, sel))
                return from_ctx(ctx)->wrap_raw(cur);
        }
        return JS_NULL;
    }
    static JSValue el_matches(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || !n->is_element() || argc < 1) return JS_NewBool(ctx, false);
        const char *s = JS_ToCString(ctx, argv[0]);
        if (!s) return JS_NewBool(ctx, false);
        Selector sel;
        bool ok = parse_selector(s, sel);
        JS_FreeCString(ctx, s);
        return JS_NewBool(ctx, ok && match_selector(n.get(), sel));
    }
    static JSValue el_getRootNode(JSContext *ctx, JSValueConst this_val, int, JSValueConst *) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_NULL;
        DomNode *cur = n.get();
        while (cur->parent) cur = cur->parent;
        if (cur->is_doc()) return from_ctx(ctx)->get_global_prop("document");
        return from_ctx(ctx)->wrap_raw(cur);
    }
    static JSValue el_get_style(JSContext *ctx, JSValueConst this_val) {
        auto *self = from_ctx(ctx);
        if (JS_IsUndefined(self->m_style_proxy_fn)) return JS_NewObject(ctx);
        JSValue arg = JS_DupValue(ctx, this_val);
        JSValue ret = JS_Call(ctx, self->m_style_proxy_fn, JS_UNDEFINED, 1, &arg);
        JS_FreeValue(ctx, arg);
        return ret;
    }
    static JSValue el_get_classList(JSContext *ctx, JSValueConst this_val) {
        auto *self = from_ctx(ctx);
        if (JS_IsUndefined(self->m_classlist_fn)) return JS_NewObject(ctx);
        JSValue arg = JS_DupValue(ctx, this_val);
        JSValue ret = JS_Call(ctx, self->m_classlist_fn, JS_UNDEFINED, 1, &arg);
        JS_FreeValue(ctx, arg);
        return ret;
    }

    static JSValue el_getStyleProp(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1) return JS_NewString(ctx, "");
        const char *p = JS_ToCString(ctx, argv[0]);
        std::string v = p ? n->get_inline_style(p) : "";
        if (p) JS_FreeCString(ctx, p);
        return JS_NewString(ctx, v.c_str());
    }
    static JSValue el_setStyleProp(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 2) return JS_UNDEFINED;
        const char *p = JS_ToCString(ctx, argv[0]);
        const char *v = JS_ToCString(ctx, argv[1]);
        if (p && v) n->set_inline_style(p, v);
        if (p) JS_FreeCString(ctx, p);
        if (v) JS_FreeCString(ctx, v);
        return JS_UNDEFINED;
    }
    static JSValue el_clAdd(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1) return JS_UNDEFINED;
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) { n->add_class(s); JS_FreeCString(ctx, s); }
        return JS_UNDEFINED;
    }
    static JSValue el_clRemove(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1) return JS_UNDEFINED;
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) { n->remove_class(s); JS_FreeCString(ctx, s); }
        return JS_UNDEFINED;
    }
    static JSValue el_clToggle(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1) return JS_NewBool(ctx, false);
        const char *s = JS_ToCString(ctx, argv[0]);
        bool r = s ? n->toggle_class(s) : false;
        if (s) JS_FreeCString(ctx, s);
        return JS_NewBool(ctx, r);
    }
    static JSValue el_clContains(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1) return JS_NewBool(ctx, false);
        const char *s = JS_ToCString(ctx, argv[0]);
        bool r = s ? n->has_class(s) : false;
        if (s) JS_FreeCString(ctx, s);
        return JS_NewBool(ctx, r);
    }

    static JSValue el_getAttribute(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1) return JS_NULL;
        const char *k = JS_ToCString(ctx, argv[0]);
        if (!k) return JS_NULL;
        const std::string *v = n->find_attr(k);
        JS_FreeCString(ctx, k);
        return v ? JS_NewString(ctx, v->c_str()) : JS_NULL;
    }
    static JSValue el_setAttribute(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 2) return JS_UNDEFINED;
        const char *k = JS_ToCString(ctx, argv[0]);
        const char *v = JS_ToCString(ctx, argv[1]);
        if (k && v) n->set_attr(k, v);
        if (k) JS_FreeCString(ctx, k);
        if (v) JS_FreeCString(ctx, v);
        return JS_UNDEFINED;
    }
    static JSValue el_removeAttribute(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1) return JS_UNDEFINED;
        const char *k = JS_ToCString(ctx, argv[0]);
        if (k) { n->remove_attr(k); JS_FreeCString(ctx, k); }
        return JS_UNDEFINED;
    }
    static JSValue el_removeAttributeNS(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 2) return JS_UNDEFINED;
        const char *k = JS_ToCString(ctx, argv[1]);
        if (k) { n->remove_attr(k); JS_FreeCString(ctx, k); }
        return JS_UNDEFINED;
    }
    static JSValue el_getAttributeNames(JSContext *ctx, JSValueConst this_val, int, JSValueConst *) {
        auto n = unwrap_node(ctx, this_val);
        JSValue arr = JS_NewArray(ctx);
        if (!n) return arr;
        for (uint32_t i = 0; i < (uint32_t)n->attrs.size(); ++i)
            JS_SetPropertyUint32(ctx, arr, i, JS_NewString(ctx, n->attrs[i].first.c_str()));
        return arr;
    }
    static JSValue el_removeAttributeNode(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1 || !JS_IsObject(argv[0])) return JS_NULL;
        JSValue nv = JS_GetPropertyStr(ctx, argv[0], "name");
        const char *k = JS_ToCString(ctx, nv);
        if (k && *k) n->remove_attr(k);
        if (k) JS_FreeCString(ctx, k);
        JS_FreeValue(ctx, nv);
        return JS_DupValue(ctx, argv[0]);
    }
    static JSValue el_getAttributeNode(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1) return JS_NULL;
        const char *k = JS_ToCString(ctx, argv[0]);
        if (!k) return JS_NULL;
        const std::string *v = n->find_attr(k);
        std::string key = k;
        JS_FreeCString(ctx, k);
        if (!v) return JS_NULL;
        JSValue attr = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, attr, "name", JS_NewString(ctx, key.c_str()));
        JS_SetPropertyStr(ctx, attr, "localName", JS_NewString(ctx, key.c_str()));
        JS_SetPropertyStr(ctx, attr, "nodeName", JS_NewString(ctx, key.c_str()));
        JS_SetPropertyStr(ctx, attr, "value", JS_NewString(ctx, v->c_str()));
        JS_SetPropertyStr(ctx, attr, "nodeValue", JS_NewString(ctx, v->c_str()));
        JS_SetPropertyStr(ctx, attr, "nodeType", JS_NewInt32(ctx, 2));
        JS_SetPropertyStr(ctx, attr, "specified", JS_NewBool(ctx, true));
        JS_SetPropertyStr(ctx, attr, "ownerElement", JS_DupValue(ctx, this_val));
        return attr;
    }
    static JSValue el_setAttributeNode(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1 || !JS_IsObject(argv[0])) return JS_NULL;
        JSValue nv = JS_GetPropertyStr(ctx, argv[0], "name");
        JSValue vv = JS_GetPropertyStr(ctx, argv[0], "value");
        const char *k = JS_ToCString(ctx, nv);
        const char *v = JS_ToCString(ctx, vv);
        if (k && *k) n->set_attr(k, v ? v : "");
        if (k) JS_FreeCString(ctx, k);
        if (v) JS_FreeCString(ctx, v);
        JS_FreeValue(ctx, nv);
        JS_FreeValue(ctx, vv);
        return JS_NULL;
    }
    static JSValue el_hasAttribute(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1) return JS_NewBool(ctx, false);
        const char *k = JS_ToCString(ctx, argv[0]);
        bool has = k ? n->has_attr(k) : false;
        if (k) JS_FreeCString(ctx, k);
        return JS_NewBool(ctx, has);
    }
    static JSValue el_toggleAttribute(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1) return JS_NewBool(ctx, false);
        const char *k = JS_ToCString(ctx, argv[0]);
        if (!k) return JS_NewBool(ctx, false);
        bool result = false;
        if (argc >= 2 && !JS_IsUndefined(argv[1])) {
            bool force = JS_ToBool(ctx, argv[1]) > 0;
            if (force) { n->set_attr(k, ""); result = true; }
            else       { n->remove_attr(k);  result = false; }
        } else {
            if (n->has_attr(k)) { n->remove_attr(k); result = false; }
            else                { n->set_attr(k, ""); result = true; }
        }
        JS_FreeCString(ctx, k);
        return JS_NewBool(ctx, result);
    }
    static JSValue el_setAttributeNS(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 3) return JS_UNDEFINED;
        const char *k = JS_ToCString(ctx, argv[1]);
        const char *v = JS_ToCString(ctx, argv[2]);
        if (k && v) n->set_attr(k, v);
        if (k) JS_FreeCString(ctx, k);
        if (v) JS_FreeCString(ctx, v);
        return JS_UNDEFINED;
    }
    static void schedule_link_load(JSContext *ctx, JSValueConst link_val) {
        auto *self = from_ctx(ctx);
        static const char kLinkLoad[] = "(function(el){ return function(){ el.dispatchEvent(new Event('load')); }; })";
        JSValue mk = JS_Eval(ctx, kLinkLoad, std::strlen(kLinkLoad), "<link-load>", JS_EVAL_TYPE_GLOBAL);
        if (!JS_IsException(mk)) {
            JSValue arg = link_val;
            JSValue thunk = JS_Call(ctx, mk, JS_UNDEFINED, 1, &arg);
            JS_FreeValue(ctx, mk);
            if (!JS_IsException(thunk)) {
                self->enqueue_task_value(thunk);
            } else {
                JS_FreeValue(ctx, thunk);
            }
        } else {
            JS_FreeValue(ctx, mk);
        }
    }
    static JSValue el_appendChild(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto p = unwrap_node(ctx, this_val);
        if (!p || argc < 1) return JS_NULL;
        auto c = unwrap_node(ctx, argv[0]);
        if (!c) return JS_NULL;
        p->append_child(c);
        // Resolve dynamically inserted <link> preloaders cleanly
        if (c->is_element() && c->tag == "link")
            schedule_link_load(ctx, argv[0]);
        return JS_DupValue(ctx, argv[0]);
    }
    static JSValue el_insertBefore(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto p = unwrap_node(ctx, this_val);
        if (!p || argc < 1) return JS_NULL;
        auto c = unwrap_node(ctx, argv[0]);
        auto ref = (argc >= 2 && !JS_IsNull(argv[1]) && !JS_IsUndefined(argv[1]))
                       ? unwrap_node(ctx, argv[1]) : nullptr;
        if (!c) return JS_NULL;
        p->insert_before(c, ref);
        if (c->is_element() && c->tag == "link")
            schedule_link_load(ctx, argv[0]);
        return JS_DupValue(ctx, argv[0]);
    }
    static JSValue el_removeChild(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto p = unwrap_node(ctx, this_val);
        if (!p || argc < 1) return JS_NULL;
        auto c = unwrap_node(ctx, argv[0]);
        if (!c) return JS_NULL;
        p->remove_child(c);
        return JS_DupValue(ctx, argv[0]);
    }
    static JSValue el_remove(JSContext *ctx, JSValueConst this_val, int, JSValueConst *) {
        auto n = unwrap_node(ctx, this_val);
        if (n && n->parent) n->parent->remove_child(n);
        return JS_UNDEFINED;
    }
    static JSValue el_querySelector(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1) return JS_NULL;
        const char *s = JS_ToCString(ctx, argv[0]);
        if (!s) return JS_NULL;
        auto *self = from_ctx(ctx);
        auto t0 = self->m_perf_enabled ? Clock::now() : Clock::time_point{};
        DomNode *hit = n->query_selector(s);
        if (self->m_perf_enabled) {
            double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
            ++self->m_perf_stats.qs_calls;
            self->m_perf_stats.qs_ms += ms;
            if (ms > self->m_perf_stats.qs_max_ms) self->m_perf_stats.qs_max_ms = ms;
        }
        JS_FreeCString(ctx, s);
        return self->wrap_raw(hit);
    }
    static JSValue el_querySelectorAll(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1) return JS_NewArray(ctx);
        const char *s = JS_ToCString(ctx, argv[0]);
        if (!s) return JS_NewArray(ctx);
        auto *self = from_ctx(ctx);
        auto t0 = self->m_perf_enabled ? Clock::now() : Clock::time_point{};
        auto hits = n->query_selector_all(s);
        if (self->m_perf_enabled) {
            double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
            ++self->m_perf_stats.qs_calls;
            self->m_perf_stats.qs_ms += ms;
            if (ms > self->m_perf_stats.qs_max_ms) self->m_perf_stats.qs_max_ms = ms;
        }
        JS_FreeCString(ctx, s);
        return self->wrap_node_list(hits);
    }
    static JSValue el_getElementsByTagName(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1) return JS_NewArray(ctx);
        const char *s = JS_ToCString(ctx, argv[0]);
        if (!s) return JS_NewArray(ctx);
        std::string low = s;
        for (char &c : low) c = (char)std::tolower((unsigned char)c);
        JS_FreeCString(ctx, s);
        std::vector<DomNode *> out;
        n->get_elements_by_tag_name(low, out);
        return from_ctx(ctx)->wrap_node_list(out);
    }
    static JSValue el_getElementsByClassName(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1) return JS_NewArray(ctx);
        const char *s = JS_ToCString(ctx, argv[0]);
        if (!s) return JS_NewArray(ctx);
        std::vector<DomNode *> out;
        n->get_elements_by_class_name(s, out);
        JS_FreeCString(ctx, s);
        return from_ctx(ctx)->wrap_node_list(out);
    }
    static JSValue el_addEventListener(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 2) return JS_UNDEFINED;
        const char *t = JS_ToCString(ctx, argv[0]);
        if (t) {
            from_ctx(ctx)->add_listener(n->uid, this_val, t, argv[1], argc, argv);
            JS_FreeCString(ctx, t);
        }
        return JS_UNDEFINED;
    }
    static JSValue el_removeEventListener(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 2) return JS_UNDEFINED;
        const char *t = JS_ToCString(ctx, argv[0]);
        if (t) {
            from_ctx(ctx)->remove_listener(n->uid, t, argv[1], argc, argv);
            JS_FreeCString(ctx, t);
        }
        return JS_UNDEFINED;
    }
    static JSValue el_dispatchEvent(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1 || !JS_IsObject(argv[0])) return JS_NewBool(ctx, true);
        bool prevented = from_ctx(ctx)->dispatch_event_impl(
            n.get(), n->uid, JS_DupValue(ctx, this_val), argv[0], /*is_trusted=*/false);
        return JS_NewBool(ctx, !prevented);
    }
    static JSValue doc_dispatchEvent(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        if (argc < 1 || !JS_IsObject(argv[0])) return JS_NewBool(ctx, true);
        bool prevented = from_ctx(ctx)->dispatch_event_impl(
            nullptr, kDocTargetId, JS_DupValue(ctx, this_val), argv[0], /*is_trusted=*/false);
        return JS_NewBool(ctx, !prevented);
    }
    static JSValue win_dispatchEvent(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        if (argc < 1 || !JS_IsObject(argv[0])) return JS_NewBool(ctx, true);
        bool prevented = from_ctx(ctx)->dispatch_event_impl(
            nullptr, kWinTargetId, JS_DupValue(ctx, this_val), argv[0], /*is_trusted=*/false);
        return JS_NewBool(ctx, !prevented);
    }
    static JSValue el_click(JSContext *ctx, JSValueConst this_val, int, JSValueConst *) {
        auto n = unwrap_node(ctx, this_val);
        if (!n) return JS_UNDEFINED;
        if (n->is_element() && n->has_attr("disabled")) return JS_UNDEFINED;
        auto *self = from_ctx(ctx);
        bool prevented = self->dispatch_event(n.get(), "click");
        if (!prevented && n->is_element()) {
            std::string type = n->get_attr("type");
            for (char &c : type) c = (char)std::tolower((unsigned char)c);
            if (n->tag == "input" && type == "file") {
                if (self->m_cb.on_file_dialog) {
                    bool multiple = n->has_attr("multiple");
                    std::string accept = n->get_attr("accept");
                    bool was_armed = self->m_deadline_armed;
                    self->m_deadline_armed = false;
                    std::vector<std::string> paths = self->m_cb.on_file_dialog(multiple, accept);
                    if (was_armed) self->arm_deadline(2000);
                    if (!paths.empty()) {
                        JSValue file_ctor = self->get_global_prop("File");
                        JSValue files_arr = JS_NewArray(ctx);
                        uint32_t out_idx = 0;
                        std::string first_name;
                        for (const std::string &path : paths) {
                            std::ifstream f(path, std::ios::binary);
                            if (!f) continue;
                            std::string bytes((std::istreambuf_iterator<char>(f)),
                                               std::istreambuf_iterator<char>());
                            size_t slash = path.find_last_of("/\\");
                            std::string fname = (slash == std::string::npos) ? path : path.substr(slash + 1);
                            if (first_name.empty()) first_name = fname;
                            std::string mime = guess_mime_type(fname);

                            JSValue ab = JS_NewArrayBufferCopy(
                                ctx, reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size());
                            JSValue parts = JS_NewArray(ctx);
                            JS_SetPropertyUint32(ctx, parts, 0, ab);
                            JSValue opts = JS_NewObject(ctx);
                            JS_SetPropertyStr(ctx, opts, "type", JS_NewString(ctx, mime.c_str()));
                            JSValue argv[3] = { parts, JS_NewString(ctx, fname.c_str()), opts };
                            JSValue file_obj = JS_CallConstructor(ctx, file_ctor, 3, argv);
                            JS_FreeValue(ctx, argv[0]);
                            JS_FreeValue(ctx, argv[1]);
                            JS_FreeValue(ctx, argv[2]);
                            if (!JS_IsException(file_obj)) {
                                JS_SetPropertyUint32(ctx, files_arr, out_idx++, file_obj);
                            } else {
                                self->emit_console(ConsoleLevel::Error, self->format_exception());
                                JS_FreeValue(ctx, file_obj);
                            }
                        }
                        JS_FreeValue(ctx, file_ctor);
                        if (out_idx > 0) {
                            static const char kItemFn[] =
                                "(function(i){ return (i >= 0 && i < this.length) ? this[i] : null; })";
                            JSValue item_fn = JS_Eval(ctx, kItemFn, std::strlen(kItemFn),
                                                      "<filelist-item>", JS_EVAL_TYPE_GLOBAL);
                            JS_SetPropertyStr(ctx, files_arr, "item", item_fn);
                            JS_SetPropertyStr(ctx, this_val, "_ftFiles", files_arr);
                            n->set_current_value("C:\\fakepath\\" + first_name);
                            self->dispatch_event(n.get(), "input");
                            self->dispatch_event(n.get(), "change");
                        } else {
                            JS_FreeValue(ctx, files_arr);
                        }
                    }
                }
                return JS_UNDEFINED;
            }
            bool is_submit = (n->tag == "button" && (type.empty() || type == "submit")) ||
                             (n->tag == "input" && type == "submit");
            if (is_submit) {
                if (DomNode *form = n->closest_tag("form"))
                    self->dispatch_event(form, "submit");
            }
        }
        return JS_UNDEFINED;
    }
    static JSValue el_requestSubmit(JSContext *ctx, JSValueConst this_val, int, JSValueConst *) {
        auto n = unwrap_node(ctx, this_val);
        if (n) from_ctx(ctx)->dispatch_event(n.get(), "submit");
        return JS_UNDEFINED;
    }
    static JSValue el_focus(JSContext *ctx, JSValueConst this_val, int, JSValueConst *) {
        auto n = unwrap_node(ctx, this_val);
        auto *self = from_ctx(ctx);
        if (!n || !n->is_element()) return JS_UNDEFINED;
        auto prev = self->m_active_element.lock();
        if (prev.get() == n.get()) return JS_UNDEFINED;
        self->m_active_element = n;
        if (prev) {
            JSValue bev = self->create_dom_event("blur", false, false);
            self->dispatch_event_impl(prev.get(), prev->uid, self->wrap_node(prev), bev, false);
            JS_FreeValue(ctx, bev);
            JSValue foev = self->create_dom_event("focusout", true, false);
            self->dispatch_event_impl(prev.get(), prev->uid, self->wrap_node(prev), foev, false);
            JS_FreeValue(ctx, foev);
        }
        JSValue fev = self->create_dom_event("focus", false, false);
        self->dispatch_event_impl(n.get(), n->uid, self->wrap_node(n), fev, false);
        JS_FreeValue(ctx, fev);
        JSValue fiev = self->create_dom_event("focusin", true, false);
        self->dispatch_event_impl(n.get(), n->uid, self->wrap_node(n), fiev, false);
        JS_FreeValue(ctx, fiev);
        return JS_UNDEFINED;
    }
    static JSValue el_blur(JSContext *ctx, JSValueConst this_val, int, JSValueConst *) {
        auto n = unwrap_node(ctx, this_val);
        auto *self = from_ctx(ctx);
        auto prev = self->m_active_element.lock();
        if (!n || prev.get() != n.get()) return JS_UNDEFINED;
        self->m_active_element.reset();
        JSValue bev = self->create_dom_event("blur", false, false);
        self->dispatch_event_impl(n.get(), n->uid, self->wrap_node(n), bev, false);
        JS_FreeValue(ctx, bev);
        JSValue foev = self->create_dom_event("focusout", true, false);
        self->dispatch_event_impl(n.get(), n->uid, self->wrap_node(n), foev, false);
        JS_FreeValue(ctx, foev);
        return JS_UNDEFINED;
    }
    bool compute_element_rect(const DomNode *n, float &x, float &y, float &w, float &h) const {
        x = y = w = h = 0.0f;
        if (!n || !n->is_element() || !m_doc || !m_doc->root())
            return false;
        if (!m_doc->root()->contains_node(n))
            return false;

        for (const DomNode *cur = n; cur; cur = cur->parent) {
            if (!cur->is_element()) continue;
            if (cur->has_attr("hidden")) return false;
            std::string disp = cur->get_inline_style("display");
            for (char &c : disp) c = (char)std::tolower((unsigned char)c);
            size_t a = 0; while (a < disp.size() && std::isspace((unsigned char)disp[a])) ++a;
            size_t b = disp.size(); while (b > a && std::isspace((unsigned char)disp[b - 1])) --b;
            if (b > a && disp.compare(a, b - a, "none") == 0) return false;
            if (cur->has_class("hidden")) return false;
        }

        float vw = (float)(m_cb.viewport_width ? m_cb.viewport_width() : 1100);
        float vh = (float)(m_cb.viewport_height ? m_cb.viewport_height() : 760);

        if (n->tag == "html") {
            x = 0.0f; y = 0.0f; w = vw; h = vh;
            return true;
        }
        if (n->has_layout_rect) {
            x = n->layout_x; y = n->layout_y; w = n->layout_w; h = n->layout_h;
            return true;
        }
        if (n->tag == "body") {
            x = 0.0f; y = 0.0f; w = vw; h = vh;
            return true;
        }
        // Sensible fallback rects before first PageView layout (or in headless tests)
        if (n->has_attr("data-bits-floating-content-wrapper") ||
            n->get_attr("data-slot") == "dropdown-menu-content" ||
            n->get_attr("role") == "menu") {
            int item_count = 0;
            std::function<void(const DomNode *)> count_items = [&](const DomNode *cur) {
                if (!cur) return;
                if (cur->is_element() && (cur->get_attr("role") == "menuitem" ||
                                          cur->get_attr("data-slot") == "dropdown-menu-item"))
                    ++item_count;
                for (const auto &ch : cur->children) count_items(ch.get());
            };
            count_items(n);
            x = 0.0f; y = 0.0f;
            w = 200.0f;
            h = (float)(std::max(2, item_count) * 34 + 12);
            return true;
        }
        if (n->tag == "button") {
            x = 120.0f; y = std::max(120.0f, vh - 120.0f); w = 32.0f; h = 32.0f;
            return true;
        }
        x = 0.0f; y = 0.0f; w = 120.0f; h = 32.0f;
        return true;
    }

    JSValue make_dom_rect(float x, float y, float w, float h) {
        if (!JS_IsUndefined(m_make_dom_rect_fn)) {
            JSValue args[4] = {
                JS_NewFloat64(m_ctx, x), JS_NewFloat64(m_ctx, y),
                JS_NewFloat64(m_ctx, w), JS_NewFloat64(m_ctx, h)
            };
            JSValue r = JS_Call(m_ctx, m_make_dom_rect_fn, JS_UNDEFINED, 4, args);
            for (JSValue a : args) JS_FreeValue(m_ctx, a);
            if (!JS_IsException(r)) return r;
            JS_FreeValue(m_ctx, r);
        }
        JSValue r = JS_NewObject(m_ctx);
        JS_SetPropertyStr(m_ctx, r, "x", JS_NewFloat64(m_ctx, x));
        JS_SetPropertyStr(m_ctx, r, "y", JS_NewFloat64(m_ctx, y));
        JS_SetPropertyStr(m_ctx, r, "top", JS_NewFloat64(m_ctx, y));
        JS_SetPropertyStr(m_ctx, r, "left", JS_NewFloat64(m_ctx, x));
        JS_SetPropertyStr(m_ctx, r, "right", JS_NewFloat64(m_ctx, x + w));
        JS_SetPropertyStr(m_ctx, r, "bottom", JS_NewFloat64(m_ctx, y + h));
        JS_SetPropertyStr(m_ctx, r, "width", JS_NewFloat64(m_ctx, w));
        JS_SetPropertyStr(m_ctx, r, "height", JS_NewFloat64(m_ctx, h));
        return r;
    }

    static JSValue el_getBoundingClientRect(JSContext *ctx, JSValueConst this_val, int, JSValueConst *) {
        auto *self = from_ctx(ctx);
        auto n = unwrap_node(ctx, this_val);
        float x = 0, y = 0, w = 0, h = 0;
        self->compute_element_rect(n.get(), x, y, w, h);
        return self->make_dom_rect(x, y, w, h);
    }
    static JSValue el_getClientRects(JSContext *ctx, JSValueConst this_val, int, JSValueConst *) {
        auto *self = from_ctx(ctx);
        auto n = unwrap_node(ctx, this_val);
        JSValue arr = JS_NewArray(ctx);
        float x = 0, y = 0, w = 0, h = 0;
        if (self->compute_element_rect(n.get(), x, y, w, h))
            JS_SetPropertyUint32(ctx, arr, 0, self->make_dom_rect(x, y, w, h));
        return arr;
    }
    static JSValue el_get_rect_w(JSContext *ctx, JSValueConst this_val) {
        auto *self = from_ctx(ctx);
        auto n = unwrap_node(ctx, this_val);
        float x = 0, y = 0, w = 0, h = 0;
        self->compute_element_rect(n.get(), x, y, w, h);
        return JS_NewInt32(ctx, (int32_t)std::lround(w));
    }
    static JSValue el_get_rect_h(JSContext *ctx, JSValueConst this_val) {
        auto *self = from_ctx(ctx);
        auto n = unwrap_node(ctx, this_val);
        float x = 0, y = 0, w = 0, h = 0;
        self->compute_element_rect(n.get(), x, y, w, h);
        return JS_NewInt32(ctx, (int32_t)std::lround(h));
    }
    static JSValue el_get_rect_x(JSContext *ctx, JSValueConst this_val) {
        auto *self = from_ctx(ctx);
        auto n = unwrap_node(ctx, this_val);
        float x = 0, y = 0, w = 0, h = 0;
        self->compute_element_rect(n.get(), x, y, w, h);
        return JS_NewInt32(ctx, (int32_t)std::lround(x));
    }
    static JSValue el_get_rect_y(JSContext *ctx, JSValueConst this_val) {
        auto *self = from_ctx(ctx);
        auto n = unwrap_node(ctx, this_val);
        float x = 0, y = 0, w = 0, h = 0;
        self->compute_element_rect(n.get(), x, y, w, h);
        return JS_NewInt32(ctx, (int32_t)std::lround(y));
    }
    static JSValue el_get_offsetParent(JSContext *ctx, JSValueConst this_val) {
        auto *self = from_ctx(ctx);
        auto n = unwrap_node(ctx, this_val);
        float x = 0, y = 0, w = 0, h = 0;
        if (!self->compute_element_rect(n.get(), x, y, w, h)) return JS_NULL;
        if (n->tag == "html" || n->tag == "body") return JS_NULL;
        std::string pos = n->get_inline_style("position");
        for (char &c : pos) c = (char)std::tolower((unsigned char)c);
        if (pos == "fixed" || n->has_attr("data-bits-floating-content-wrapper"))
            return JS_NULL;
        return self->m_doc && self->m_doc->body() ? self->wrap_raw(self->m_doc->body()) : JS_NULL;
    }
    static JSValue el_noop(JSContext *, JSValueConst, int, JSValueConst *) {
        return JS_UNDEFINED;
    }

    static JSValue js_html_element_constructor(JSContext *ctx, JSValueConst new_target,
                                               int, JSValueConst *) {
        auto *self = from_ctx(ctx);
        JSValue obj = JS_UNDEFINED;
        if (JS_IsObject(self->m_custom_constructing)) {
            obj = JS_DupValue(ctx, self->m_custom_constructing);
        } else {
            JSValue tag = JS_GetPropertyStr(ctx, new_target, "__ftCustomTag");
            if (JS_IsString(tag)) {
                const char *name = JS_ToCString(ctx, tag);
                if (name) {
                    if (self->m_doc) obj = self->wrap_node(self->m_doc->create_element(name));
                    JS_FreeCString(ctx, name);
                }
            }
            JS_FreeValue(ctx, tag);
        }
        if (!JS_IsObject(obj)) return JS_UNDEFINED;
        JSValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
        if (JS_IsObject(proto)) JS_SetPrototype(ctx, obj, proto);
        JS_FreeValue(ctx, proto);
        return obj;
    }

    static JSValue js_set_custom_element(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        auto *self = from_ctx(ctx);
        JSValue previous = self->m_custom_constructing;
        self->m_custom_constructing = argc > 0 ? JS_DupValue(ctx, argv[0]) : JS_UNDEFINED;
        return previous;
    }

    void register_classes() {
        if (s_node_class_id == 0)
            JS_NewClassID(m_rt, &s_node_class_id);
        JSClassDef def{};
        def.class_name = "Element";
        def.finalizer = node_finalizer;
        JS_NewClass(m_rt, s_node_class_id, &def);

        // Two-level prototype chain:
        //   element -> dom_proto (element-specific IDL props like disabled/value/checked/open/inert)
        //           -> base_proto (Node.prototype / Element.prototype / HTMLElement.prototype)
        // This matches browser WebIDL inheritance so frameworks (e.g. Svelte 5's get_setters(),
        // which walks Object.getPrototypeOf(el) up to HTMLElement.prototype) discover IDL setters
        // like `disabled` instead of falling back to setAttribute('disabled', 'false').
        JSValue base_proto = JS_NewObject(m_ctx);
        JSValue proto = JS_NewObjectProto(m_ctx, base_proto);
        auto def_gs_on = [&](JSValue target, const char *name,
                             JSValue (*get)(JSContext *, JSValueConst),
                             JSValue (*set)(JSContext *, JSValueConst, JSValueConst) = nullptr) {
            JSAtom atom = JS_NewAtom(m_ctx, name);
            JSCFunctionType gfn{}, sfn{};
            gfn.getter = get;
            sfn.setter = set;
            JSValue gf = get ? JS_NewCFunction2(m_ctx, gfn.generic, name, 0, JS_CFUNC_getter, 0) : JS_UNDEFINED;
            JSValue sf = set ? JS_NewCFunction2(m_ctx, sfn.generic, name, 1, JS_CFUNC_setter, 0) : JS_UNDEFINED;
            JS_DefinePropertyGetSet(m_ctx, target, atom, gf, sf, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
            JS_FreeAtom(m_ctx, atom);
        };
        auto def_base_gs = [&](const char *name,
                               JSValue (*get)(JSContext *, JSValueConst),
                               JSValue (*set)(JSContext *, JSValueConst, JSValueConst) = nullptr) {
            def_gs_on(base_proto, name, get, set);
        };
        auto def_el_gs = [&](const char *name,
                             JSValue (*get)(JSContext *, JSValueConst),
                             JSValue (*set)(JSContext *, JSValueConst, JSValueConst) = nullptr) {
            def_gs_on(proto, name, get, set);
        };

        // Node / Element / HTMLElement core properties on base_proto
        def_base_gs("tagName", el_get_tagName);
        def_base_gs("nodeName", el_get_tagName);
        def_base_gs("nodeType", el_get_nodeType);
        def_base_gs("id", el_get_id, el_set_id);
        def_base_gs("className", el_get_className, el_set_className);
        def_base_gs("textContent", el_get_textContent, el_set_textContent);
        def_base_gs("innerText", el_get_textContent, el_set_textContent);
        def_base_gs("innerHTML", el_get_innerHTML, el_set_innerHTML);
        def_base_gs("outerHTML", el_get_outerHTML);
        def_base_gs("tabIndex", el_get_tabIndex, el_set_tabIndex);
        def_base_gs("clientWidth", el_get_rect_w);
        def_base_gs("clientHeight", el_get_rect_h);
        def_base_gs("offsetWidth", el_get_rect_w);
        def_base_gs("offsetHeight", el_get_rect_h);
        def_base_gs("scrollWidth", el_get_rect_w);
        def_base_gs("scrollHeight", el_get_rect_h);
        def_base_gs("offsetLeft", el_get_rect_x);
        def_base_gs("offsetTop", el_get_rect_y);
        def_base_gs("offsetParent", el_get_offsetParent);
        def_base_gs("attributes", el_get_attributes);
        def_base_gs("dataset", el_get_dataset);
        def_base_gs("parentNode", el_get_parentNode);
        def_base_gs("parentElement", el_get_parentNode);
        def_base_gs("children", el_get_children);
        def_base_gs("childNodes", el_get_childNodes);
        def_base_gs("firstChild", el_get_firstChild);
        def_base_gs("lastChild", el_get_lastChild);
        def_base_gs("firstElementChild", el_get_firstElementChild);
        def_base_gs("nextElementSibling", el_get_nextElementSibling);
        def_base_gs("previousElementSibling", el_get_prevElementSibling);
        def_base_gs("nextSibling", el_get_nextSibling);
        def_base_gs("previousSibling", el_get_prevSibling);
        def_base_gs("nodeValue", el_get_nodeValue, el_set_nodeValue);
        def_base_gs("data", el_get_nodeValue, el_set_nodeValue);
        def_base_gs("ownerDocument", el_get_ownerDocument);
        def_base_gs("isConnected", el_get_isConnected);
        def_base_gs("nonce", el_get_nonce, el_set_nonce);
        def_base_gs("style", el_get_style);
        def_base_gs("classList", el_get_classList);

        // Element-specific IDL properties on dom_proto (below HTMLElement.prototype)
        def_el_gs("value", el_get_value, el_set_value);
        def_el_gs("checked", el_get_checked, el_set_checked);
        def_el_gs("href", el_get_href, el_set_href);
        def_el_gs("src", el_get_src, el_set_src);
        def_el_gs("srcdoc", el_get_srcdoc, el_set_srcdoc);
        def_el_gs("rel", el_get_rel, el_set_rel);
        def_el_gs("type", el_get_type, el_set_type);
        def_el_gs("name", el_get_name, el_set_name);
        def_el_gs("target", el_get_target, el_set_target);
        def_el_gs("disabled", el_get_disabled, el_set_disabled);
        def_el_gs("hidden", el_get_hidden, el_set_hidden);
        def_el_gs("inert", el_get_inert, el_set_inert);
        def_el_gs("open", el_get_open, el_set_open);
        def_el_gs("readOnly", el_get_readOnly, el_set_readOnly);
        def_el_gs("required", el_get_required, el_set_required);
        def_el_gs("selected", el_get_selected, el_set_selected);
        def_el_gs("placeholder", el_get_placeholder, el_set_placeholder);
        def_el_gs("multiple", el_get_multiple, el_set_multiple);
        def_el_gs("accept", el_get_accept, el_set_accept);
        def_el_gs("files", el_get_files, el_set_files);
        def_el_gs("content", el_get_content, el_set_content);
        def_el_gs("sheet", el_get_sheet);

        JS_SetPropertyStr(m_ctx, base_proto, "_getStyle", JS_NewCFunction(m_ctx, el_getStyleProp, "_getStyle", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "_setStyle", JS_NewCFunction(m_ctx, el_setStyleProp, "_setStyle", 2));
        JS_SetPropertyStr(m_ctx, base_proto, "_cssInsertRule", JS_NewCFunction(m_ctx, el_cssInsertRule, "_cssInsertRule", 2));
        JS_SetPropertyStr(m_ctx, base_proto, "_cssDeleteRule", JS_NewCFunction(m_ctx, el_cssDeleteRule, "_cssDeleteRule", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "_cssRuleCount", JS_NewCFunction(m_ctx, el_cssRuleCount, "_cssRuleCount", 0));
        JS_SetPropertyStr(m_ctx, base_proto, "_cssRuleText", JS_NewCFunction(m_ctx, el_cssRuleText, "_cssRuleText", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "_cssReplaceRules", JS_NewCFunction(m_ctx, el_cssReplaceRules, "_cssReplaceRules", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "_clAdd", JS_NewCFunction(m_ctx, el_clAdd, "_clAdd", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "_clRemove", JS_NewCFunction(m_ctx, el_clRemove, "_clRemove", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "_clToggle", JS_NewCFunction(m_ctx, el_clToggle, "_clToggle", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "_clContains", JS_NewCFunction(m_ctx, el_clContains, "_clContains", 1));

        JS_SetPropertyStr(m_ctx, base_proto, "getAttribute", JS_NewCFunction(m_ctx, el_getAttribute, "getAttribute", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "setAttribute", JS_NewCFunction(m_ctx, el_setAttribute, "setAttribute", 2));
        JS_SetPropertyStr(m_ctx, base_proto, "setAttributeNS", JS_NewCFunction(m_ctx, el_setAttributeNS, "setAttributeNS", 3));
        JS_SetPropertyStr(m_ctx, base_proto, "removeAttribute", JS_NewCFunction(m_ctx, el_removeAttribute, "removeAttribute", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "removeAttributeNS", JS_NewCFunction(m_ctx, el_removeAttributeNS, "removeAttributeNS", 2));
        JS_SetPropertyStr(m_ctx, base_proto, "getAttributeNames", JS_NewCFunction(m_ctx, el_getAttributeNames, "getAttributeNames", 0));
        JS_SetPropertyStr(m_ctx, base_proto, "getAttributeNode", JS_NewCFunction(m_ctx, el_getAttributeNode, "getAttributeNode", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "setAttributeNode", JS_NewCFunction(m_ctx, el_setAttributeNode, "setAttributeNode", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "removeAttributeNode", JS_NewCFunction(m_ctx, el_removeAttributeNode, "removeAttributeNode", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "hasAttribute", JS_NewCFunction(m_ctx, el_hasAttribute, "hasAttribute", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "toggleAttribute", JS_NewCFunction(m_ctx, el_toggleAttribute, "toggleAttribute", 2));
        JS_SetPropertyStr(m_ctx, base_proto, "appendChild", JS_NewCFunction(m_ctx, el_appendChild, "appendChild", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "insertBefore", JS_NewCFunction(m_ctx, el_insertBefore, "insertBefore", 2));
        JS_SetPropertyStr(m_ctx, base_proto, "removeChild", JS_NewCFunction(m_ctx, el_removeChild, "removeChild", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "replaceChild", JS_NewCFunction(m_ctx, el_replaceChild, "replaceChild", 2));
        JS_SetPropertyStr(m_ctx, base_proto, "cloneNode", JS_NewCFunction(m_ctx, el_cloneNode, "cloneNode", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "contains", JS_NewCFunction(m_ctx, el_contains, "contains", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "before", JS_NewCFunctionMagic(m_ctx, el_insert_adj_nodes, "before", 1, JS_CFUNC_generic_magic, 0));
        JS_SetPropertyStr(m_ctx, base_proto, "after", JS_NewCFunctionMagic(m_ctx, el_insert_adj_nodes, "after", 1, JS_CFUNC_generic_magic, 1));
        JS_SetPropertyStr(m_ctx, base_proto, "append", JS_NewCFunctionMagic(m_ctx, el_insert_adj_nodes, "append", 1, JS_CFUNC_generic_magic, 2));
        JS_SetPropertyStr(m_ctx, base_proto, "prepend", JS_NewCFunctionMagic(m_ctx, el_insert_adj_nodes, "prepend", 1, JS_CFUNC_generic_magic, 3));
        JS_SetPropertyStr(m_ctx, base_proto, "replaceWith", JS_NewCFunctionMagic(m_ctx, el_insert_adj_nodes, "replaceWith", 1, JS_CFUNC_generic_magic, 4));
        JS_SetPropertyStr(m_ctx, base_proto, "closest", JS_NewCFunction(m_ctx, el_closest, "closest", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "matches", JS_NewCFunction(m_ctx, el_matches, "matches", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "getRootNode", JS_NewCFunction(m_ctx, el_getRootNode, "getRootNode", 0));
        JS_SetPropertyStr(m_ctx, base_proto, "remove", JS_NewCFunction(m_ctx, el_remove, "remove", 0));
        JS_SetPropertyStr(m_ctx, base_proto, "querySelector", JS_NewCFunction(m_ctx, el_querySelector, "querySelector", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "querySelectorAll", JS_NewCFunction(m_ctx, el_querySelectorAll, "querySelectorAll", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "getElementsByTagName", JS_NewCFunction(m_ctx, el_getElementsByTagName, "getElementsByTagName", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "getElementsByClassName", JS_NewCFunction(m_ctx, el_getElementsByClassName, "getElementsByClassName", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "addEventListener", JS_NewCFunction(m_ctx, el_addEventListener, "addEventListener", 2));
        JS_SetPropertyStr(m_ctx, base_proto, "removeEventListener", JS_NewCFunction(m_ctx, el_removeEventListener, "removeEventListener", 2));
        JS_SetPropertyStr(m_ctx, base_proto, "dispatchEvent", JS_NewCFunction(m_ctx, el_dispatchEvent, "dispatchEvent", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "click", JS_NewCFunction(m_ctx, el_click, "click", 0));
        JS_SetPropertyStr(m_ctx, base_proto, "requestSubmit", JS_NewCFunction(m_ctx, el_requestSubmit, "requestSubmit", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "submit", JS_NewCFunction(m_ctx, el_requestSubmit, "submit", 0));
        JS_SetPropertyStr(m_ctx, base_proto, "focus", JS_NewCFunction(m_ctx, el_focus, "focus", 0));
        JS_SetPropertyStr(m_ctx, base_proto, "blur", JS_NewCFunction(m_ctx, el_blur, "blur", 0));
        JS_SetPropertyStr(m_ctx, base_proto, "getBoundingClientRect", JS_NewCFunction(m_ctx, el_getBoundingClientRect, "getBoundingClientRect", 0));
        JS_SetPropertyStr(m_ctx, base_proto, "getClientRects", JS_NewCFunction(m_ctx, el_getClientRects, "getClientRects", 0));
        JS_SetPropertyStr(m_ctx, base_proto, "scrollIntoView", JS_NewCFunction(m_ctx, el_noop, "scrollIntoView", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "scrollTo", JS_NewCFunction(m_ctx, el_noop, "scrollTo", 2));
        JS_SetPropertyStr(m_ctx, base_proto, "scrollBy", JS_NewCFunction(m_ctx, el_noop, "scrollBy", 2));
        JS_SetPropertyStr(m_ctx, base_proto, "setPointerCapture", JS_NewCFunction(m_ctx, el_noop, "setPointerCapture", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "releasePointerCapture", JS_NewCFunction(m_ctx, el_noop, "releasePointerCapture", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "hasPointerCapture", JS_NewCFunction(m_ctx, [](JSContext *, JSValueConst, int, JSValueConst *) { return JS_FALSE; }, "hasPointerCapture", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "checkVisibility", JS_NewCFunction(m_ctx, [](JSContext *, JSValueConst, int, JSValueConst *) { return JS_TRUE; }, "checkVisibility", 1));
        JS_SetPropertyStr(m_ctx, base_proto, "scrollTop", JS_NewInt32(m_ctx, 0));
        JS_SetPropertyStr(m_ctx, base_proto, "scrollLeft", JS_NewInt32(m_ctx, 0));

        JS_SetClassProto(m_ctx, s_node_class_id, proto);
        JS_FreeValue(m_ctx, base_proto);

        // Build JS Proxy factory for element.style
        const char *proxy_src = R"JS(
            (function(el) {
                return new Proxy({}, {
                    get: function(_, prop) {
                        if (prop === 'cssText') return el.getAttribute('style') || '';
                        if (prop === 'setProperty') return function(k, v){ el._setStyle(String(k), String(v)); };
                        if (prop === 'getPropertyValue') return function(k){ return el._getStyle(String(k)); };
                        if (prop === 'removeProperty') return function(k){ el._setStyle(String(k), ''); };
                        if (typeof prop === 'string') return el._getStyle(prop);
                        return undefined;
                    },
                    set: function(_, prop, val) {
                        if (prop === 'cssText') { el.setAttribute('style', val == null ? '' : String(val)); return true; }
                        if (typeof prop === 'string') el._setStyle(prop, val == null ? '' : String(val));
                        return true;
                    }
                });
            })
        )JS";
        m_style_proxy_fn = JS_Eval(m_ctx, proxy_src, std::strlen(proxy_src), "<style-proxy>", JS_EVAL_TYPE_GLOBAL);
    }

    // -----------------------------------------------------------------------
    // Global Web APIs (console, document, window, timers, fetch, storage)
    // -----------------------------------------------------------------------
    static JSValue console_fn(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv, int magic) {
        std::string msg;
        for (int i = 0; i < argc; ++i) {
            if (i > 0) msg += ' ';
            const char *s = JS_ToCString(ctx, argv[i]);
            if (s) { msg += s; JS_FreeCString(ctx, s); }
            if (JS_IsObject(argv[i])) {
                JSValue st = JS_GetPropertyStr(ctx, argv[i], "stack");
                if (JS_IsString(st)) {
                    const char *ss = JS_ToCString(ctx, st);
                    if (ss && ss[0]) { msg += "\n"; msg += ss; }
                    if (ss) JS_FreeCString(ctx, ss);
                }
                JS_FreeValue(ctx, st);
            }
        }
        from_ctx(ctx)->emit_console((ConsoleLevel)magic, msg);
        return JS_UNDEFINED;
    }

    static JSValue doc_getElementById(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        auto *self = from_ctx(ctx);
        if (!self->m_doc || argc < 1) return JS_NULL;
        const char *id = JS_ToCString(ctx, argv[0]);
        if (!id) return JS_NULL;
        DomNode *hit = self->m_doc->get_element_by_id(id);
        JS_FreeCString(ctx, id);
        return self->wrap_raw(hit);
    }
    static JSValue doc_querySelector(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        auto *self = from_ctx(ctx);
        if (!self->m_doc || argc < 1) return JS_NULL;
        const char *s = JS_ToCString(ctx, argv[0]);
        if (!s) return JS_NULL;
        DomNode *hit = self->m_doc->query_selector(s);
        JS_FreeCString(ctx, s);
        return self->wrap_raw(hit);
    }
    static JSValue doc_querySelectorAll(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        auto *self = from_ctx(ctx);
        if (!self->m_doc || argc < 1) return JS_NewArray(ctx);
        const char *s = JS_ToCString(ctx, argv[0]);
        if (!s) return JS_NewArray(ctx);
        auto hits = self->m_doc->query_selector_all(s);
        JS_FreeCString(ctx, s);
        return self->wrap_node_list(hits);
    }
    static JSValue doc_getElementsByTagName(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        auto *self = from_ctx(ctx);
        if (!self->m_doc || !self->m_doc->root() || argc < 1) return JS_NewArray(ctx);
        const char *s = JS_ToCString(ctx, argv[0]);
        if (!s) return JS_NewArray(ctx);
        std::string low = s;
        for (char &c : low) c = (char)std::tolower((unsigned char)c);
        JS_FreeCString(ctx, s);
        std::vector<DomNode *> out;
        self->m_doc->root()->get_elements_by_tag_name(low, out);
        return self->wrap_node_list(out);
    }
    static JSValue doc_getElementsByClassName(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        auto *self = from_ctx(ctx);
        if (!self->m_doc || !self->m_doc->root() || argc < 1) return JS_NewArray(ctx);
        const char *s = JS_ToCString(ctx, argv[0]);
        if (!s) return JS_NewArray(ctx);
        std::vector<DomNode *> out;
        self->m_doc->root()->get_elements_by_class_name(s, out);
        JS_FreeCString(ctx, s);
        return self->wrap_node_list(out);
    }
    static JSValue doc_createElement(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        auto *self = from_ctx(ctx);
        if (!self->m_doc || argc < 1) return JS_NULL;
        const char *tag = JS_ToCString(ctx, argv[0]);
        if (!tag) return JS_NULL;
        auto node = self->m_doc->create_element(tag);
        JS_FreeCString(ctx, tag);
        return self->wrap_node(node);
    }
    static JSValue js_image_constructor(JSContext *ctx, JSValueConst new_target,
                                        int argc, JSValueConst *argv) {
        auto *self = from_ctx(ctx);
        if (!self->m_doc) return JS_NULL;
        auto node = self->m_doc->create_element("img");
        JSValue obj = self->wrap_node(node);
        if (JS_IsException(obj)) return obj;

        JSValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
        if (JS_IsObject(proto)) JS_SetPrototype(ctx, obj, proto);
        JS_FreeValue(ctx, proto);

        const char *attrs[] = { "width", "height" };
        for (int i = 0; i < 2 && i < argc; ++i) {
            if (JS_IsUndefined(argv[i])) continue;
            const char *value = JS_ToCString(ctx, argv[i]);
            if (value) {
                node->set_attr(attrs[i], value);
                JS_FreeCString(ctx, value);
            }
        }
        return obj;
    }

    static JSValue doc_createTextNode(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        auto *self = from_ctx(ctx);
        if (!self->m_doc) return JS_NULL;
        const char *txt = (argc >= 1) ? JS_ToCString(ctx, argv[0]) : nullptr;
        auto node = self->m_doc->create_text_node(txt ? txt : "");
        if (txt) JS_FreeCString(ctx, txt);
        return self->wrap_node(node);
    }
    static JSValue doc_createComment(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        auto *self = from_ctx(ctx);
        if (!self->m_doc) return JS_NULL;
        const char *txt = (argc >= 1) ? JS_ToCString(ctx, argv[0]) : nullptr;
        auto node = self->m_doc->create_comment(txt ? txt : "");
        if (txt) JS_FreeCString(ctx, txt);
        return self->wrap_node(node);
    }
    static JSValue doc_createDocumentFragment(JSContext *ctx, JSValueConst, int, JSValueConst *) {
        auto *self = from_ctx(ctx);
        if (!self->m_doc) return JS_NULL;
        return self->wrap_node(self->m_doc->create_document_fragment());
    }
    static JSValue doc_createElementNS(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        auto *self = from_ctx(ctx);
        if (!self->m_doc || argc < 2) return JS_NULL;
        const char *tag = JS_ToCString(ctx, argv[1]);
        if (!tag) return JS_NULL;
        auto node = self->m_doc->create_element(tag);
        JS_FreeCString(ctx, tag);
        return self->wrap_node(node);
    }
    static JSValue doc_importNode(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        if (argc < 1) return JS_NULL;
        auto n = unwrap_node(ctx, argv[0]);
        if (!n) return JS_NULL;
        bool deep = (argc >= 2 && JS_ToBool(ctx, argv[1]) > 0);
        return from_ctx(ctx)->wrap_node(n->clone_node(deep));
    }
    static JSValue doc_get_currentScript(JSContext *ctx, JSValueConst) {
        auto *self = from_ctx(ctx);
        return self->wrap_raw(self->m_current_script);
    }
    static JSValue js_resolve_url_native(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        if (argc < 1) return JS_NewString(ctx, "");
        const char *ref = JS_ToCString(ctx, argv[0]);
        const char *base = (argc >= 2 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1]))
                               ? JS_ToCString(ctx, argv[1]) : nullptr;
        std::string res = base ? resolve_url(base, ref ? ref : "") : (ref ? std::string(ref) : "");
        if (ref) JS_FreeCString(ctx, ref);
        if (base) JS_FreeCString(ctx, base);
        Url u;
        JSValue obj = JS_NewObject(ctx);
        if (parse_url(res, u)) {
            JS_SetPropertyStr(ctx, obj, "ok", JS_NewBool(ctx, true));
            JS_SetPropertyStr(ctx, obj, "href", JS_NewString(ctx, u.href().c_str()));
            JS_SetPropertyStr(ctx, obj, "origin", JS_NewString(ctx, u.origin().c_str()));
            JS_SetPropertyStr(ctx, obj, "protocol", JS_NewString(ctx, (u.scheme + ":").c_str()));
            JS_SetPropertyStr(ctx, obj, "host", JS_NewString(ctx, u.hostport().c_str()));
            JS_SetPropertyStr(ctx, obj, "hostname", JS_NewString(ctx, u.host.c_str()));
            JS_SetPropertyStr(ctx, obj, "port", JS_NewString(ctx, u.port > 0 ? std::to_string(u.port).c_str() : ""));
            JS_SetPropertyStr(ctx, obj, "pathname", JS_NewString(ctx, u.pathname().c_str()));
            JS_SetPropertyStr(ctx, obj, "search", JS_NewString(ctx, u.search().c_str()));
            JS_SetPropertyStr(ctx, obj, "hash", JS_NewString(ctx, u.hash().c_str()));
        } else {
            JS_SetPropertyStr(ctx, obj, "ok", JS_NewBool(ctx, false));
        }
        return obj;
    }
    static JSValue js_perf_now(JSContext *ctx, JSValueConst, int, JSValueConst *) {
        return JS_NewFloat64(ctx, perf_now_ms());
    }
    static JSValue doc_get_activeElement(JSContext *ctx, JSValueConst) {
        auto *self = from_ctx(ctx);
        if (auto ae = self->m_active_element.lock()) {
            if (self->m_doc && self->m_doc->root() && self->m_doc->root()->contains_node(ae.get()))
                return self->wrap_node(ae);
        }
        return (self->m_doc && self->m_doc->body()) ? self->wrap_raw(self->m_doc->body()) : JS_NULL;
    }
    static JSValue doc_get_title(JSContext *ctx, JSValueConst) {
        auto *self = from_ctx(ctx);
        return JS_NewString(ctx, self->m_doc ? self->m_doc->title().c_str() : "");
    }
    static JSValue doc_set_title(JSContext *ctx, JSValueConst, JSValueConst val) {
        auto *self = from_ctx(ctx);
        if (!self->m_doc) return JS_UNDEFINED;
        const char *s = JS_ToCString(ctx, val);
        if (s) { self->m_doc->set_title(s); JS_FreeCString(ctx, s); }
        return JS_UNDEFINED;
    }
    static JSValue doc_get_cookie(JSContext *ctx, JSValueConst) {
        auto *self = from_ctx(ctx);
        if (self->m_cb.on_get_cookies && self->m_doc && !self->m_doc->url.empty()) {
            std::string c = self->m_cb.on_get_cookies(self->m_doc->url);
            return JS_NewString(ctx, c.c_str());
        }
        std::string out;
        for (const auto &kv : self->m_mem_cookies) {
            if (!out.empty()) out += "; ";
            out += kv.first + "=" + kv.second;
        }
        return JS_NewString(ctx, out.c_str());
    }
    static JSValue doc_set_cookie(JSContext *ctx, JSValueConst, JSValueConst val) {
        auto *self = from_ctx(ctx);
        const char *s = JS_ToCString(ctx, val);
        if (!s) return JS_UNDEFINED;
        std::string raw(s);
        JS_FreeCString(ctx, s);
        if (self->m_cb.on_set_cookie && self->m_doc && !self->m_doc->url.empty()) {
            self->m_cb.on_set_cookie(self->m_doc->url, raw);
            return JS_UNDEFINED;
        }
        // Fallback in-memory cookie jar (e.g. headless tests without NetClient)
        size_t semi = raw.find(';');
        std::string pair = (semi == std::string::npos) ? raw : raw.substr(0, semi);
        size_t eq = pair.find('=');
        if (eq != std::string::npos) {
            auto trim_s = [](std::string x) {
                size_t a = 0; while (a < x.size() && std::isspace((unsigned char)x[a])) ++a;
                size_t b = x.size(); while (b > a && std::isspace((unsigned char)x[b - 1])) --b;
                return x.substr(a, b - a);
            };
            std::string k = trim_s(pair.substr(0, eq));
            std::string v = trim_s(pair.substr(eq + 1));
            std::string low = raw;
            for (char &c : low) c = (char)std::tolower((unsigned char)c);
            bool erase = (low.find("max-age=0") != std::string::npos ||
                          low.find("max-age=-") != std::string::npos ||
                          low.find("1970") != std::string::npos);
            if (!k.empty()) {
                if (erase) self->m_mem_cookies.erase(k);
                else self->m_mem_cookies[k] = v;
            }
        }
        return JS_UNDEFINED;
    }
    static JSValue doc_get_body(JSContext *ctx, JSValueConst) {
        auto *self = from_ctx(ctx);
        return self->m_doc ? self->wrap_raw(self->m_doc->body()) : JS_NULL;
    }
    static JSValue doc_get_head(JSContext *ctx, JSValueConst) {
        auto *self = from_ctx(ctx);
        return self->m_doc ? self->wrap_raw(self->m_doc->head()) : JS_NULL;
    }
    static JSValue doc_get_documentElement(JSContext *ctx, JSValueConst) {
        auto *self = from_ctx(ctx);
        return self->m_doc ? self->wrap_raw(self->m_doc->document_element()) : JS_NULL;
    }
    static JSValue doc_addEventListener(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        if (argc < 2) return JS_UNDEFINED;
        const char *t = JS_ToCString(ctx, argv[0]);
        if (t) { from_ctx(ctx)->add_listener(kDocTargetId, this_val, t, argv[1], argc, argv); JS_FreeCString(ctx, t); }
        return JS_UNDEFINED;
    }
    static JSValue doc_removeEventListener(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        if (argc < 2) return JS_UNDEFINED;
        const char *t = JS_ToCString(ctx, argv[0]);
        if (t) { from_ctx(ctx)->remove_listener(kDocTargetId, t, argv[1], argc, argv); JS_FreeCString(ctx, t); }
        return JS_UNDEFINED;
    }
    static JSValue win_addEventListener(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        if (argc < 2) return JS_UNDEFINED;
        const char *t = JS_ToCString(ctx, argv[0]);
        if (t) { from_ctx(ctx)->add_listener(kWinTargetId, this_val, t, argv[1], argc, argv); JS_FreeCString(ctx, t); }
        return JS_UNDEFINED;
    }
    static JSValue win_removeEventListener(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        if (argc < 2) return JS_UNDEFINED;
        const char *t = JS_ToCString(ctx, argv[0]);
        if (t) { from_ctx(ctx)->remove_listener(kWinTargetId, t, argv[1], argc, argv); JS_FreeCString(ctx, t); }
        return JS_UNDEFINED;
    }

    // Takes ownership of `fn`
    void enqueue_task_value(JSValue fn) {
        m_tasks.push_back(TaskEntry{ ++m_next_seq, fn });
        if (m_cb.on_timer_armed) m_cb.on_timer_armed();
    }

    static JSValue js_enqueue_task_native(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        auto *self = from_ctx(ctx);
        if (argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_UNDEFINED;
        self->enqueue_task_value(JS_DupValue(ctx, argv[0]));
        return JS_UNDEFINED;
    }

    static JSValue js_set_timer(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv, int is_interval) {
        auto *self = from_ctx(ctx);
        if (argc < 1 || !JS_IsFunction(ctx, argv[0]))
            return JS_NewInt32(ctx, 0);
        int32_t delay = 0;
        if (argc >= 2 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1]))
            JS_ToInt32(ctx, &delay, argv[1]);
        if (delay < 0) delay = 0;
        if (is_interval && delay < 4) delay = 4;
        TimerEntry te;
        te.id = ++self->m_next_timer_id;
        te.seq = ++self->m_next_seq;
        te.func = JS_DupValue(ctx, argv[0]);
        for (int i = 2; i < argc; ++i)
            te.args.push_back(JS_DupValue(ctx, argv[i]));
        te.fire_at = Clock::now() + std::chrono::milliseconds(delay);
        te.interval_ms = is_interval ? delay : 0;
        te.cancelled = false;
        self->m_timers.push_back(std::move(te));
        if (self->m_cb.on_timer_armed) self->m_cb.on_timer_armed();
        return JS_NewInt64(ctx, (int64_t)self->m_timers.back().id);
    }

    static JSValue js_clear_timer(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        auto *self = from_ctx(ctx);
        if (argc < 1) return JS_UNDEFINED;
        int64_t id = 0;
        JS_ToInt64(ctx, &id, argv[0]);
        for (auto &t : self->m_timers)
            if ((int64_t)t.id == id) t.cancelled = true;
        for (auto &r : self->m_rafs)
            if ((int64_t)r.id == id) r.cancelled = true;
        return JS_UNDEFINED;
    }

    static JSValue js_raf(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        auto *self = from_ctx(ctx);
        if (argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_NewInt32(ctx, 0);
        uint64_t id = ++self->m_next_timer_id;
        self->m_rafs.push_back(RafEntry{
            id, JS_DupValue(ctx, argv[0]),
            Clock::now() + std::chrono::milliseconds(16), false
        });
        if (self->m_cb.on_timer_armed) self->m_cb.on_timer_armed();
        return JS_NewInt64(ctx, (int64_t)id);
    }

    static JSValue js_abort_fetch_native(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        auto *self = from_ctx(ctx);
        if (argc < 1) return JS_UNDEFINED;
        int64_t fid = 0;
        JS_ToInt64(ctx, &fid, argv[0]);
        if (fid > 0) {
            if (self->m_cb.on_fetch_abort)
                self->m_cb.on_fetch_abort((uint64_t)fid);
            self->deliver_fetch_end((uint64_t)fid, false, "AbortError");
        }
        return JS_UNDEFINED;
    }

    static JSValue js_fetch(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        auto *self = from_ctx(ctx);
        JSValue resolving[2];
        JSValue promise = JS_NewPromiseCapability(ctx, resolving);
        if (JS_IsException(promise)) return promise;

        if (argc < 1 || !self->m_cb.on_fetch) {
            JSValue err = JS_NewString(ctx, "fetch unavailable");
            JSValue r = JS_Call(ctx, resolving[1], JS_UNDEFINED, 1, &err);
            JS_FreeValue(ctx, r);
            JS_FreeValue(ctx, err);
            JS_FreeValue(ctx, resolving[0]);
            JS_FreeValue(ctx, resolving[1]);
            return promise;
        }

        NetRequest req;
        std::string raw_url;
        JSValue src_obj = JS_UNDEFINED;
        if (JS_IsObject(argv[0])) {
            JSValue uv = JS_GetPropertyStr(ctx, argv[0], "url");
            if (JS_IsString(uv)) {
                const char *us = JS_ToCString(ctx, uv);
                if (us) { raw_url = us; JS_FreeCString(ctx, us); }
                src_obj = argv[0];
            } else {
                const char *us = JS_ToCString(ctx, argv[0]);
                if (us) { raw_url = us; JS_FreeCString(ctx, us); }
            }
            JS_FreeValue(ctx, uv);
        } else {
            const char *us = JS_ToCString(ctx, argv[0]);
            if (us) { raw_url = us; JS_FreeCString(ctx, us); }
        }
        req.url = self->m_doc ? resolve_url(self->m_doc->base_url(), raw_url) : raw_url;
        if (self->m_doc) req.referer = self->m_doc->url;

        auto read_init = [&](JSValueConst obj) {
            if (!JS_IsObject(obj)) return;
            JSValue m = JS_GetPropertyStr(ctx, obj, "method");
            if (JS_IsString(m)) {
                const char *ms = JS_ToCString(ctx, m);
                if (ms) { req.method = ms; JS_FreeCString(ctx, ms); }
            }
            JS_FreeValue(ctx, m);
            JSValue b = JS_GetPropertyStr(ctx, obj, "body");
            if (JS_IsString(b)) {
                const char *bs = JS_ToCString(ctx, b);
                if (bs) { req.body = bs; JS_FreeCString(ctx, bs); }
            } else if (JS_IsObject(b)) {
                size_t u8len = 0;
                uint8_t *u8 = JS_GetUint8Array(ctx, &u8len, b);
                if (u8) {
                    req.body.assign(reinterpret_cast<const char *>(u8), u8len);
                } else {
                    JSValue bb = JS_GetPropertyStr(ctx, b, "_bytes");
                    size_t blen = 0;
                    uint8_t *bu8 = JS_IsObject(bb) ? JS_GetUint8Array(ctx, &blen, bb) : nullptr;
                    if (bu8) {
                        req.body.assign(reinterpret_cast<const char *>(bu8), blen);
                    } else {
                        JSValue bt = JS_GetPropertyStr(ctx, b, "_text");
                        if (JS_IsString(bt)) {
                            const char *bs = JS_ToCString(ctx, bt);
                            if (bs) { req.body = bs; JS_FreeCString(ctx, bs); }
                        }
                        JS_FreeValue(ctx, bt);
                    }
                    JS_FreeValue(ctx, bb);
                }
            }
            JS_FreeValue(ctx, b);
            JSValue h = JS_GetPropertyStr(ctx, obj, "headers");
            if (JS_IsObject(h)) {
                static const char kNormH[] =
                    "(function(h){ const out=[]; if (!h) return out; "
                    "if (typeof h.forEach === 'function') { h.forEach((v,k)=>out.push([String(k),String(v)])); } "
                    "else if (Array.isArray(h)) { for (const p of h) if (p && p.length>=2) out.push([String(p[0]),String(p[1])]); } "
                    "else { for (const k of Object.keys(h)) out.push([String(k),String(h[k])]); } return out; })";
                JSValue fn = JS_Eval(ctx, kNormH, std::strlen(kNormH), "<norm-hdr>", JS_EVAL_TYPE_GLOBAL);
                JSValue pairs = JS_Call(ctx, fn, JS_UNDEFINED, 1, &h);
                JS_FreeValue(ctx, fn);
                if (JS_IsArray(pairs)) {
                    JSValue len_v = JS_GetPropertyStr(ctx, pairs, "length");
                    int32_t len = 0;
                    JS_ToInt32(ctx, &len, len_v);
                    JS_FreeValue(ctx, len_v);
                    for (int32_t i = 0; i < len; ++i) {
                        JSValue pair = JS_GetPropertyUint32(ctx, pairs, (uint32_t)i);
                        JSValue kv = JS_GetPropertyUint32(ctx, pair, 0);
                        JSValue vv = JS_GetPropertyUint32(ctx, pair, 1);
                        const char *ks = JS_ToCString(ctx, kv);
                        const char *vs = JS_ToCString(ctx, vv);
                        if (ks && vs) req.headers.emplace_back(ks, vs);
                        if (ks) JS_FreeCString(ctx, ks);
                        if (vs) JS_FreeCString(ctx, vs);
                        JS_FreeValue(ctx, kv);
                        JS_FreeValue(ctx, vv);
                        JS_FreeValue(ctx, pair);
                    }
                }
                JS_FreeValue(ctx, pairs);
            }
            JS_FreeValue(ctx, h);
        };
        if (!JS_IsUndefined(src_obj)) read_init(src_obj);
        if (argc >= 2 && JS_IsObject(argv[1])) read_init(argv[1]);

        // Check pre-aborted AbortSignal before dispatching network request
        JSValue sig = JS_UNDEFINED;
        if (argc >= 2 && JS_IsObject(argv[1])) sig = JS_GetPropertyStr(ctx, argv[1], "signal");
        if ((JS_IsUndefined(sig) || JS_IsNull(sig)) && !JS_IsUndefined(src_obj)) {
            JS_FreeValue(ctx, sig);
            sig = JS_GetPropertyStr(ctx, src_obj, "signal");
        }
        if (JS_IsObject(sig)) {
            JSValue ab = JS_GetPropertyStr(ctx, sig, "aborted");
            bool already_aborted = JS_ToBool(ctx, ab) > 0;
            JS_FreeValue(ctx, ab);
            if (already_aborted) {
                JSValue reason = JS_GetPropertyStr(ctx, sig, "reason");
                if (JS_IsUndefined(reason)) {
                    JSValue err_arg = JS_NewString(ctx, "AbortError");
                    reason = JS_Call(ctx, self->m_make_fetch_err_fn, JS_UNDEFINED, 1, &err_arg);
                    JS_FreeValue(ctx, err_arg);
                }
                JSValue r = JS_Call(ctx, resolving[1], JS_UNDEFINED, 1, &reason);
                JS_FreeValue(ctx, r);
                JS_FreeValue(ctx, reason);
                JS_FreeValue(ctx, sig);
                JS_FreeValue(ctx, resolving[0]);
                JS_FreeValue(ctx, resolving[1]);
                return promise;
            }
        }

        uint64_t fid = ++self->m_next_fetch_id;
        self->m_fetches[fid] = PendingFetch{ resolving[0], resolving[1], JS_UNDEFINED, JS_UNDEFINED, false };

        if (JS_IsObject(sig) && !JS_IsUndefined(self->m_wire_abort_fn)) {
            JSValue args[2] = { sig, JS_NewInt64(ctx, (int64_t)fid) };
            JSValue wr = JS_Call(ctx, self->m_wire_abort_fn, JS_UNDEFINED, 2, args);
            JS_FreeValue(ctx, wr);
            JS_FreeValue(ctx, args[1]);
        }
        JS_FreeValue(ctx, sig);

        self->m_cb.on_fetch(fid, std::move(req));
        return promise;
    }

    static JSValue loc_assign(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        auto *self = from_ctx(ctx);
        if (argc < 1 || !self->m_cb.on_navigate) return JS_UNDEFINED;
        const char *s = JS_ToCString(ctx, argv[0]);
        if (s) {
            std::string target = self->m_doc ? resolve_url(self->m_doc->base_url(), s) : std::string(s);
            JS_FreeCString(ctx, s);
            self->m_cb.on_navigate(target);
        }
        return JS_UNDEFINED;
    }
    static JSValue loc_reload(JSContext *ctx, JSValueConst, int, JSValueConst *) {
        auto *self = from_ctx(ctx);
        if (self->m_cb.on_reload) self->m_cb.on_reload();
        return JS_UNDEFINED;
    }

    static JSValue win_get_vw(JSContext *ctx, JSValueConst) {
        auto *self = from_ctx(ctx);
        return JS_NewInt32(ctx, self->m_cb.viewport_width ? self->m_cb.viewport_width() : 1100);
    }
    static JSValue win_get_vh(JSContext *ctx, JSValueConst) {
        auto *self = from_ctx(ctx);
        return JS_NewInt32(ctx, self->m_cb.viewport_height ? self->m_cb.viewport_height() : 760);
    }
    static JSValue win_is_dark_mode(JSContext *ctx, JSValueConst, int, JSValueConst *) {
        auto *self = from_ctx(ctx);
        return JS_NewBool(ctx, self->m_cb.is_dark_mode ? self->m_cb.is_dark_mode() : false);
    }

    static JSValue js_utf8_encode_native(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        if (argc < 1 || JS_IsUndefined(argv[0]))
            return JS_NewUint8ArrayCopy(ctx, nullptr, 0);
        size_t len = 0;
        const char *s = JS_ToCStringLen(ctx, &len, argv[0]);
        if (!s) return JS_EXCEPTION;
        JSValue u8 = JS_NewUint8ArrayCopy(ctx, reinterpret_cast<const uint8_t *>(s), len);
        JS_FreeCString(ctx, s);
        return u8;
    }

    static JSValue js_utf8_decode_native(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        if (argc < 1 || JS_IsUndefined(argv[0]) || JS_IsNull(argv[0]))
            return JS_NewStringLen(ctx, "", 0);
        bool stream = (argc >= 2 && JS_ToBool(ctx, argv[1]) > 0);
        size_t byte_off = 0, byte_len = 0, bpe = 0;
        const uint8_t *p = nullptr;
        size_t n = 0;
        JSValue ab = JS_GetTypedArrayBuffer(ctx, argv[0], &byte_off, &byte_len, &bpe);
        if (!JS_IsException(ab)) {
            size_t ab_len = 0;
            uint8_t *raw = JS_GetArrayBuffer(ctx, &ab_len, ab);
            if (raw && byte_off + byte_len <= ab_len) {
                p = raw + byte_off;
                n = byte_len;
            }
            JS_FreeValue(ctx, ab);
        } else {
            JS_FreeValue(ctx, JS_GetException(ctx));
            size_t ab_len = 0;
            uint8_t *raw = JS_GetArrayBuffer(ctx, &ab_len, argv[0]);
            if (raw) { p = raw; n = ab_len; }
        }
        if (!p || n == 0) {
            if (!stream) return JS_NewStringLen(ctx, "", 0);
            JSValue pair = JS_NewArray(ctx);
            JS_SetPropertyUint32(ctx, pair, 0, JS_NewStringLen(ctx, "", 0));
            JS_SetPropertyUint32(ctx, pair, 1, JS_NewUint8ArrayCopy(ctx, nullptr, 0));
            return pair;
        }

        // Fast UTF-8 validation + optional streaming incomplete-tail split
        size_t i = 0;
        size_t tail_start = n;
        bool all_valid = true;
        while (i < n) {
            uint8_t b0 = p[i];
            if (b0 < 0x80) { ++i; continue; }
            size_t need = 0;
            uint32_t cp = 0;
            if ((b0 & 0xe0) == 0xc0)      { need = 2; cp = b0 & 0x1f; }
            else if ((b0 & 0xf0) == 0xe0) { need = 3; cp = b0 & 0x0f; }
            else if ((b0 & 0xf8) == 0xf0) { need = 4; cp = b0 & 0x07; }
            else { all_valid = false; ++i; continue; }
            if (i + need > n) {
                if (stream) { tail_start = i; break; }
                all_valid = false;
                break;
            }
            bool ok = true;
            for (size_t k = 1; k < need; ++k) {
                uint8_t bk = p[i + k];
                if ((bk & 0xc0) != 0x80) { ok = false; break; }
                cp = (cp << 6) | (bk & 0x3f);
            }
            if (!ok || (need == 2 && cp < 0x80) || (need == 3 && (cp < 0x800 || (cp >= 0xd800 && cp <= 0xdfff))) ||
                (need == 4 && (cp < 0x10000 || cp > 0x10ffff))) {
                all_valid = false;
                ++i;
                continue;
            }
            i += need;
        }

        JSValue str_val;
        if (all_valid) {
            str_val = JS_NewStringLen(ctx, reinterpret_cast<const char *>(p), tail_start);
        } else {
            std::string cleaned;
            cleaned.reserve(tail_start + 16);
            size_t j = 0;
            while (j < tail_start) {
                uint8_t b0 = p[j];
                if (b0 < 0x80) { cleaned.push_back((char)b0); ++j; continue; }
                size_t need = 0;
                uint32_t cp = 0;
                if ((b0 & 0xe0) == 0xc0)      { need = 2; cp = b0 & 0x1f; }
                else if ((b0 & 0xf0) == 0xe0) { need = 3; cp = b0 & 0x0f; }
                else if ((b0 & 0xf8) == 0xf0) { need = 4; cp = b0 & 0x07; }
                else { cleaned.append("\xEF\xBF\xBD", 3); ++j; continue; }
                if (j + need > tail_start) { cleaned.append("\xEF\xBF\xBD", 3); break; }
                bool ok = true;
                for (size_t k = 1; k < need; ++k) {
                    uint8_t bk = p[j + k];
                    if ((bk & 0xc0) != 0x80) { ok = false; break; }
                    cp = (cp << 6) | (bk & 0x3f);
                }
                if (!ok || (need == 2 && cp < 0x80) || (need == 3 && (cp < 0x800 || (cp >= 0xd800 && cp <= 0xdfff))) ||
                    (need == 4 && (cp < 0x10000 || cp > 0x10ffff))) {
                    cleaned.append("\xEF\xBF\xBD", 3);
                    ++j;
                    continue;
                }
                cleaned.append(reinterpret_cast<const char *>(p + j), need);
                j += need;
            }
            str_val = JS_NewStringLen(ctx, cleaned.data(), cleaned.size());
        }
        if (!stream) return str_val;
        JSValue pair = JS_NewArray(ctx);
        JS_SetPropertyUint32(ctx, pair, 0, str_val);
        size_t tail_len = n - tail_start;
        JS_SetPropertyUint32(ctx, pair, 1, JS_NewUint8ArrayCopy(ctx, tail_len ? (p + tail_start) : nullptr, tail_len));
        return pair;
    }

    void install_globals() {
        JSValue g = JS_GetGlobalObject(m_ctx);
        JS_SetPropertyStr(m_ctx, g, "window", JS_DupValue(m_ctx, g));
        JS_SetPropertyStr(m_ctx, g, "self", JS_DupValue(m_ctx, g));
        JS_SetPropertyStr(m_ctx, g, "parent", JS_DupValue(m_ctx, g));
        JS_SetPropertyStr(m_ctx, g, "top", JS_DupValue(m_ctx, g));
        JS_SetPropertyStr(m_ctx, g, "frameElement", JS_NULL);

        // console
        JSValue con = JS_NewObject(m_ctx);
        JS_SetPropertyStr(m_ctx, con, "log",   JS_NewCFunctionMagic(m_ctx, console_fn, "log",   1, JS_CFUNC_generic_magic, (int)ConsoleLevel::Log));
        JS_SetPropertyStr(m_ctx, con, "info",  JS_NewCFunctionMagic(m_ctx, console_fn, "info",  1, JS_CFUNC_generic_magic, (int)ConsoleLevel::Info));
        JS_SetPropertyStr(m_ctx, con, "warn",  JS_NewCFunctionMagic(m_ctx, console_fn, "warn",  1, JS_CFUNC_generic_magic, (int)ConsoleLevel::Warn));
        JS_SetPropertyStr(m_ctx, con, "error", JS_NewCFunctionMagic(m_ctx, console_fn, "error", 1, JS_CFUNC_generic_magic, (int)ConsoleLevel::Error));
        JS_SetPropertyStr(m_ctx, con, "debug", JS_NewCFunctionMagic(m_ctx, console_fn, "debug", 1, JS_CFUNC_generic_magic, (int)ConsoleLevel::Log));
        JS_SetPropertyStr(m_ctx, g, "console", con);

        // Timers & fetch
        JS_SetPropertyStr(m_ctx, g, "setTimeout", JS_NewCFunctionMagic(m_ctx, js_set_timer, "setTimeout", 2, JS_CFUNC_generic_magic, 0));
        JS_SetPropertyStr(m_ctx, g, "setInterval", JS_NewCFunctionMagic(m_ctx, js_set_timer, "setInterval", 2, JS_CFUNC_generic_magic, 1));
        JS_SetPropertyStr(m_ctx, g, "clearTimeout", JS_NewCFunction(m_ctx, js_clear_timer, "clearTimeout", 1));
        JS_SetPropertyStr(m_ctx, g, "clearInterval", JS_NewCFunction(m_ctx, js_clear_timer, "clearInterval", 1));
        JS_SetPropertyStr(m_ctx, g, "requestAnimationFrame", JS_NewCFunction(m_ctx, js_raf, "requestAnimationFrame", 1));
        JS_SetPropertyStr(m_ctx, g, "cancelAnimationFrame", JS_NewCFunction(m_ctx, js_clear_timer, "cancelAnimationFrame", 1));
        JS_SetPropertyStr(m_ctx, g, "fetch", JS_NewCFunction(m_ctx, js_fetch, "fetch", 2));
        JS_SetPropertyStr(m_ctx, g, "addEventListener", JS_NewCFunction(m_ctx, win_addEventListener, "addEventListener", 2));
        JS_SetPropertyStr(m_ctx, g, "removeEventListener", JS_NewCFunction(m_ctx, win_removeEventListener, "removeEventListener", 2));
        JS_SetPropertyStr(m_ctx, g, "dispatchEvent", JS_NewCFunction(m_ctx, win_dispatchEvent, "dispatchEvent", 1));

        int vw = m_cb.viewport_width ? m_cb.viewport_width() : 1100;
        int vh = m_cb.viewport_height ? m_cb.viewport_height() : 760;
        auto def_win_gs = [&](const char *name, JSValue (*get)(JSContext *, JSValueConst)) {
            JSAtom atom = JS_NewAtom(m_ctx, name);
            JSCFunctionType gfn{};
            gfn.getter = get;
            JSValue gf = JS_NewCFunction2(m_ctx, gfn.generic, name, 0, JS_CFUNC_getter, 0);
            JS_DefinePropertyGetSet(m_ctx, g, atom, gf, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
            JS_FreeAtom(m_ctx, atom);
        };
        def_win_gs("innerWidth", win_get_vw);
        def_win_gs("innerHeight", win_get_vh);
        def_win_gs("outerWidth", win_get_vw);
        def_win_gs("outerHeight", win_get_vh);
        JS_SetPropertyStr(m_ctx, g, "pageXOffset", JS_NewInt32(m_ctx, 0));
        JS_SetPropertyStr(m_ctx, g, "pageYOffset", JS_NewInt32(m_ctx, 0));
        JS_SetPropertyStr(m_ctx, g, "scrollX", JS_NewInt32(m_ctx, 0));
        JS_SetPropertyStr(m_ctx, g, "scrollY", JS_NewInt32(m_ctx, 0));
        JS_SetPropertyStr(m_ctx, g, "devicePixelRatio", JS_NewFloat64(m_ctx, 1.0));
        JSValue scr = JS_NewObject(m_ctx);
        JS_SetPropertyStr(m_ctx, scr, "width", JS_NewInt32(m_ctx, vw));
        JS_SetPropertyStr(m_ctx, scr, "height", JS_NewInt32(m_ctx, vh));
        JS_SetPropertyStr(m_ctx, scr, "availWidth", JS_NewInt32(m_ctx, vw));
        JS_SetPropertyStr(m_ctx, scr, "availHeight", JS_NewInt32(m_ctx, vh));
        JS_SetPropertyStr(m_ctx, g, "screen", scr);

        // location
        Url u;
        parse_url(m_doc ? m_doc->url : "", u);
        JSValue loc = JS_NewObject(m_ctx);
        JS_SetPropertyStr(m_ctx, loc, "href", JS_NewString(m_ctx, (m_doc ? m_doc->url : "").c_str()));
        JS_SetPropertyStr(m_ctx, loc, "protocol", JS_NewString(m_ctx, u.scheme.empty() ? "" : (u.scheme + ":").c_str()));
        JS_SetPropertyStr(m_ctx, loc, "host", JS_NewString(m_ctx, u.hostport().c_str()));
        JS_SetPropertyStr(m_ctx, loc, "hostname", JS_NewString(m_ctx, u.host.c_str()));
        JS_SetPropertyStr(m_ctx, loc, "port", JS_NewString(m_ctx, u.port > 0 ? std::to_string(u.port).c_str() : ""));
        JS_SetPropertyStr(m_ctx, loc, "pathname", JS_NewString(m_ctx, u.pathname().c_str()));
        JS_SetPropertyStr(m_ctx, loc, "search", JS_NewString(m_ctx, u.search().c_str()));
        JS_SetPropertyStr(m_ctx, loc, "hash", JS_NewString(m_ctx, u.hash().c_str()));
        JS_SetPropertyStr(m_ctx, loc, "origin", JS_NewString(m_ctx, u.origin().c_str()));
        JS_SetPropertyStr(m_ctx, loc, "assign", JS_NewCFunction(m_ctx, loc_assign, "assign", 1));
        JS_SetPropertyStr(m_ctx, loc, "replace", JS_NewCFunction(m_ctx, loc_assign, "replace", 1));
        JS_SetPropertyStr(m_ctx, loc, "reload", JS_NewCFunction(m_ctx, loc_reload, "reload", 0));
        JS_SetPropertyStr(m_ctx, g, "location", loc);

        // navigator
        JSValue nav = JS_NewObject(m_ctx);
        JS_SetPropertyStr(m_ctx, nav, "userAgent", JS_NewString(m_ctx, "Mozilla/5.0 FourtyTwo/0.1"));
        JS_SetPropertyStr(m_ctx, nav, "language", JS_NewString(m_ctx, "en-US"));
        JSValue langs = JS_NewArray(m_ctx);
        JS_SetPropertyUint32(m_ctx, langs, 0, JS_NewString(m_ctx, "en-US"));
        JS_SetPropertyUint32(m_ctx, langs, 1, JS_NewString(m_ctx, "en"));
        JS_SetPropertyStr(m_ctx, nav, "languages", langs);
        JS_SetPropertyStr(m_ctx, nav, "plugins", JS_NewArray(m_ctx));
        JS_SetPropertyStr(m_ctx, nav, "mimeTypes", JS_NewArray(m_ctx));
        JS_SetPropertyStr(m_ctx, nav, "platform", JS_NewString(m_ctx, "Linux x86_64"));
        JS_SetPropertyStr(m_ctx, nav, "vendor", JS_NewString(m_ctx, ""));
        JS_SetPropertyStr(m_ctx, nav, "product", JS_NewString(m_ctx, "Gecko"));
        JS_SetPropertyStr(m_ctx, nav, "appName", JS_NewString(m_ctx, "Netscape"));
        JS_SetPropertyStr(m_ctx, nav, "appVersion", JS_NewString(m_ctx, "5.0 (X11)"));
        JS_SetPropertyStr(m_ctx, nav, "hardwareConcurrency", JS_NewInt32(m_ctx, 4));
        JS_SetPropertyStr(m_ctx, nav, "maxTouchPoints", JS_NewInt32(m_ctx, 0));
        JS_SetPropertyStr(m_ctx, nav, "cookieEnabled", JS_NewBool(m_ctx, true));
        JS_SetPropertyStr(m_ctx, nav, "pdfViewerEnabled", JS_NewBool(m_ctx, false));
        JS_SetPropertyStr(m_ctx, nav, "webdriver", JS_NewBool(m_ctx, false));
        JS_SetPropertyStr(m_ctx, nav, "onLine", JS_NewBool(m_ctx, true));
        JS_SetPropertyStr(m_ctx, g, "navigator", nav);

        // document
        JSValue doc = JS_NewObject(m_ctx);
        auto def_doc_gs = [&](const char *name,
                              JSValue (*get)(JSContext *, JSValueConst),
                              JSValue (*set)(JSContext *, JSValueConst, JSValueConst) = nullptr) {
            JSAtom atom = JS_NewAtom(m_ctx, name);
            JSCFunctionType gfn{}, sfn{};
            gfn.getter = get;
            sfn.setter = set;
            JSValue gf = get ? JS_NewCFunction2(m_ctx, gfn.generic, name, 0, JS_CFUNC_getter, 0) : JS_UNDEFINED;
            JSValue sf = set ? JS_NewCFunction2(m_ctx, sfn.generic, name, 1, JS_CFUNC_setter, 0) : JS_UNDEFINED;
            JS_DefinePropertyGetSet(m_ctx, doc, atom, gf, sf, JS_PROP_CONFIGURABLE);
            JS_FreeAtom(m_ctx, atom);
        };
        def_doc_gs("title", doc_get_title, doc_set_title);
        def_doc_gs("body", doc_get_body);
        def_doc_gs("head", doc_get_head);
        def_doc_gs("documentElement", doc_get_documentElement);
        def_doc_gs("currentScript", doc_get_currentScript);
        def_doc_gs("activeElement", doc_get_activeElement);
        def_doc_gs("cookie", doc_get_cookie, doc_set_cookie);
        def_doc_gs("firstChild", doc_get_documentElement);
        def_doc_gs("lastChild", doc_get_documentElement);
        def_doc_gs("firstElementChild", doc_get_documentElement);
        JS_SetPropertyStr(m_ctx, doc, "URL", JS_NewString(m_ctx, (m_doc ? m_doc->url : "").c_str()));
        JS_SetPropertyStr(m_ctx, doc, "baseURI", JS_NewString(m_ctx, (m_doc ? m_doc->base_url() : "").c_str()));
        JS_SetPropertyStr(m_ctx, doc, "documentURI", JS_NewString(m_ctx, (m_doc ? m_doc->url : "").c_str()));
        JS_SetPropertyStr(m_ctx, doc, "referrer", JS_NewString(m_ctx, ""));
        JS_SetPropertyStr(m_ctx, doc, "compatMode", JS_NewString(m_ctx, "CSS1Compat"));
        JS_SetPropertyStr(m_ctx, doc, "characterSet", JS_NewString(m_ctx, "UTF-8"));
        JS_SetPropertyStr(m_ctx, doc, "charset", JS_NewString(m_ctx, "UTF-8"));
        JS_SetPropertyStr(m_ctx, doc, "contentType", JS_NewString(m_ctx, "text/html"));
        JS_SetPropertyStr(m_ctx, doc, "readyState", JS_NewString(m_ctx, "loading"));
        JS_SetPropertyStr(m_ctx, doc, "visibilityState", JS_NewString(m_ctx, "visible"));
        JS_SetPropertyStr(m_ctx, doc, "hidden", JS_NewBool(m_ctx, false));
        JS_SetPropertyStr(m_ctx, doc, "nodeType", JS_NewInt32(m_ctx, 9));
        JS_SetPropertyStr(m_ctx, doc, "nodeName", JS_NewString(m_ctx, "#document"));
        JS_SetPropertyStr(m_ctx, doc, "ownerDocument", JS_NULL);
        JS_SetPropertyStr(m_ctx, doc, "defaultView", JS_DupValue(m_ctx, g));
        JS_SetPropertyStr(m_ctx, doc, "styleSheets", JS_NewArray(m_ctx));
        JS_SetPropertyStr(m_ctx, doc, "adoptedStyleSheets", JS_NewArray(m_ctx));
        JS_SetPropertyStr(m_ctx, doc, "location", JS_GetPropertyStr(m_ctx, g, "location"));
        JS_SetPropertyStr(m_ctx, doc, "getElementById", JS_NewCFunction(m_ctx, doc_getElementById, "getElementById", 1));
        JS_SetPropertyStr(m_ctx, doc, "querySelector", JS_NewCFunction(m_ctx, doc_querySelector, "querySelector", 1));
        JS_SetPropertyStr(m_ctx, doc, "querySelectorAll", JS_NewCFunction(m_ctx, doc_querySelectorAll, "querySelectorAll", 1));
        JS_SetPropertyStr(m_ctx, doc, "getElementsByTagName", JS_NewCFunction(m_ctx, doc_getElementsByTagName, "getElementsByTagName", 1));
        JS_SetPropertyStr(m_ctx, doc, "getElementsByClassName", JS_NewCFunction(m_ctx, doc_getElementsByClassName, "getElementsByClassName", 1));
        JS_SetPropertyStr(m_ctx, doc, "createElement", JS_NewCFunction(m_ctx, doc_createElement, "createElement", 1));
        JS_SetPropertyStr(m_ctx, doc, "createElementNS", JS_NewCFunction(m_ctx, doc_createElementNS, "createElementNS", 2));
        JS_SetPropertyStr(m_ctx, doc, "createTextNode", JS_NewCFunction(m_ctx, doc_createTextNode, "createTextNode", 1));
        JS_SetPropertyStr(m_ctx, doc, "createComment", JS_NewCFunction(m_ctx, doc_createComment, "createComment", 1));
        JS_SetPropertyStr(m_ctx, doc, "createDocumentFragment", JS_NewCFunction(m_ctx, doc_createDocumentFragment, "createDocumentFragment", 0));
        JS_SetPropertyStr(m_ctx, doc, "importNode", JS_NewCFunction(m_ctx, doc_importNode, "importNode", 2));
        JS_SetPropertyStr(m_ctx, doc, "addEventListener", JS_NewCFunction(m_ctx, doc_addEventListener, "addEventListener", 2));
        JS_SetPropertyStr(m_ctx, doc, "removeEventListener", JS_NewCFunction(m_ctx, doc_removeEventListener, "removeEventListener", 2));
        JS_SetPropertyStr(m_ctx, doc, "dispatchEvent", JS_NewCFunction(m_ctx, doc_dispatchEvent, "dispatchEvent", 1));
        JS_SetPropertyStr(m_ctx, doc, "write", JS_NewCFunction(m_ctx, el_noop, "write", 1));
        JS_SetPropertyStr(m_ctx, g, "document", doc);

        // Expose Node / Element / HTMLElement constructors on base_proto (parent of dom_proto)
        // so Object.getOwnPropertyDescriptor(Node.prototype, 'firstChild') works AND
        // frameworks walking Object.getPrototypeOf(el) up to HTMLElement.prototype discover
        // element-specific IDL setters (disabled, value, checked, open, inert, etc.).
        JSValue dom_proto = JS_GetClassProto(m_ctx, s_node_class_id);
        JSValue base_proto = JS_GetPrototype(m_ctx, dom_proto);
        auto expose_dom_ctor = [&](const char *cname) {
            JSValue ctor = JS_NewCFunction2(m_ctx, el_noop, cname, 0, JS_CFUNC_constructor, 0);
            JS_SetPropertyStr(m_ctx, ctor, "prototype", JS_DupValue(m_ctx, base_proto));
            JS_SetPropertyStr(m_ctx, g, cname, ctor);
        };
        expose_dom_ctor("Node");
        expose_dom_ctor("Element");
        JSValue html_element_ctor = JS_NewCFunction2(m_ctx, js_html_element_constructor,
                                                     "HTMLElement", 0, JS_CFUNC_constructor, 0);
        JS_SetPropertyStr(m_ctx, html_element_ctor, "prototype", JS_DupValue(m_ctx, base_proto));
        JS_SetPropertyStr(m_ctx, g, "HTMLElement", html_element_ctor);
        expose_dom_ctor("SVGElement");
        expose_dom_ctor("Text");
        expose_dom_ctor("Comment");
        expose_dom_ctor("CharacterData");
        expose_dom_ctor("DocumentFragment");
        expose_dom_ctor("EventTarget");
        // Distinct sub-prototypes inheriting directly from base_proto (HTMLElement.prototype)
        // matching two-level browser WebIDL inheritance:
        //   el -> HTMLButtonElement.prototype (own IDL setters like disabled/value/sheet)
        //      -> HTMLElement.prototype (Node/Element/HTMLElement core methods & getters)
        // so both Svelte 5 get_setters() and React 19 valueTracker (el.constructor.prototype) work.
        auto def_proto_gs = [&](JSValue target, const char *name,
                                JSValue (*get)(JSContext *, JSValueConst),
                                JSValue (*set)(JSContext *, JSValueConst, JSValueConst) = nullptr) {
            JSAtom atom = JS_NewAtom(m_ctx, name);
            JSCFunctionType gfn{}, sfn{};
            gfn.getter = get;
            sfn.setter = set;
            JSValue gf = get ? JS_NewCFunction2(m_ctx, gfn.generic, name, 0, JS_CFUNC_getter, 0) : JS_UNDEFINED;
            JSValue sf = set ? JS_NewCFunction2(m_ctx, sfn.generic, name, 1, JS_CFUNC_setter, 0) : JS_UNDEFINED;
            JS_DefinePropertyGetSet(m_ctx, target, atom, gf, sf, JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
            JS_FreeAtom(m_ctx, atom);
        };
        auto attach_el_idl_props = [&](JSValue target) {
            def_proto_gs(target, "value", el_get_value, el_set_value);
            def_proto_gs(target, "checked", el_get_checked, el_set_checked);
            def_proto_gs(target, "href", el_get_href, el_set_href);
            def_proto_gs(target, "src", el_get_src, el_set_src);
            def_proto_gs(target, "srcdoc", el_get_srcdoc, el_set_srcdoc);
            def_proto_gs(target, "rel", el_get_rel, el_set_rel);
            def_proto_gs(target, "type", el_get_type, el_set_type);
            def_proto_gs(target, "name", el_get_name, el_set_name);
            def_proto_gs(target, "target", el_get_target, el_set_target);
            def_proto_gs(target, "disabled", el_get_disabled, el_set_disabled);
            def_proto_gs(target, "hidden", el_get_hidden, el_set_hidden);
            def_proto_gs(target, "inert", el_get_inert, el_set_inert);
            def_proto_gs(target, "open", el_get_open, el_set_open);
            def_proto_gs(target, "readOnly", el_get_readOnly, el_set_readOnly);
            def_proto_gs(target, "required", el_get_required, el_set_required);
            def_proto_gs(target, "selected", el_get_selected, el_set_selected);
            def_proto_gs(target, "placeholder", el_get_placeholder, el_set_placeholder);
            def_proto_gs(target, "multiple", el_get_multiple, el_set_multiple);
            def_proto_gs(target, "accept", el_get_accept, el_set_accept);
            def_proto_gs(target, "files", el_get_files, el_set_files);
            def_proto_gs(target, "content", el_get_content, el_set_content);
            def_proto_gs(target, "sheet", el_get_sheet);
        };
        std::unordered_map<std::string, JSValue> ctor_protos;
        auto expose_sub_ctor = [&](const char *cname, JSValue parent_proto, bool with_idl) {
            JSValue sub_proto = JS_NewObjectProto(m_ctx, parent_proto);
            if (with_idl) attach_el_idl_props(sub_proto);
            JSValue ctor = JS_NewCFunction2(m_ctx, el_noop, cname, 0, JS_CFUNC_constructor, 0);
            JS_DefinePropertyValueStr(m_ctx, sub_proto, "constructor",
                                      JS_DupValue(m_ctx, ctor), JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
            JS_SetPropertyStr(m_ctx, ctor, "prototype", JS_DupValue(m_ctx, sub_proto));
            JS_SetPropertyStr(m_ctx, g, cname, ctor);
            ctor_protos[cname] = sub_proto; // owned until freed below
        };
        expose_sub_ctor("HTMLMediaElement", base_proto, true);
        expose_sub_ctor("HTMLVideoElement", ctor_protos["HTMLMediaElement"], false);
        expose_sub_ctor("HTMLAudioElement", ctor_protos["HTMLMediaElement"], false);
        const char *sub_ctors[] = {
            "HTMLInputElement", "HTMLTextAreaElement", "HTMLButtonElement",
            "HTMLSelectElement", "HTMLOptionElement", "HTMLAnchorElement",
            "HTMLFormElement", "HTMLImageElement", "HTMLCanvasElement",
            "HTMLScriptElement", "HTMLLinkElement", "HTMLStyleElement",
            "HTMLDivElement", "HTMLSpanElement", "HTMLIFrameElement",
            "HTMLTemplateElement", "HTMLDialogElement", "HTMLDetailsElement",
            "HTMLMetaElement", "HTMLTableRowElement", "HTMLTableSectionElement",
            "SVGAElement", "SVGSVGElement", "SVGPathElement", "SVGGElement",
            "ShadowRoot", "Document", "Window"
        };
        for (const char *sc : sub_ctors) expose_sub_ctor(sc, base_proto, true);

        auto bind_tag_proto = [&](const char *tag, const char *cname) {
            auto it = ctor_protos.find(cname);
            if (it != ctor_protos.end())
                m_tag_protos[tag] = JS_DupValue(m_ctx, it->second);
        };
        bind_tag_proto("video", "HTMLVideoElement");
        bind_tag_proto("audio", "HTMLAudioElement");
        bind_tag_proto("input", "HTMLInputElement");
        bind_tag_proto("textarea", "HTMLTextAreaElement");
        bind_tag_proto("button", "HTMLButtonElement");
        bind_tag_proto("select", "HTMLSelectElement");
        bind_tag_proto("option", "HTMLOptionElement");
        bind_tag_proto("a", "HTMLAnchorElement");
        bind_tag_proto("form", "HTMLFormElement");
        bind_tag_proto("img", "HTMLImageElement");
        bind_tag_proto("canvas", "HTMLCanvasElement");
        bind_tag_proto("script", "HTMLScriptElement");
        bind_tag_proto("link", "HTMLLinkElement");
        bind_tag_proto("style", "HTMLStyleElement");
        bind_tag_proto("div", "HTMLDivElement");
        bind_tag_proto("span", "HTMLSpanElement");
        bind_tag_proto("iframe", "HTMLIFrameElement");
        bind_tag_proto("template", "HTMLTemplateElement");
        bind_tag_proto("dialog", "HTMLDialogElement");
        bind_tag_proto("details", "HTMLDetailsElement");
        bind_tag_proto("meta", "HTMLMetaElement");
        bind_tag_proto("tr", "HTMLTableRowElement");
        bind_tag_proto("thead", "HTMLTableSectionElement");
        bind_tag_proto("tbody", "HTMLTableSectionElement");
        bind_tag_proto("tfoot", "HTMLTableSectionElement");
        bind_tag_proto("svg", "SVGSVGElement");
        bind_tag_proto("path", "SVGPathElement");
        bind_tag_proto("g", "SVGGElement");

        for (auto &kv : ctor_protos)
            JS_FreeValue(m_ctx, kv.second);
        ctor_protos.clear();

        JSValue html_image_ctor = JS_GetPropertyStr(m_ctx, g, "HTMLImageElement");
        JSValue html_image_proto = JS_GetPropertyStr(m_ctx, html_image_ctor, "prototype");
        JSValue image_ctor = JS_NewCFunction2(m_ctx, js_image_constructor, "Image", 2,
                                              JS_CFUNC_constructor, 0);
        JS_SetPropertyStr(m_ctx, image_ctor, "prototype", JS_DupValue(m_ctx, html_image_proto));
        JS_SetPropertyStr(m_ctx, g, "Image", image_ctor);
        JS_FreeValue(m_ctx, html_image_proto);
        JS_FreeValue(m_ctx, html_image_ctor);

        JS_FreeValue(m_ctx, base_proto);
        JS_FreeValue(m_ctx, dom_proto);

        JS_SetPropertyStr(m_ctx, g, "__ft_parse_url", JS_NewCFunction(m_ctx, js_resolve_url_native, "__ft_parse_url", 2));
        JS_SetPropertyStr(m_ctx, g, "__ft_set_custom_element", JS_NewCFunction(m_ctx, js_set_custom_element, "__ft_set_custom_element", 1));
        JS_SetPropertyStr(m_ctx, g, "__ft_abort_fetch", JS_NewCFunction(m_ctx, js_abort_fetch_native, "__ft_abort_fetch", 1));
        JS_SetPropertyStr(m_ctx, g, "__ft_enqueue_task", JS_NewCFunction(m_ctx, js_enqueue_task_native, "__ft_enqueue_task", 1));
        JS_SetPropertyStr(m_ctx, g, "__ft_utf8_encode", JS_NewCFunction(m_ctx, js_utf8_encode_native, "__ft_utf8_encode", 1));
        JS_SetPropertyStr(m_ctx, g, "__ft_utf8_decode", JS_NewCFunction(m_ctx, js_utf8_decode_native, "__ft_utf8_decode", 2));
        JS_SetPropertyStr(m_ctx, g, "__ft_is_dark_mode", JS_NewCFunction(m_ctx, win_is_dark_mode, "__ft_is_dark_mode", 0));
        JSValue perf = JS_NewObject(m_ctx);
        JS_SetPropertyStr(m_ctx, perf, "now", JS_NewCFunction(m_ctx, js_perf_now, "now", 0));
        JS_SetPropertyStr(m_ctx, g, "performance", perf);

        JS_FreeValue(m_ctx, g);

        // Web API shims: preserve QuickJS-NG's native C queueMicrotask (backed by JS_EnqueueJob)
        // so libraries that temporarily shadow globalThis.Promise / Promise.resolve (e.g. Dexie)
        // cannot hijack microtask scheduling.
        const char *shims = R"JS(
            globalThis.alert = function(m) { console.warn('[alert]', m); };
            globalThis.confirm = function(m) { console.warn('[confirm]', m); return true; };
            Object.defineProperty(globalThis, 'isSecureContext', {
                get() {
                    const p = globalThis.location && globalThis.location.protocol;
                    const h = (globalThis.location && globalThis.location.hostname || '').toLowerCase();
                    return p === 'https:' || h === 'localhost' || h === '127.0.0.1' ||
                           h === '[::1]' || h.endsWith('.localhost');
                },
                configurable: true
            });
            (function() {
                const queues = new Map();
                navigator.locks = {
                    request(name, optsOrCb, maybeCb) {
                        name = String(name);
                        const opts = typeof optsOrCb === 'function' ? {} : (optsOrCb || {});
                        const cb = typeof optsOrCb === 'function' ? optsOrCb : maybeCb;
                        if (typeof cb !== 'function')
                            return Promise.reject(new TypeError('navigator.locks.request requires a callback'));
                        const mode = opts.mode === 'shared' ? 'shared' : 'exclusive';
                        const signal = opts.signal;
                        if (signal && signal.aborted)
                            return Promise.reject(signal.reason || new DOMException('The lock request is aborted.', 'AbortError'));
                        if (opts.ifAvailable && queues.has(name))
                            return Promise.resolve().then(() => cb(null));
                        const prev = queues.get(name) || Promise.resolve();
                        let release;
                        const gate = new Promise(r => { release = r; });
                        const nextTail = prev.catch(() => {}).then(() => gate);
                        queues.set(name, nextTail);
                        const cleanup = () => {
                            release();
                            if (queues.get(name) === nextTail) queues.delete(name);
                        };
                        return prev.catch(() => {}).then(() => {
                            if (signal && signal.aborted) {
                                cleanup();
                                throw signal.reason || new DOMException('The lock request is aborted.', 'AbortError');
                            }
                            return Promise.resolve().then(() => cb({ name, mode })).finally(cleanup);
                        });
                    },
                    query() {
                        const held = [];
                        for (const name of queues.keys()) held.push({ name, mode: 'exclusive' });
                        return Promise.resolve({ held, pending: [] });
                    }
                };
            })();
            if (typeof Error.isError !== 'function') {
                Error.isError = function(x) {
                    return typeof x === 'object' && x !== null &&
                        (x instanceof Error || Object.prototype.toString.call(x) === '[object Error]');
                };
            }
            (function() {
                const globalEventHandlers = [
                    'onabort', 'onanimationcancel', 'onanimationend', 'onanimationiteration', 'onanimationstart',
                    'onauxclick', 'onbeforeinput', 'onblur', 'oncancel', 'oncanplay', 'oncanplaythrough',
                    'onchange', 'onclick', 'onclose', 'oncontextmenu', 'oncopy', 'oncut', 'ondblclick',
                    'ondrag', 'ondragend', 'ondragenter', 'ondragleave', 'ondragover', 'ondragstart', 'ondrop',
                    'ondurationchange', 'onemptied', 'onended', 'onerror', 'onfocus', 'onfocusin', 'onfocusout',
                    'onformdata', 'ongotpointercapture', 'oninput', 'oninvalid', 'onkeydown', 'onkeypress', 'onkeyup',
                    'onload', 'onloadeddata', 'onloadedmetadata', 'onloadstart', 'onlostpointercapture',
                    'onmousedown', 'onmouseenter', 'onmouseleave', 'onmousemove', 'onmouseout', 'onmouseover', 'onmouseup',
                    'onpaste', 'onpause', 'onplay', 'onplaying', 'onpointercancel', 'onpointerdown', 'onpointerenter',
                    'onpointerleave', 'onpointermove', 'onpointerout', 'onpointerover', 'onpointerup',
                    'onprogress', 'onratechange', 'onreset', 'onresize', 'onscroll', 'onscrollend',
                    'onseeked', 'onseeking', 'onselect', 'onselectionchange', 'onselectstart', 'onslotchange',
                    'onstalled', 'onsubmit', 'onsuspend', 'ontimeupdate', 'ontoggle', 'ontransitioncancel',
                    'ontransitionend', 'ontransitionrun', 'ontransitionstart', 'onvolumechange', 'onwaiting', 'onwheel'
                ];
                for (const h of globalEventHandlers) {
                    if (!(h in document)) document[h] = null;
                    if (!(h in globalThis)) globalThis[h] = null;
                    if (!(h in HTMLElement.prototype)) HTMLElement.prototype[h] = null;
                }
            })();
            class CSSStyleSheet {
                constructor(opts) {
                    this._ownerEl = (opts && opts._ownerEl) || null;
                    this._rules = [];
                    this.disabled = false;
                    this.type = 'text/css';
                    this.media = { mediaText: (opts && opts.media) ? String(opts.media) : '', appendMedium() {}, deleteMedium() {} };
                }
                get ownerNode() { return this._ownerEl; }
                get href() { return (this._ownerEl && this._ownerEl.tagName === 'LINK') ? (this._ownerEl.href || null) : null; }
                _len() {
                    if (this._ownerEl && this._ownerEl.tagName === 'STYLE')
                        return this._ownerEl._cssRuleCount();
                    return this._rules.length;
                }
                _getRule(i) {
                    const text = (this._ownerEl && this._ownerEl.tagName === 'STYLE')
                        ? this._ownerEl._cssRuleText(i)
                        : (this._rules[i] || '');
                    return { cssText: text, type: 1, parentStyleSheet: this, parentRule: null };
                }
                get cssRules() {
                    const sheet = this;
                    return new Proxy({}, {
                        get(_, prop) {
                            if (prop === 'length') return sheet._len();
                            if (prop === 'item') return (i) => {
                                const idx = Number(i);
                                return (idx >= 0 && idx < sheet._len()) ? sheet._getRule(idx) : null;
                            };
                            if (prop === Symbol.iterator) {
                                return function*() {
                                    const n = sheet._len();
                                    for (let i = 0; i < n; ++i) yield sheet._getRule(i);
                                };
                            }
                            if (typeof prop === 'string') {
                                const idx = Number(prop);
                                if (Number.isInteger(idx) && idx >= 0 && String(idx) === prop)
                                    return idx < sheet._len() ? sheet._getRule(idx) : undefined;
                            }
                            return undefined;
                        }
                    });
                }
                get rules() { return this.cssRules; }
                insertRule(rule, index = 0) {
                    const r = String(rule);
                    const idx = Number(index) | 0;
                    const len = this._len();
                    if (idx < 0 || idx > len)
                        throw new DOMException('IndexSizeError: insertRule index out of bounds', 'IndexSizeError');
                    if (this._ownerEl && this._ownerEl.tagName === 'STYLE')
                        return this._ownerEl._cssInsertRule(r, idx);
                    this._rules.splice(idx, 0, r);
                    return idx;
                }
                deleteRule(index) {
                    const idx = Number(index) | 0;
                    const len = this._len();
                    if (idx < 0 || idx >= len)
                        throw new DOMException('IndexSizeError: deleteRule index out of bounds', 'IndexSizeError');
                    if (this._ownerEl && this._ownerEl.tagName === 'STYLE') {
                        this._ownerEl._cssDeleteRule(idx);
                        return;
                    }
                    this._rules.splice(idx, 1);
                }
                replaceSync(text) {
                    const s = String(text ?? '');
                    if (this._ownerEl && this._ownerEl.tagName === 'STYLE') {
                        this._ownerEl._cssReplaceRules(s ? [s] : []);
                    } else {
                        this._rules = s ? [s] : [];
                    }
                }
                replace(text) {
                    this.replaceSync(text);
                    return Promise.resolve(this);
                }
            }
            globalThis.CSSStyleSheet = CSSStyleSheet;
            if (typeof HTMLDialogElement !== 'undefined' && HTMLDialogElement.prototype) {
                HTMLDialogElement.prototype.returnValue = '';
                HTMLDialogElement.prototype.show = function() { this.setAttribute('open', ''); };
                HTMLDialogElement.prototype.showModal = function() { this.setAttribute('open', ''); };
                HTMLDialogElement.prototype.close = function(val) {
                    if (val !== undefined) this.returnValue = String(val);
                    this.removeAttribute('open');
                    this.dispatchEvent(new Event('close'));
                };
            }
            Object.defineProperty(document, 'styleSheets', {
                get() {
                    const out = [];
                    const els = document.querySelectorAll('style, link[rel*="stylesheet"]');
                    for (let i = 0; i < els.length; ++i) {
                        const sh = els[i].sheet;
                        if (sh) out.push(sh);
                    }
                    return out;
                },
                configurable: true
            });
            globalThis.CSS = {
                supports: function(propOrCond, val) {
                    if (arguments.length >= 2) {
                        const p = String(propOrCond).trim().toLowerCase();
                        return !!(p && val !== undefined && String(val).trim() !== '');
                    }
                    const s = String(propOrCond || '').trim().toLowerCase();
                    if (!s) return false;
                    if (s.includes('animation-timeline') || s.includes('corner-shape') ||
                        s.includes('view-transition') || s.startsWith('selector('))
                        return false;
                    return s.includes(':');
                },
                escape: function(value) {
                    const str = String(value);
                    let out = '';
                    for (let i = 0; i < str.length; ++i) {
                        const c = str.charCodeAt(i);
                        if (c === 0) out += '\uFFFD';
                        else if ((c >= 0x0001 && c <= 0x001F) || c === 0x007F || (i === 0 && c >= 0x30 && c <= 0x39) || (i === 1 && c >= 0x30 && c <= 0x39 && str.charCodeAt(0) === 0x2D))
                            out += '\\' + c.toString(16) + ' ';
                        else if (c >= 0x80 || c === 0x2D || c === 0x5F || (c >= 0x30 && c <= 0x39) || (c >= 0x41 && c <= 0x5A) || (c >= 0x61 && c <= 0x7A))
                            out += str[i];
                        else
                            out += '\\' + str[i];
                    }
                    return out;
                },
                registerProperty: function() {}
            };
            class DOMRectReadOnly {
                constructor(x = 0, y = 0, width = 0, height = 0) {
                    this.x = Number(x) || 0;
                    this.y = Number(y) || 0;
                    this.width = Number(width) || 0;
                    this.height = Number(height) || 0;
                }
                get top() { return this.height < 0 ? this.y + this.height : this.y; }
                get left() { return this.width < 0 ? this.x + this.width : this.x; }
                get right() { return this.width < 0 ? this.x : this.x + this.width; }
                get bottom() { return this.height < 0 ? this.y : this.y + this.height; }
                toJSON() {
                    return { x: this.x, y: this.y, width: this.width, height: this.height,
                             top: this.top, right: this.right, bottom: this.bottom, left: this.left };
                }
                static fromRect(r) {
                    if (!r || typeof r !== 'object') return new this(0, 0, 0, 0);
                    return new this(r.x || 0, r.y || 0, r.width || 0, r.height || 0);
                }
            }
            class DOMRect extends DOMRectReadOnly {}
            globalThis.DOMRectReadOnly = DOMRectReadOnly;
            globalThis.DOMRect = DOMRect;

            globalThis.getComputedStyle = function(el) {
                const defaults = {
                    display: 'block', position: 'static', visibility: 'visible',
                    opacity: '1', overflow: 'visible', overflowX: 'visible', overflowY: 'visible',
                    transform: 'none', translate: 'none', scale: 'none', rotate: 'none',
                    filter: 'none', backdropFilter: 'none', perspective: 'none', contain: 'none',
                    willChange: 'auto', containerType: 'normal', direction: 'ltr',
                    boxSizing: 'border-box', zIndex: 'auto', pointerEvents: 'auto',
                    fontSize: '16px', lineHeight: '24px', color: 'rgb(0, 0, 0)',
                    backgroundColor: 'rgba(0, 0, 0, 0)',
                    top: 'auto', left: 'auto', right: 'auto', bottom: 'auto',
                    width: 'auto', height: 'auto',
                    marginTop: '0px', marginRight: '0px', marginBottom: '0px', marginLeft: '0px',
                    paddingTop: '0px', paddingRight: '0px', paddingBottom: '0px', paddingLeft: '0px',
                    borderTopWidth: '0px', borderRightWidth: '0px', borderBottomWidth: '0px', borderLeftWidth: '0px',
                    animationName: 'none', animationDuration: '0s',
                    transitionDuration: '0s', transitionDelay: '0s'
                };
                function toCamel(k) { return String(k).replace(/-([a-z])/g, (_, c) => c.toUpperCase()); }
                function getVal(prop) {
                    if (!el) return '';
                    const camel = toCamel(prop);
                    const raw = el._getStyle ? el._getStyle(prop) : '';
                    if (raw !== undefined && raw !== null && raw !== '') return String(raw);
                    if (camel === 'position') {
                        if (el.hasAttribute && el.hasAttribute('data-bits-floating-content-wrapper')) return 'fixed';
                        const cls = el.className || '';
                        if (typeof cls === 'string') {
                            if (/(?:^|\s)fixed(?:\s|$)/.test(cls)) return 'fixed';
                            if (/(?:^|\s)absolute(?:\s|$)/.test(cls)) return 'absolute';
                            if (/(?:^|\s)relative(?:\s|$)/.test(cls)) return 'relative';
                            if (/(?:^|\s)sticky(?:\s|$)/.test(cls)) return 'sticky';
                        }
                    }
                    if (camel === 'display') {
                        if (el.hidden) return 'none';
                        const cls = el.className || '';
                        if (typeof cls === 'string') {
                            if (/(?:^|\s)hidden(?:\s|$)/.test(cls)) return 'none';
                            if (/(?:^|\s)inline-flex(?:\s|$)/.test(cls)) return 'inline-flex';
                            if (/(?:^|\s)flex(?:\s|$)/.test(cls)) return 'flex';
                            if (/(?:^|\s)inline-block(?:\s|$)/.test(cls)) return 'inline-block';
                            if (/(?:^|\s)inline(?:\s|$)/.test(cls)) return 'inline';
                        }
                    }
                    if (camel === 'zIndex') {
                        const cls = el.className || '';
                        if (typeof cls === 'string') {
                            const m = cls.match(/(?:^|\s)z-(\d+)(?:\s|$)/);
                            if (m) return m[1];
                        }
                    }
                    if (camel === 'width' && el.getBoundingClientRect) {
                        const r = el.getBoundingClientRect();
                        if (r.width > 0) return r.width + 'px';
                    }
                    if (camel === 'height' && el.getBoundingClientRect) {
                        const r = el.getBoundingClientRect();
                        if (r.height > 0) return r.height + 'px';
                    }
                    if (Object.prototype.hasOwnProperty.call(defaults, camel)) return defaults[camel];
                    if (/(Width|Height|Top|Right|Bottom|Left|Radius|Gap|Size)$/.test(camel)) return '0px';
                    return '';
                }
                return new Proxy({}, {
                    get(_, prop) {
                        if (prop === 'getPropertyValue') return function(k) { return getVal(k); };
                        if (typeof prop === 'string') return getVal(prop);
                        return undefined;
                    }
                });
            };
            globalThis.scrollTo = function(){};
            globalThis.scrollBy = function(){};
            globalThis.postMessage = function(){};
            (function(){
                function makeRange(){
                    return {
                        startContainer: null, startOffset: 0, endContainer: null, endOffset: 0, collapsed: true,
                        setStart(n, o){ this.startContainer = n; this.startOffset = o|0; },
                        setEnd(n, o){ this.endContainer = n; this.endOffset = o|0; },
                        collapse(){ this.collapsed = true; },
                        selectNodeContents(n){ this.startContainer = n; this.endContainer = n; },
                        selectNode(n){ this.startContainer = n; this.endContainer = n; },
                        getBoundingClientRect(){ return { x:0, y:0, top:0, left:0, right:0, bottom:0, width:0, height:0 }; },
                        getClientRects(){ return []; },
                        cloneRange(){ return makeRange(); },
                        deleteContents(){}, extractContents(){ return document.createDocumentFragment(); }
                    };
                }
                const sel = {
                    anchorNode: null, anchorOffset: 0, focusNode: null, focusOffset: 0,
                    isCollapsed: true, rangeCount: 0, type: 'None',
                    getRangeAt(){ return makeRange(); },
                    addRange(){}, removeAllRanges(){}, removeRange(){},
                    collapse(n, o){ this.anchorNode = this.focusNode = n || null; this.anchorOffset = this.focusOffset = o|0; this.isCollapsed = true; },
                    setBaseAndExtent(an, ao, fn, fo){ this.anchorNode = an; this.anchorOffset = ao|0; this.focusNode = fn; this.focusOffset = fo|0; this.isCollapsed = (an === fn && ao === fo); },
                    extend(){}, selectAllChildren(){}, containsNode(){ return false; },
                    toString(){ return ''; }
                };
                globalThis.getSelection = function(){ return sel; };
                document.getSelection = function(){ return sel; };
                document.createRange = makeRange;
                document.hasFocus = function(){ return true; };
                document.contains = function(n){ return !!(document.documentElement && document.documentElement.contains(n)); };
                document.elementFromPoint = function(){ return null; };
                document.elementsFromPoint = function(){ return []; };
                document.caretRangeFromPoint = function(){ return null; };
                document.execCommand = function(){ return false; };

                globalThis.NodeFilter = {
                    FILTER_ACCEPT: 1,
                    FILTER_REJECT: 2,
                    FILTER_SKIP: 3,
                    SHOW_ALL: 0xFFFFFFFF,
                    SHOW_ELEMENT: 0x1,
                    SHOW_ATTRIBUTE: 0x2,
                    SHOW_TEXT: 0x4,
                    SHOW_CDATA_SECTION: 0x8,
                    SHOW_PROCESSING_INSTRUCTION: 0x40,
                    SHOW_COMMENT: 0x80,
                    SHOW_DOCUMENT: 0x100,
                    SHOW_DOCUMENT_TYPE: 0x200,
                    SHOW_DOCUMENT_FRAGMENT: 0x400
                };
                document.createTreeWalker = function(root, whatToShow = 0xFFFFFFFF, filter = null) {
                    const mask = whatToShow >>> 0;
                    function testNode(n) {
                        if (!n) return 3;
                        const bit = 1 << ((n.nodeType || 1) - 1);
                        if ((mask & bit) === 0) return 3; // FILTER_SKIP
                        if (typeof filter === 'function') return filter(n);
                        if (filter && typeof filter.acceptNode === 'function') return filter.acceptNode(n);
                        return 1; // FILTER_ACCEPT
                    }
                    const tw = {
                        root: root || null,
                        whatToShow: mask,
                        filter: filter || null,
                        currentNode: root || null,
                        parentNode() {
                            let n = this.currentNode;
                            while (n && n !== this.root) {
                                n = n.parentNode;
                                if (n && testNode(n) === 1) { this.currentNode = n; return n; }
                            }
                            return null;
                        },
                        firstChild() {
                            let n = this.currentNode && this.currentNode.firstChild;
                            while (n) {
                                const res = testNode(n);
                                if (res === 1) { this.currentNode = n; return n; }
                                if (res === 3 && n.firstChild) { n = n.firstChild; continue; }
                                while (n) {
                                    if (n.nextSibling) { n = n.nextSibling; break; }
                                    const p = n.parentNode;
                                    if (!p || p === this.root || p === this.currentNode) return null;
                                    n = p;
                                }
                            }
                            return null;
                        },
                        lastChild() {
                            let n = this.currentNode && this.currentNode.lastChild;
                            while (n) {
                                const res = testNode(n);
                                if (res === 1) { this.currentNode = n; return n; }
                                if (res === 3 && n.lastChild) { n = n.lastChild; continue; }
                                while (n) {
                                    if (n.previousSibling) { n = n.previousSibling; break; }
                                    const p = n.parentNode;
                                    if (!p || p === this.root || p === this.currentNode) return null;
                                    n = p;
                                }
                            }
                            return null;
                        },
                        nextSibling() {
                            let n = this.currentNode;
                            if (!n || n === this.root) return null;
                            for (;;) {
                                let sib = n.nextSibling;
                                while (sib) {
                                    const res = testNode(sib);
                                    if (res === 1) { this.currentNode = sib; return sib; }
                                    if (res === 3 && sib.firstChild) { sib = sib.firstChild; continue; }
                                    sib = sib.nextSibling;
                                }
                                n = n.parentNode;
                                if (!n || n === this.root || testNode(n) === 1) return null;
                            }
                        },
                        previousSibling() {
                            let n = this.currentNode;
                            if (!n || n === this.root) return null;
                            for (;;) {
                                let sib = n.previousSibling;
                                while (sib) {
                                    const res = testNode(sib);
                                    if (res === 1) { this.currentNode = sib; return sib; }
                                    if (res === 3 && sib.lastChild) { sib = sib.lastChild; continue; }
                                    sib = sib.previousSibling;
                                }
                                n = n.parentNode;
                                if (!n || n === this.root || testNode(n) === 1) return null;
                            }
                        },
                        nextNode() {
                            let n = this.currentNode;
                            if (!n) return null;
                            let res = 1;
                            for (;;) {
                                while (res !== 2 && n.firstChild) {
                                    n = n.firstChild;
                                    res = testNode(n);
                                    if (res === 1) { this.currentNode = n; return n; }
                                }
                                let tmp = n;
                                while (tmp) {
                                    if (tmp === this.root) return null;
                                    if (tmp.nextSibling) { n = tmp.nextSibling; break; }
                                    tmp = tmp.parentNode;
                                }
                                if (!tmp) return null;
                                res = testNode(n);
                                if (res === 1) { this.currentNode = n; return n; }
                            }
                        },
                        previousNode() {
                            let n = this.currentNode;
                            while (n && n !== this.root) {
                                let sib = n.previousSibling;
                                while (sib) {
                                    n = sib;
                                    let res = testNode(n);
                                    while (res !== 2 && n.lastChild) {
                                        n = n.lastChild;
                                        res = testNode(n);
                                    }
                                    if (res === 1) { this.currentNode = n; return n; }
                                    sib = n.previousSibling;
                                }
                                if (n === this.root || !n.parentNode) return null;
                                n = n.parentNode;
                                if (testNode(n) === 1) { this.currentNode = n; return n; }
                            }
                            return null;
                        }
                    };
                    return tw;
                };
            })();

            Node.ELEMENT_NODE = 1; Node.TEXT_NODE = 3; Node.COMMENT_NODE = 8;
            Node.DOCUMENT_NODE = 9; Node.DOCUMENT_FRAGMENT_NODE = 11;

            class URLSearchParams {
                constructor(init) {
                    this._pairs = [];
                    if (typeof init === 'string') {
                        const s = init.startsWith('?') ? init.slice(1) : init;
                        if (s) for (const part of s.split('&')) {
                            const i = part.indexOf('=');
                            const k = decodeURIComponent((i < 0 ? part : part.slice(0, i)).replace(/\+/g, ' '));
                            const v = decodeURIComponent((i < 0 ? '' : part.slice(i + 1)).replace(/\+/g, ' '));
                            this._pairs.push([k, v]);
                        }
                    } else if (init && typeof init === 'object') {
                        for (const k of Object.keys(init)) this._pairs.push([k, String(init[k])]);
                    }
                }
                get(k) { const f = this._pairs.find(p => p[0] === k); return f ? f[1] : null; }
                getAll(k) { return this._pairs.filter(p => p[0] === k).map(p => p[1]); }
                has(k) { return this._pairs.some(p => p[0] === k); }
                set(k, v) { this.delete(k); this._pairs.push([String(k), String(v)]); }
                append(k, v) { this._pairs.push([String(k), String(v)]); }
                delete(k) { this._pairs = this._pairs.filter(p => p[0] !== k); }
                entries() { return this._pairs[Symbol.iterator](); }
                keys() { return this._pairs.map(p => p[0])[Symbol.iterator](); }
                values() { return this._pairs.map(p => p[1])[Symbol.iterator](); }
                forEach(cb) { for (const [k, v] of this._pairs) cb(v, k, this); }
                [Symbol.iterator]() { return this.entries(); }
                toString() { return this._pairs.map(([k, v]) => encodeURIComponent(k) + '=' + encodeURIComponent(v)).join('&'); }
            }
            globalThis.URLSearchParams = URLSearchParams;

            class URL {
                constructor(url, base) {
                    const b = base ? (typeof base === 'object' && base.href ? base.href : String(base)) : undefined;
                    const p = __ft_parse_url(String(url), b);
                    if (!p.ok) throw new TypeError('Invalid URL: ' + url);
                    this.href = p.href; this.origin = p.origin; this.protocol = p.protocol;
                    this.host = p.host; this.hostname = p.hostname; this.port = p.port;
                    this.pathname = p.pathname; this.search = p.search; this.hash = p.hash;
                    this.searchParams = new URLSearchParams(p.search);
                }
                toString() { return this.href; }
                toJSON() { return this.href; }
                static createObjectURL() { return 'blob:null/0'; }
                static revokeObjectURL() {}
            }
            globalThis.URL = URL;

            globalThis.history = {
                state: null, length: 1, scrollRestoration: 'auto',
                pushState: function(s, _, u) { this.state = s; if (u) { try { const nu = new URL(u, location.href); location.href = nu.href; location.pathname = nu.pathname; location.search = nu.search; location.hash = nu.hash; } catch {} } },
                replaceState: function(s, _, u) { this.state = s; if (u) { try { const nu = new URL(u, location.href); location.href = nu.href; location.pathname = nu.pathname; location.search = nu.search; location.hash = nu.hash; } catch {} } },
                back: function(){}, forward: function(){}, go: function(){}
            };

            class Event {
                constructor(type, init = {}) {
                    this.type = String(type);
                    this.bubbles = !!init.bubbles;
                    this.cancelable = !!init.cancelable;
                    this.composed = !!init.composed;
                    this._target = null;
                    this._currentTarget = null;
                    this._eventPhase = 0;
                    this._defaultPrevented = false;
                    this._stopped = false;
                    this._immediateStopped = false;
                    this._inPassiveListener = false;
                    this._isTrusted = false;
                    this._composedPath = null;
                    this.timeStamp = performance.now();
                }
                get target() { return this._target; }
                get srcElement() { return this._target; }
                get currentTarget() { return this._currentTarget; }
                get eventPhase() { return this._eventPhase; }
                get defaultPrevented() { return this._defaultPrevented; }
                get isTrusted() { return this._isTrusted; }
                get cancelBubble() { return this._stopped; }
                set cancelBubble(v) { if (v) this._stopped = true; }
                get returnValue() { return !this._defaultPrevented; }
                set returnValue(v) { if (!v) this.preventDefault(); }
                preventDefault() {
                    if (this.cancelable && !this._inPassiveListener)
                        this._defaultPrevented = true;
                }
                stopPropagation() { this._stopped = true; }
                stopImmediatePropagation() { this._stopped = true; this._immediateStopped = true; }
                composedPath() { return this._composedPath ? this._composedPath.slice() : []; }
            }
            Event.NONE = Event.prototype.NONE = 0;
            Event.CAPTURING_PHASE = Event.prototype.CAPTURING_PHASE = 1;
            Event.AT_TARGET = Event.prototype.AT_TARGET = 2;
            Event.BUBBLING_PHASE = Event.prototype.BUBBLING_PHASE = 3;
            class CustomEvent extends Event {
                constructor(type, init = {}) { super(type, init); this.detail = init.detail !== undefined ? init.detail : null; }
            }
            class UIEvent extends Event {
                constructor(type, init = {}) { super(type, init); this.view = init.view || window; this.detail = init.detail || 0; }
            }
            class MouseEvent extends UIEvent {
                constructor(type, init = {}) {
                    super(type, init);
                    this.button = init.button || 0; this.buttons = init.buttons || 0;
                    this.clientX = init.clientX || 0; this.clientY = init.clientY || 0;
                    this.pageX = init.pageX || 0; this.pageY = init.pageY || 0;
                    this.metaKey = !!init.metaKey; this.ctrlKey = !!init.ctrlKey;
                    this.shiftKey = !!init.shiftKey; this.altKey = !!init.altKey;
                }
            }
            class PointerEvent extends MouseEvent {
                constructor(type, init = {}) {
                    super(type, init);
                    this.pointerId = init.pointerId || 1; this.pointerType = init.pointerType || 'mouse';
                    this.isPrimary = init.isPrimary !== undefined ? !!init.isPrimary : true;
                }
            }
            class KeyboardEvent extends UIEvent {
                constructor(type, init = {}) {
                    super(type, init);
                    this.key = init.key || ''; this.code = init.code || '';
                    this.keyCode = init.keyCode || 0; this.which = init.which || this.keyCode;
                    this.metaKey = !!init.metaKey; this.ctrlKey = !!init.ctrlKey;
                    this.shiftKey = !!init.shiftKey; this.altKey = !!init.altKey;
                    this.repeat = !!init.repeat; this.isComposing = !!init.isComposing;
                }
            }
            class InputEvent extends UIEvent {
                constructor(type, init = {}) {
                    super(type, init);
                    this.data = init.data !== undefined ? init.data : null;
                    this.inputType = init.inputType || '';
                    this.isComposing = !!init.isComposing;
                }
            }
            class FocusEvent extends UIEvent {
                constructor(type, init = {}) { super(type, init); this.relatedTarget = init.relatedTarget || null; }
            }
            class WheelEvent extends MouseEvent {
                constructor(type, init = {}) { super(type, init); this.deltaX = init.deltaX || 0; this.deltaY = init.deltaY || 0; this.deltaMode = init.deltaMode || 0; }
            }
            class TouchEvent extends UIEvent {}
            class SubmitEvent extends Event {
                constructor(type, init = {}) { super(type, init); this.submitter = init.submitter || null; }
            }
            class ClipboardEvent extends Event {
                constructor(type, init = {}) { super(type, init); this.clipboardData = init.clipboardData || null; }
            }
            class Animation {
                constructor() { this.playState = 'finished'; this.finished = Promise.resolve(this); }
                cancel(){} finish(){} play(){} pause(){}
            }
            class CSSTransition extends Animation {}
            class CSSAnimation extends Animation {}
            globalThis.Event = Event;
            globalThis.CustomEvent = CustomEvent;
            globalThis.UIEvent = UIEvent;
            globalThis.MouseEvent = MouseEvent;
            globalThis.PointerEvent = PointerEvent;
            globalThis.KeyboardEvent = KeyboardEvent;
            globalThis.InputEvent = InputEvent;
            globalThis.FocusEvent = FocusEvent;
            globalThis.WheelEvent = WheelEvent;
            globalThis.TouchEvent = TouchEvent;
            globalThis.SubmitEvent = SubmitEvent;
            globalThis.ClipboardEvent = ClipboardEvent;
            globalThis.Animation = Animation;
            globalThis.CSSTransition = CSSTransition;
            globalThis.CSSAnimation = CSSAnimation;

            const NativeEventTarget = globalThis.EventTarget;
            globalThis.EventTarget = class EventTarget {
                constructor() { this._ftListeners = new Map(); }
                addEventListener(type, fn, opts = {}) {
                    if (!fn) return;
                    type = String(type);
                    const capture = typeof opts === 'boolean' ? opts : !!(opts && opts.capture);
                    const once = typeof opts === 'object' && !!(opts && opts.once);
                    const list = this._ftListeners.get(type) || [];
                    if (!list.some(e => e.fn === fn && e.capture === capture)) {
                        list.push({ fn, capture, once });
                        this._ftListeners.set(type, list);
                    }
                    const signal = typeof opts === 'object' && opts && opts.signal;
                    if (signal && typeof signal.addEventListener === 'function')
                        signal.addEventListener('abort', () => this.removeEventListener(type, fn, capture), { once: true });
                }
                removeEventListener(type, fn, opts = {}) {
                    const capture = typeof opts === 'boolean' ? opts : !!(opts && opts.capture);
                    const list = this._ftListeners.get(String(type));
                    if (list) this._ftListeners.set(String(type), list.filter(e => e.fn !== fn || e.capture !== capture));
                }
                dispatchEvent(ev) {
                    if (!ev || !ev.type) return true;
                    ev._target = this; ev._currentTarget = this; ev._eventPhase = 2;
                    const idl = this['on' + ev.type];
                    try { if (typeof idl === 'function') idl.call(this, ev); }
                    catch (e) { console.error(e); }
                    for (const entry of (this._ftListeners.get(String(ev.type)) || []).slice()) {
                        if (ev._immediateStopped) break;
                        if (entry.once) this.removeEventListener(ev.type, entry.fn, entry.capture);
                        try {
                            if (typeof entry.fn === 'function') entry.fn.call(this, ev);
                            else if (entry.fn && typeof entry.fn.handleEvent === 'function') entry.fn.handleEvent(ev);
                        } catch (e) { console.error(e); }
                    }
                    return !ev.defaultPrevented;
                }
            };
            Object.setPrototypeOf(NativeEventTarget.prototype, globalThis.EventTarget.prototype);

            class ErrorEvent extends Event {
                constructor(type, init = {}) {
                    super(type, init);
                    this.message = init.message !== undefined ? String(init.message) : '';
                    this.filename = init.filename !== undefined ? String(init.filename) : '';
                    this.lineno = Number(init.lineno) || 0;
                    this.colno = Number(init.colno) || 0;
                    this.error = init.error !== undefined ? init.error : null;
                }
            }
            globalThis.ErrorEvent = ErrorEvent;
            globalThis.reportError = function(err) {
                const ev = new ErrorEvent('error', {
                    bubbles: false,
                    cancelable: true,
                    error: err,
                    message: err && err.message ? String(err.message) : String(err)
                });
                const notPrevented = window.dispatchEvent(ev);
                if (notPrevented) console.error(err);
            };

            class VisualViewport extends globalThis.EventTarget {
                get offsetLeft() { return 0; }
                get offsetTop() { return 0; }
                get pageLeft() { return window.scrollX || 0; }
                get pageTop() { return window.scrollY || 0; }
                get width() { return window.innerWidth || 1024; }
                get height() { return window.innerHeight || 768; }
                get scale() { return 1; }
            }
            globalThis.VisualViewport = VisualViewport;
            globalThis.visualViewport = new VisualViewport();

            document.fonts = {
                status: 'loaded',
                size: 0,
                ready: Promise.resolve(),
                check: function() { return true; },
                load: function() { return Promise.resolve([]); },
                addEventListener: function() {},
                removeEventListener: function() {},
                forEach: function() {},
                [Symbol.iterator]: function*() {}
            };
            Object.defineProperty(document, 'childNodes', {
                get() { return document.documentElement ? [document.documentElement] : []; },
                configurable: true
            });
            Object.defineProperty(document, 'children', {
                get() { return document.documentElement ? [document.documentElement] : []; },
                configurable: true
            });
            Object.defineProperty(document, 'scripts', {
                get() { return document.getElementsByTagName('script'); },
                configurable: true
            });
            Object.defineProperty(document, 'links', {
                get() { return document.querySelectorAll('a[href], area[href]'); },
                configurable: true
            });
            Object.defineProperty(document, 'images', {
                get() { return document.getElementsByTagName('img'); },
                configurable: true
            });
            Object.defineProperty(document, 'forms', {
                get() { return document.getElementsByTagName('form'); },
                configurable: true
            });
            document.appendChild = function(n) { return document.body ? document.body.appendChild(n) : n; };
            document.insertBefore = function(n, ref) { return document.body ? document.body.insertBefore(n, ref) : n; };
            document.removeChild = function(n) { return (n && n.parentNode) ? n.parentNode.removeChild(n) : n; };
            document.replaceChild = function(n, old) { return (old && old.parentNode) ? old.parentNode.replaceChild(n, old) : old; };

            Element.prototype.insertAdjacentElement = function(pos, el) {
                if (!el) return null;
                const p = String(pos).toLowerCase();
                if (p === 'beforebegin') { if (this.parentNode) this.parentNode.insertBefore(el, this); }
                else if (p === 'afterbegin') { this.insertBefore(el, this.firstChild); }
                else if (p === 'beforeend') { this.appendChild(el); }
                else if (p === 'afterend') { if (this.parentNode) this.parentNode.insertBefore(el, this.nextSibling); }
                return el;
            };
            Element.prototype.insertAdjacentText = function(pos, text) {
                const tn = document.createTextNode(String(text));
                this.insertAdjacentElement(pos, tn);
            };
            Element.prototype.insertAdjacentHTML = function(pos, html) {
                const d = document.createElement('div');
                d.innerHTML = String(html);
                const frag = document.createDocumentFragment();
                while (d.firstChild) frag.appendChild(d.firstChild);
                const p = String(pos).toLowerCase();
                if (p === 'beforebegin') { if (this.parentNode) this.parentNode.insertBefore(frag, this); }
                else if (p === 'afterbegin') { this.insertBefore(frag, this.firstChild); }
                else if (p === 'beforeend') { this.appendChild(frag); }
                else if (p === 'afterend') { if (this.parentNode) this.parentNode.insertBefore(frag, this.nextSibling); }
            };

            (function(){
                const nativePerf = globalThis.performance;
                const nativeNow = (nativePerf && typeof nativePerf.now === 'function')
                    ? nativePerf.now.bind(nativePerf) : () => 0;
                const originTime = Date.now() - nativeNow();
                const entries = [];
                const observers = new Set();

                class PerformanceEntry {
                    constructor(name = '', entryType = '', startTime = 0, duration = 0) {
                        this.name = String(name);
                        this.entryType = String(entryType);
                        this.startTime = Number(startTime) || 0;
                        this.duration = Number(duration) || 0;
                    }
                    toJSON() {
                        return {
                            name: this.name,
                            entryType: this.entryType,
                            startTime: this.startTime,
                            duration: this.duration
                        };
                    }
                }
                class PerformanceMark extends PerformanceEntry {
                    constructor(name, options = {}) {
                        const st = (options && options.startTime !== undefined)
                            ? Number(options.startTime) : nativeNow();
                        super(name, 'mark', st, 0);
                        this.detail = options && 'detail' in options ? options.detail : null;
                    }
                    toJSON() {
                        return Object.assign(super.toJSON(), { detail: this.detail });
                    }
                }
                class PerformanceMeasure extends PerformanceEntry {
                    constructor(name, startTime, duration, detail = null) {
                        super(name, 'measure', startTime, duration);
                        this.detail = detail;
                    }
                    toJSON() {
                        return Object.assign(super.toJSON(), { detail: this.detail });
                    }
                }
                class PerformanceNavigationTiming extends PerformanceEntry {
                    constructor() {
                        super(globalThis.location ? globalThis.location.href : '', 'navigation', 0, 0);
                        this.type = 'navigate';
                        this.redirectCount = 0;
                        this.startTime = 0;
                        this.fetchStart = 0;
                        this.domainLookupStart = 0;
                        this.domainLookupEnd = 0;
                        this.connectStart = 0;
                        this.connectEnd = 0;
                        this.requestStart = 0;
                        this.responseStart = 0;
                        this.responseEnd = 0;
                        this.domInteractive = 0;
                        this.domContentLoadedEventStart = 0;
                        this.domContentLoadedEventEnd = 0;
                        this.domComplete = 0;
                        this.loadEventStart = 0;
                        this.loadEventEnd = 0;
                        this.transferSize = 0;
                        this.encodedBodySize = 0;
                        this.decodedBodySize = 0;
                    }
                }
                class PerformanceObserverEntryList {
                    constructor(list) { this._list = list.slice(); }
                    getEntries() { return this._list.slice(); }
                    getEntriesByType(type) { return this._list.filter(e => e.entryType === String(type)); }
                    getEntriesByName(name, type) {
                        const n = String(name);
                        return this._list.filter(e => e.name === n && (type === undefined || e.entryType === String(type)));
                    }
                }
                class PerformanceObserver {
                    constructor(cb) {
                        this._cb = typeof cb === 'function' ? cb : null;
                        this._types = new Set();
                        this._queue = [];
                        this._scheduled = false;
                    }
                    observe(opts = {}) {
                        if (!opts || typeof opts !== 'object') return;
                        if (Array.isArray(opts.entryTypes)) {
                            for (const t of opts.entryTypes) this._types.add(String(t));
                        } else if (opts.type) {
                            this._types.add(String(opts.type));
                        }
                        observers.add(this);
                        if (opts.buffered && this._cb) {
                            const matched = entries.filter(e => this._types.has(e.entryType));
                            if (matched.length) this._enqueue(matched);
                        }
                    }
                    disconnect() {
                        observers.delete(this);
                        this._types.clear();
                        this._queue.length = 0;
                    }
                    takeRecords() {
                        const out = this._queue.slice();
                        this._queue.length = 0;
                        return out;
                    }
                    _enqueue(list) {
                        for (const e of list) this._queue.push(e);
                        if (!this._scheduled && this._cb) {
                            this._scheduled = true;
                            queueMicrotask(() => {
                                this._scheduled = false;
                                if (!this._queue.length || !this._cb) return;
                                const batch = this._queue.splice(0, this._queue.length);
                                try {
                                    this._cb(new PerformanceObserverEntryList(batch), this);
                                } catch (err) {
                                    console.error(err);
                                }
                            });
                        }
                    }
                    static supportedEntryTypes = ['mark', 'measure', 'navigation', 'resource', 'paint', 'longtask'];
                }

                function notifyObservers(entry) {
                    for (const obs of observers) {
                        if (obs._types.has(entry.entryType)) obs._enqueue([entry]);
                    }
                }

                const navEntry = new PerformanceNavigationTiming();
                entries.push(navEntry);

                const navStart = Math.floor(originTime);
                const legacyTiming = {
                    navigationStart: navStart,
                    fetchStart: navStart,
                    domainLookupStart: navStart,
                    domainLookupEnd: navStart,
                    connectStart: navStart,
                    connectEnd: navStart,
                    requestStart: navStart,
                    responseStart: navStart,
                    responseEnd: navStart,
                    domLoading: navStart,
                    domInteractive: navStart,
                    domContentLoadedEventStart: navStart,
                    domContentLoadedEventEnd: navStart,
                    domComplete: navStart,
                    loadEventStart: navStart,
                    loadEventEnd: navStart,
                    toJSON() { return Object.assign({}, this); }
                };

                function resolveMarkTime(ref) {
                    if (typeof ref === 'number') return ref;
                    if (ref === undefined || ref === null) return 0;
                    const name = String(ref);
                    for (let i = entries.length - 1; i >= 0; --i) {
                        if (entries[i].entryType === 'mark' && entries[i].name === name)
                            return entries[i].startTime;
                    }
                    if (name in legacyTiming && typeof legacyTiming[name] === 'number')
                        return Math.max(0, legacyTiming[name] - originTime);
                    return 0;
                }

                class Performance extends globalThis.EventTarget {
                    constructor() {
                        super();
                        this.timeOrigin = originTime;
                        this.timing = legacyTiming;
                        this.navigation = { type: 0, redirectCount: 0, TYPE_NAVIGATE: 0, TYPE_RELOAD: 1, TYPE_BACK_FORWARD: 2, TYPE_RESERVED: 255 };
                        this.eventCounts = new Map();
                    }
                    now() { return nativeNow(); }
                    mark(name, options) {
                        const m = new PerformanceMark(name, options);
                        entries.push(m);
                        notifyObservers(m);
                        return m;
                    }
                    measure(name, startOrOptions, endMark) {
                        let startTime = 0;
                        let endTime = nativeNow();
                        let duration = 0;
                        let detail = null;
                        if (startOrOptions && typeof startOrOptions === 'object') {
                            detail = 'detail' in startOrOptions ? startOrOptions.detail : null;
                            const hasStart = startOrOptions.start !== undefined;
                            const hasEnd = startOrOptions.end !== undefined;
                            const hasDur = startOrOptions.duration !== undefined;
                            if (hasStart) startTime = resolveMarkTime(startOrOptions.start);
                            if (hasEnd) endTime = resolveMarkTime(startOrOptions.end);
                            if (hasDur) {
                                duration = Number(startOrOptions.duration) || 0;
                                if (!hasStart && hasEnd) startTime = endTime - duration;
                            } else {
                                duration = endTime - startTime;
                            }
                        } else {
                            if (startOrOptions !== undefined) startTime = resolveMarkTime(startOrOptions);
                            if (endMark !== undefined) endTime = resolveMarkTime(endMark);
                            duration = endTime - startTime;
                        }
                        const m = new PerformanceMeasure(name, startTime, duration, detail);
                        entries.push(m);
                        notifyObservers(m);
                        return m;
                    }
                    clearMarks(name) {
                        for (let i = entries.length - 1; i >= 0; --i) {
                            if (entries[i].entryType === 'mark' && (name === undefined || entries[i].name === String(name)))
                                entries.splice(i, 1);
                        }
                    }
                    clearMeasures(name) {
                        for (let i = entries.length - 1; i >= 0; --i) {
                            if (entries[i].entryType === 'measure' && (name === undefined || entries[i].name === String(name)))
                                entries.splice(i, 1);
                        }
                    }
                    clearResourceTimings() {}
                    setResourceTimingBufferSize() {}
                    getEntries() { return entries.slice(); }
                    getEntriesByType(type) { return entries.filter(e => e.entryType === String(type)); }
                    getEntriesByName(name, type) {
                        const n = String(name);
                        return entries.filter(e => e.name === n && (type === undefined || e.entryType === String(type)));
                    }
                    toJSON() { return { timeOrigin: this.timeOrigin, timing: this.timing, navigation: this.navigation }; }
                }

                globalThis.PerformanceEntry = PerformanceEntry;
                globalThis.PerformanceMark = PerformanceMark;
                globalThis.PerformanceMeasure = PerformanceMeasure;
                globalThis.PerformanceNavigationTiming = PerformanceNavigationTiming;
                globalThis.PerformanceObserverEntryList = PerformanceObserverEntryList;
                globalThis.PerformanceObserver = PerformanceObserver;
                globalThis.Performance = Performance;
                globalThis.performance = new Performance();
            })();

            class MediaQueryListEvent extends Event {
                constructor(type, init = {}) {
                    super(type, init);
                    this.matches = !!init.matches;
                    this.media = init.media !== undefined ? String(init.media) : '';
                }
            }
            globalThis.MediaQueryListEvent = MediaQueryListEvent;

            (function(){
                const tracked = new Set();
                function parseLen(raw, vw, vh) {
                    const m = /^\s*(-?\d+(?:\.\d+)?|\.\d+)\s*(px|rem|em|vw|dvw|svw|lvw|vh|dvh|svh|lvh)?\s*$/i.exec(raw);
                    if (!m) return NaN;
                    const n = parseFloat(m[1]);
                    const u = (m[2] || 'px').toLowerCase();
                    if (u === 'px') return n;
                    if (u === 'rem' || u === 'em') return n * 16;
                    if (u === 'vw' || u === 'dvw' || u === 'svw' || u === 'lvw') return n * vw / 100;
                    if (u === 'vh' || u === 'dvh' || u === 'svh' || u === 'lvh') return n * vh / 100;
                    return NaN;
                }
                function evalFeature(feat, vw, vh, dark) {
                    const f = feat.trim().toLowerCase();
                    if (!f) return true;
                    // Range syntax: width >= 48rem, 600px <= width <= 900px, height < 700px
                    const rng = /^(?:(\S+)\s*(<=?|>=?)\s*)?(width|height)\s*(<=?|>=?)\s*(\S+)$/.exec(f);
                    if (rng) {
                        const cur = rng[3] === 'width' ? vw : vh;
                        const cmp = (a, op, b) => op === '<' ? a < b : op === '<=' ? a <= b : op === '>' ? a > b : a >= b;
                        if (rng[1]) {
                            const lv = parseLen(rng[1], vw, vh);
                            if (Number.isNaN(lv) || !cmp(lv, rng[2], cur)) return false;
                        }
                        const rv = parseLen(rng[5], vw, vh);
                        return !Number.isNaN(rv) && cmp(cur, rng[4], rv);
                    }
                    const ci = f.indexOf(':');
                    if (ci < 0) {
                        if (f === 'color' || f === 'hover' || f === 'any-hover' || f === 'pointer' || f === 'any-pointer') return true;
                        return false;
                    }
                    const k = f.slice(0, ci).trim();
                    const v = f.slice(ci + 1).trim();
                    if (k === 'min-width') { const px = parseLen(v, vw, vh); return !Number.isNaN(px) && vw >= px; }
                    if (k === 'max-width') { const px = parseLen(v, vw, vh); return !Number.isNaN(px) && vw <= px; }
                    if (k === 'min-height') { const px = parseLen(v, vw, vh); return !Number.isNaN(px) && vh >= px; }
                    if (k === 'max-height') { const px = parseLen(v, vw, vh); return !Number.isNaN(px) && vh <= px; }
                    if (k === 'width') { const px = parseLen(v, vw, vh); return !Number.isNaN(px) && vw === px; }
                    if (k === 'height') { const px = parseLen(v, vw, vh); return !Number.isNaN(px) && vh === px; }
                    if (k === 'prefers-color-scheme') return dark ? (v === 'dark') : (v === 'light');
                    if (k === 'prefers-reduced-motion') return v === 'no-preference';
                    if (k === 'hover' || k === 'any-hover') return v === 'hover';
                    if (k === 'pointer' || k === 'any-pointer') return v === 'fine';
                    if (k === 'display-mode') return v === 'browser';
                    if (k === 'orientation') return v === 'landscape' ? (vw >= vh) : (v === 'portrait' ? (vh > vw) : false);
                    return false;
                }
                function evalSingle(part, vw, vh, dark) {
                    let s = part.trim();
                    if (!s) return false;
                    let neg = false;
                    if (/^not\s+/i.test(s)) { neg = true; s = s.replace(/^not\s+/i, '').trim(); }
                    else if (/^only\s+/i.test(s)) { s = s.replace(/^only\s+/i, '').trim(); }
                    // Split top-level 'and'
                    const tokens = [];
                    let depth = 0, start = 0;
                    for (let i = 0; i <= s.length; i++) {
                        const ch = s[i];
                        if (ch === '(') depth++;
                        else if (ch === ')' && depth > 0) depth--;
                        if (depth === 0 && (i === s.length || /\s/.test(ch))) {
                            if (i > start) tokens.push(s.slice(start, i));
                            start = i + 1;
                        }
                    }
                    // Group tokens between 'and' keywords
                    const clauses = [];
                    let cur = [];
                    for (const tok of tokens) {
                        if (tok.toLowerCase() === 'and') {
                            if (cur.length) { clauses.push(cur.join(' ')); cur = []; }
                        } else {
                            cur.push(tok);
                        }
                    }
                    if (cur.length) clauses.push(cur.join(' '));
                    let ok = true;
                    for (const cl of clauses) {
                        const t = cl.trim();
                        const tl = t.toLowerCase();
                        if (tl === 'all' || tl === 'screen') continue;
                        if (tl === 'print' || tl === 'speech') { ok = false; break; }
                        const inner = (t.startsWith('(') && t.endsWith(')')) ? t.slice(1, -1) : t;
                        if (!evalFeature(inner, vw, vh, dark)) { ok = false; break; }
                    }
                    return neg ? !ok : ok;
                }
                function evalMediaQuery(q) {
                    const str = String(q || '').trim();
                    if (!str) return false;
                    const vw = window.innerWidth || 1100;
                    const vh = window.innerHeight || 760;
                    const dark = !!__ft_is_dark_mode();
                    // Split top-level commas
                    const parts = [];
                    let depth = 0, start = 0;
                    for (let i = 0; i <= str.length; i++) {
                        const ch = str[i];
                        if (ch === '(') depth++;
                        else if (ch === ')' && depth > 0) depth--;
                        if (depth === 0 && (i === str.length || ch === ',')) {
                            parts.push(str.slice(start, i));
                            start = i + 1;
                        }
                    }
                    return parts.some(p => evalSingle(p, vw, vh, dark));
                }
                class MediaQueryList {
                    constructor(media) {
                        this.media = String(media || '');
                        this._matches = evalMediaQuery(this.media);
                        this._onchange = null;
                        this._ls = [];
                    }
                    get matches() {
                        const cur = evalMediaQuery(this.media);
                        if (!tracked.has(this)) this._matches = cur;
                        return cur;
                    }
                    get onchange() { return this._onchange; }
                    set onchange(fn) {
                        this._onchange = typeof fn === 'function' ? fn : null;
                        this._syncTracking();
                    }
                    _syncTracking() {
                        if (this._ls.length > 0 || this._onchange) {
                            this._matches = evalMediaQuery(this.media);
                            tracked.add(this);
                        } else {
                            tracked.delete(this);
                        }
                    }
                    addEventListener(type, fn, opts) {
                        if (type !== 'change' || !fn) return;
                        const once = !!(opts && typeof opts === 'object' && opts.once);
                        const sig = opts && typeof opts === 'object' ? opts.signal : null;
                        if (sig && sig.aborted) return;
                        if (this._ls.some(e => e.fn === fn)) return;
                        this._ls.push({ fn, once });
                        this._syncTracking();
                        if (sig && typeof sig.addEventListener === 'function')
                            sig.addEventListener('abort', () => this.removeEventListener('change', fn), { once: true });
                    }
                    removeEventListener(type, fn) {
                        if (type !== 'change') return;
                        this._ls = this._ls.filter(e => e.fn !== fn);
                        this._syncTracking();
                    }
                    addListener(fn) { this.addEventListener('change', fn); }
                    removeListener(fn) { this.removeEventListener('change', fn); }
                    dispatchEvent(ev) {
                        if (!ev || ev.type !== 'change') return true;
                        ev._target = this;
                        ev._currentTarget = this;
                        ev._eventPhase = 2;
                        if (typeof this._onchange === 'function') {
                            try { this._onchange.call(this, ev); } catch (e) { console.error(e); }
                        }
                        for (const entry of this._ls.slice()) {
                            if (entry.once) this.removeEventListener('change', entry.fn);
                            try {
                                if (typeof entry.fn === 'function') entry.fn.call(this, ev);
                                else if (entry.fn && typeof entry.fn.handleEvent === 'function') entry.fn.handleEvent(ev);
                            } catch (e) { console.error(e); }
                            if (ev._immediateStopped) break;
                        }
                        ev._currentTarget = null;
                        return !ev.defaultPrevented;
                    }
                }
                globalThis.MediaQueryList = MediaQueryList;
                globalThis.matchMedia = function(q) { return new MediaQueryList(q); };
                globalThis.__ftNotifyViewportChange = function() {
                    for (const mql of Array.from(tracked)) {
                        const next = evalMediaQuery(mql.media);
                        if (next !== mql._matches) {
                            mql._matches = next;
                            mql.dispatchEvent(new MediaQueryListEvent('change', { matches: next, media: mql.media }));
                        }
                    }
                    window.dispatchEvent(new Event('resize'));
                };
            })();
            (function(){
                function normLocale(locales) {
                    const first = Array.isArray(locales) ? locales[0] : locales;
                    if (!first) return 'en-US';
                    const s = String(first).trim();
                    return s || 'en-US';
                }
                class Locale {
                    constructor(tag, options = {}) {
                        const raw = String(tag || 'en-US').replace(/_/g, '-');
                        const parts = raw.split('-');
                        this.language = (options.language || parts[0] || 'en').toLowerCase();
                        let script = options.script || '';
                        let region = options.region || '';
                        for (let i = 1; i < parts.length; ++i) {
                            const p = parts[i];
                            if (!script && p.length === 4 && /^[A-Za-z]+$/.test(p))
                                script = p[0].toUpperCase() + p.slice(1).toLowerCase();
                            else if (!region && (p.length === 2 || (p.length === 3 && /^\d+$/.test(p))))
                                region = p.toUpperCase();
                        }
                        this.script = script || undefined;
                        this.region = region || undefined;
                        this.baseName = [this.language, this.script, this.region].filter(Boolean).join('-');
                    }
                    maximize() { return this; }
                    minimize() { return this; }
                    toString() { return this.baseName; }
                }
                function NumberFormat(locales, options = {}) {
                    if (!(this instanceof NumberFormat)) return new NumberFormat(locales, options);
                    this._locale = normLocale(locales);
                    this.options = Object.assign({}, options || {});
                }
                NumberFormat.prototype._formatRaw = function(value) {
                    let n = Number(value);
                    if (!Number.isFinite(n)) return { text: String(n), compact: '' };
                    let compact = '';
                    if (this.options.notation === 'compact') {
                        const abs = Math.abs(n);
                        if (abs >= 1e12) { n /= 1e12; compact = 'T'; }
                        else if (abs >= 1e9) { n /= 1e9; compact = 'B'; }
                        else if (abs >= 1e6) { n /= 1e6; compact = 'M'; }
                        else if (abs >= 1e3) { n /= 1e3; compact = 'K'; }
                    }
                    if (this.options.style === 'percent') n *= 100;
                    const min = this.options.minimumFractionDigits ?? 0;
                    const max = this.options.maximumFractionDigits ?? (compact ? 1 : Math.max(min, 3));
                    let out = n.toFixed(max);
                    if (out.includes('.')) {
                        const parts = out.split('.');
                        parts[1] = parts[1].replace(/0+$/, '').padEnd(min, '0');
                        out = parts[1] ? parts.join('.') : parts[0];
                    }
                    return { text: out, compact };
                };
                NumberFormat.prototype.format = function(value) {
                    const r = this._formatRaw(value);
                    let s = r.text + r.compact;
                    if (this.options.style === 'percent') s += '%';
                    else if (this.options.style === 'currency' && this.options.currency)
                        s = this.options.currency + ' ' + s;
                    return s;
                };
                NumberFormat.prototype.formatToParts = function(value) {
                    const r = this._formatRaw(value);
                    const parts = [];
                    let txt = r.text;
                    if (txt.startsWith('-')) {
                        parts.push({ type: 'minusSign', value: '-' });
                        txt = txt.slice(1);
                    }
                    const dot = txt.indexOf('.');
                    if (dot >= 0) {
                        parts.push({ type: 'integer', value: txt.slice(0, dot) });
                        parts.push({ type: 'decimal', value: '.' });
                        parts.push({ type: 'fraction', value: txt.slice(dot + 1) });
                    } else {
                        parts.push({ type: 'integer', value: txt });
                    }
                    if (r.compact) parts.push({ type: 'compact', value: r.compact });
                    if (this.options.style === 'percent') parts.push({ type: 'percentSign', value: '%' });
                    return parts;
                };
                NumberFormat.prototype.resolvedOptions = function() {
                    const min = this.options.minimumFractionDigits ?? 0;
                    const max = this.options.maximumFractionDigits ?? Math.max(min, 3);
                    return {
                        locale: this._locale,
                        numberingSystem: 'latn',
                        style: this.options.style || 'decimal',
                        notation: this.options.notation || 'standard',
                        minimumIntegerDigits: this.options.minimumIntegerDigits ?? 1,
                        minimumFractionDigits: min,
                        maximumFractionDigits: max,
                        minimumSignificantDigits: this.options.minimumSignificantDigits,
                        maximumSignificantDigits: this.options.maximumSignificantDigits,
                        roundingPriority: this.options.roundingPriority || 'auto',
                        useGrouping: this.options.useGrouping !== false
                    };
                };
                NumberFormat.supportedLocalesOf = function(locales) { return Array.isArray(locales) ? locales.slice() : locales ? [String(locales)] : []; };

                function DateTimeFormat(locales, options = {}) {
                    if (!(this instanceof DateTimeFormat)) return new DateTimeFormat(locales, options);
                    this._locale = normLocale(locales);
                    this.options = Object.assign({}, options || {});
                }
                DateTimeFormat.prototype.format = function(value) {
                    const d = value === undefined ? new Date() : new Date(value);
                    return Number.isNaN(d.getTime()) ? 'Invalid Date' : d.toLocaleString();
                };
                DateTimeFormat.prototype.formatToParts = function(value) {
                    return [{ type: 'literal', value: this.format(value) }];
                };
                DateTimeFormat.prototype.resolvedOptions = function() {
                    return Object.assign({
                        locale: this._locale,
                        calendar: 'gregory',
                        numberingSystem: 'latn',
                        timeZone: 'UTC'
                    }, this.options);
                };
                DateTimeFormat.supportedLocalesOf = function(locales) { return Array.isArray(locales) ? locales.slice() : locales ? [String(locales)] : []; };
                class Segmenter {
                    constructor(locales, options = {}) {
                        this._locale = normLocale(locales);
                        this._granularity = (options && options.granularity) ? String(options.granularity) : 'grapheme';
                    }
                    segment(input) {
                        const str = String(input ?? '');
                        const gran = this._granularity;
                        const items = [];
                        if (gran === 'word') {
                            const re = /[A-Za-z0-9_\u00C0-\uFFFF]+|[^A-Za-z0-9_\u00C0-\uFFFF]/g;
                            let m;
                            while ((m = re.exec(str)) !== null) {
                                items.push({
                                    segment: m[0],
                                    index: m.index,
                                    input: str,
                                    isWordLike: /[A-Za-z0-9_\u00C0-\uFFFF]/.test(m[0])
                                });
                            }
                        } else if (gran === 'sentence') {
                            const re = /[^.!?\n]+[.!?\n]*\s*/g;
                            let m;
                            while ((m = re.exec(str)) !== null) {
                                items.push({ segment: m[0], index: m.index, input: str });
                            }
                        } else {
                            let i = 0;
                            for (const ch of str) {
                                items.push({ segment: ch, index: i, input: str });
                                i += ch.length;
                            }
                        }
                        return {
                            [Symbol.iterator]() { return items[Symbol.iterator](); },
                            containing(codeUnitIndex) {
                                const idx = Math.trunc(Number(codeUnitIndex) || 0);
                                if (idx < 0 || idx >= str.length) return undefined;
                                for (const it of items) {
                                    if (idx >= it.index && idx < it.index + it.segment.length)
                                        return it;
                                }
                                return undefined;
                            }
                        };
                    }
                    resolvedOptions() { return { locale: this._locale, granularity: this._granularity }; }
                    static supportedLocalesOf(locales) { return Array.isArray(locales) ? locales.slice() : locales ? [String(locales)] : []; }
                }
                function Collator(locales, options = {}) {
                    if (!(this instanceof Collator)) return new Collator(locales, options);
                    this._locale = normLocale(locales);
                    this.options = Object.assign({}, options || {});
                    const sens = this.options.sensitivity || 'variant';
                    this.compare = (a, b) => {
                        let sa = String(a ?? ''), sb = String(b ?? '');
                        if (sens === 'base' || sens === 'accent') { sa = sa.toLowerCase(); sb = sb.toLowerCase(); }
                        return sa < sb ? -1 : sa > sb ? 1 : 0;
                    };
                }
                Collator.prototype.resolvedOptions = function() {
                    return Object.assign({
                        locale: this._locale,
                        usage: 'sort',
                        sensitivity: 'variant',
                        ignorePunctuation: false,
                        collation: 'default',
                        numeric: false,
                        caseFirst: 'false'
                    }, this.options);
                };
                Collator.supportedLocalesOf = function(locales) { return Array.isArray(locales) ? locales.slice() : locales ? [String(locales)] : []; };
                class DisplayNames {
                    constructor(locales, options = {}) {
                        this._locale = normLocale(locales);
                        this.options = Object.assign({}, options || {});
                    }
                    of(code) { return String(code ?? ''); }
                    resolvedOptions() {
                        return Object.assign({
                            locale: this._locale,
                            style: 'long',
                            type: 'language',
                            fallback: 'code'
                        }, this.options);
                    }
                    static supportedLocalesOf(locales) { return Array.isArray(locales) ? locales.slice() : locales ? [String(locales)] : []; }
                }
                class ListFormat {
                    constructor(locales, options = {}) {
                        this._locale = normLocale(locales);
                        this.options = Object.assign({}, options || {});
                    }
                    format(list) {
                        const arr = Array.from(list || []).map(String);
                        if (arr.length <= 1) return arr[0] || '';
                        const conj = this.options.type === 'disjunction' ? ' or ' : ' and ';
                        if (arr.length === 2) return arr[0] + conj + arr[1];
                        return arr.slice(0, -1).join(', ') + ',' + conj + arr[arr.length - 1];
                    }
                    formatToParts(list) { return [{ type: 'literal', value: this.format(list) }]; }
                    resolvedOptions() {
                        return Object.assign({ locale: this._locale, type: 'conjunction', style: 'long' }, this.options);
                    }
                    static supportedLocalesOf(locales) { return Array.isArray(locales) ? locales.slice() : locales ? [String(locales)] : []; }
                }
                class PluralRules {
                    constructor(locales, options = {}) {
                        this._locale = normLocale(locales);
                        this.options = Object.assign({}, options || {});
                    }
                    select(n) {
                        const v = Math.abs(Number(n));
                        if (this.options.type === 'ordinal') {
                            const mod10 = v % 10, mod100 = v % 100;
                            if (mod10 === 1 && mod100 !== 11) return 'one';
                            if (mod10 === 2 && mod100 !== 12) return 'two';
                            if (mod10 === 3 && mod100 !== 13) return 'few';
                            return 'other';
                        }
                        return v === 1 ? 'one' : 'other';
                    }
                    resolvedOptions() {
                        return Object.assign({
                            locale: this._locale,
                            type: 'cardinal',
                            minimumIntegerDigits: 1,
                            minimumFractionDigits: 0,
                            maximumFractionDigits: 3,
                            pluralCategories: ['one', 'other']
                        }, this.options);
                    }
                    static supportedLocalesOf(locales) { return Array.isArray(locales) ? locales.slice() : locales ? [String(locales)] : []; }
                }
                class RelativeTimeFormat {
                    constructor(locales, options = {}) {
                        this._locale = normLocale(locales);
                        this.options = Object.assign({}, options || {});
                    }
                    format(value, unit) {
                        const n = Number(value);
                        const u = String(unit || '').replace(/s$/, '');
                        const abs = Math.abs(n);
                        const label = abs === 1 ? u : u + 's';
                        if (n === 0) return 'now';
                        return n < 0 ? `${abs} ${label} ago` : `in ${abs} ${label}`;
                    }
                    formatToParts(value, unit) { return [{ type: 'literal', value: this.format(value, unit) }]; }
                    resolvedOptions() {
                        return Object.assign({
                            locale: this._locale,
                            style: 'long',
                            numeric: 'always',
                            numberingSystem: 'latn'
                        }, this.options);
                    }
                    static supportedLocalesOf(locales) { return Array.isArray(locales) ? locales.slice() : locales ? [String(locales)] : []; }
                }
                globalThis.Intl = {
                    Locale,
                    NumberFormat,
                    DateTimeFormat,
                    Segmenter,
                    Collator,
                    DisplayNames,
                    ListFormat,
                    PluralRules,
                    RelativeTimeFormat,
                    getCanonicalLocales(locales) {
                        if (!locales) return [];
                        const arr = Array.isArray(locales) ? locales : [locales];
                        return arr.map(l => String(l));
                    }
                };
            })();
            Element.prototype.animate = function() { return new Animation(); };
            Element.prototype.getAnimations = function() { return []; };
            Element.prototype.getContext = function() { return null; };

            // Accurate instanceof checks for HTML*/SVG*/Text/Comment/Document/Window
            (function(){
                function tagCheck(ctor, tags) {
                    Object.defineProperty(ctor, Symbol.hasInstance, {
                        value: function(x){ return !!(x && x.nodeType === 1 && tags.includes(x.tagName)); }
                    });
                }
                tagCheck(HTMLAnchorElement, ['A']);
                tagCheck(HTMLButtonElement, ['BUTTON']);
                tagCheck(HTMLInputElement, ['INPUT']);
                tagCheck(HTMLTextAreaElement, ['TEXTAREA']);
                tagCheck(HTMLSelectElement, ['SELECT']);
                tagCheck(HTMLOptionElement, ['OPTION']);
                tagCheck(HTMLFormElement, ['FORM']);
                tagCheck(HTMLImageElement, ['IMG']);
                tagCheck(HTMLCanvasElement, ['CANVAS']);
                tagCheck(HTMLMediaElement, ['VIDEO', 'AUDIO']);
                tagCheck(HTMLVideoElement, ['VIDEO']);
                tagCheck(HTMLAudioElement, ['AUDIO']);
                tagCheck(HTMLScriptElement, ['SCRIPT']);
                tagCheck(HTMLLinkElement, ['LINK']);
                tagCheck(HTMLStyleElement, ['STYLE']);
                tagCheck(HTMLDivElement, ['DIV']);
                tagCheck(HTMLSpanElement, ['SPAN']);
                tagCheck(HTMLIFrameElement, ['IFRAME']);
                tagCheck(HTMLTemplateElement, ['TEMPLATE']);
                tagCheck(HTMLDialogElement, ['DIALOG']);
                tagCheck(HTMLDetailsElement, ['DETAILS']);
                tagCheck(SVGSVGElement, ['SVG']);
                tagCheck(SVGPathElement, ['PATH']);
                tagCheck(SVGGElement, ['G']);
                Object.defineProperty(SVGAElement, Symbol.hasInstance, { value: () => false });
                Object.defineProperty(ShadowRoot, Symbol.hasInstance, { value: () => false });
                Object.defineProperty(Text, Symbol.hasInstance, { value: x => !!(x && x.nodeType === 3) });
                Object.defineProperty(Comment, Symbol.hasInstance, { value: x => !!(x && x.nodeType === 8) });
                Object.defineProperty(Document, Symbol.hasInstance, { value: x => x === document || !!(x && x.nodeType === 9) });
                Object.defineProperty(Window, Symbol.hasInstance, { value: x => x === window });
            })();

            class AbortSignal {
                constructor() {
                    this.aborted = false;
                    this.reason = undefined;
                    this.onabort = null;
                    this._ls = [];
                }
                addEventListener(t, fn, opts) {
                    if (t !== 'abort' || !fn) return;
                    const once = !!(opts && typeof opts === 'object' && opts.once);
                    if (this._ls.some(e => e.fn === fn)) return;
                    this._ls.push({ fn, once });
                }
                removeEventListener(t, fn) {
                    if (t !== 'abort') return;
                    this._ls = this._ls.filter(e => e.fn !== fn);
                }
                dispatchEvent(ev) {
                    if (!ev || ev.type !== 'abort') return true;
                    ev._target = this;
                    ev._currentTarget = this;
                    ev._eventPhase = 2;
                    if (typeof this.onabort === 'function') {
                        try { this.onabort.call(this, ev); } catch (e) { console.error(e); }
                    }
                    for (const entry of this._ls.slice()) {
                        if (entry.once) this.removeEventListener('abort', entry.fn);
                        try {
                            if (typeof entry.fn === 'function') entry.fn.call(this, ev);
                            else if (entry.fn && typeof entry.fn.handleEvent === 'function') entry.fn.handleEvent(ev);
                        } catch (e) { console.error(e); }
                        if (ev._immediateStopped) break;
                    }
                    ev._currentTarget = null;
                    ev._eventPhase = 0;
                    return !ev.defaultPrevented;
                }
                _triggerAbort(reason) {
                    if (this.aborted) return;
                    this.aborted = true;
                    this.reason = reason !== undefined ? reason : new DOMException('The operation was aborted.', 'AbortError');
                    this.dispatchEvent(new Event('abort'));
                }
                throwIfAborted() { if (this.aborted) throw this.reason; }
                static abort(reason) {
                    const s = new AbortSignal();
                    s.aborted = true;
                    s.reason = reason !== undefined ? reason : new DOMException('The operation was aborted.', 'AbortError');
                    return s;
                }
                static timeout(ms) {
                    const s = new AbortSignal();
                    const delay = Math.max(0, Number(ms) || 0);
                    setTimeout(() => {
                        s._triggerAbort(new DOMException('The operation timed out.', 'TimeoutError'));
                    }, delay);
                    return s;
                }
                static any(signals) {
                    const out = new AbortSignal();
                    const list = Array.from(signals || []);
                    for (const sig of list) {
                        if (sig && sig.aborted) {
                            out.aborted = true;
                            out.reason = sig.reason;
                            return out;
                        }
                    }
                    const onAbort = function() { out._triggerAbort(this.reason); };
                    for (const sig of list) {
                        if (sig && typeof sig.addEventListener === 'function')
                            sig.addEventListener('abort', onAbort, { once: true });
                    }
                    return out;
                }
            }
            class AbortController {
                constructor() { this.signal = new AbortSignal(); }
                abort(reason) { this.signal._triggerAbort(reason); }
            }
            globalThis.AbortSignal = AbortSignal;
            globalThis.AbortController = AbortController;

            class MessagePort {
                constructor() {
                    this.onmessage = null;
                    this._peer = null;
                    this._ls = {};
                }
                addEventListener(t, fn) { (this._ls[t] = this._ls[t] || []).push(fn); }
                removeEventListener(t, fn) { if (this._ls[t]) this._ls[t] = this._ls[t].filter(f => f !== fn); }
                start() {}
                close() { this._peer = null; }
                postMessage(data) {
                    const peer = this._peer;
                    if (!peer) return;
                    const cloned = structuredClone(data);
                    __ft_enqueue_task(() => {
                        const ev = new Event('message');
                        ev.data = cloned;
                        ev._target = peer;
                        ev._currentTarget = peer;
                        if (typeof peer.onmessage === 'function') { try { peer.onmessage.call(peer, ev); } catch (e) { console.error(e); } }
                        for (const fn of (peer._ls.message || []).slice()) { try { fn.call(peer, ev); } catch (e) { console.error(e); } }
                    });
                }
            }
            class MessageChannel {
                constructor() {
                    this.port1 = new MessagePort();
                    this.port2 = new MessagePort();
                    this.port1._peer = this.port2;
                    this.port2._peer = this.port1;
                }
            }
            globalThis.MessagePort = MessagePort;
            globalThis.MessageChannel = MessageChannel;

            (function(){
                const channels = new Map();
                class BroadcastChannel {
                    constructor(name) {
                        this.name = String(name);
                        this.onmessage = null;
                        this._closed = false;
                        this._ls = {};
                        let set = channels.get(this.name);
                        if (!set) { set = new Set(); channels.set(this.name, set); }
                        set.add(this);
                    }
                    addEventListener(t, fn) { (this._ls[t] = this._ls[t] || []).push(fn); }
                    removeEventListener(t, fn) { if (this._ls[t]) this._ls[t] = this._ls[t].filter(f => f !== fn); }
                    postMessage(data) {
                        if (this._closed) throw new DOMException('Channel is closed', 'InvalidStateError');
                        const set = channels.get(this.name);
                        if (!set) return;
                        const cloned = structuredClone(data);
                        for (const peer of Array.from(set)) {
                            if (peer === this || peer._closed) continue;
                            __ft_enqueue_task(() => {
                                if (peer._closed) return;
                                const ev = new Event('message');
                                ev.data = structuredClone(cloned);
                                ev._target = peer;
                                ev._currentTarget = peer;
                                if (typeof peer.onmessage === 'function') { try { peer.onmessage.call(peer, ev); } catch (e) { console.error(e); } }
                                for (const fn of (peer._ls.message || []).slice()) { try { fn.call(peer, ev); } catch (e) { console.error(e); } }
                            });
                        }
                    }
                    close() {
                        this._closed = true;
                        const set = channels.get(this.name);
                        if (set) { set.delete(this); if (set.size === 0) channels.delete(this.name); }
                    }
                }
                globalThis.BroadcastChannel = BroadcastChannel;
            })();

            class TextEncoder {
                encode(str = '') {
                    return __ft_utf8_encode(String(str));
                }
            }
            class TextDecoder {
                constructor() { this._pending = null; }
                decode(buf, opts = {}) {
                    const stream = !!(opts && opts.stream);
                    let bytes;
                    if (!buf) {
                        bytes = this._pending;
                        this._pending = null;
                        if (!bytes || !bytes.byteLength) return '';
                    } else {
                        const a = buf instanceof Uint8Array ? buf : (ArrayBuffer.isView(buf) ? new Uint8Array(buf.buffer, buf.byteOffset, buf.byteLength) : new Uint8Array(buf));
                        if (this._pending && this._pending.byteLength) {
                            bytes = new Uint8Array(this._pending.byteLength + a.byteLength);
                            bytes.set(this._pending, 0);
                            bytes.set(a, this._pending.byteLength);
                            this._pending = null;
                        } else {
                            bytes = a;
                        }
                    }
                    if (!stream) {
                        this._pending = null;
                        return __ft_utf8_decode(bytes, false);
                    }
                    const pair = __ft_utf8_decode(bytes, true);
                    this._pending = pair[1] && pair[1].byteLength ? pair[1] : null;
                    return pair[0];
                }
            }
            globalThis.TextEncoder = TextEncoder;
            globalThis.TextDecoder = TextDecoder;

            (function(){
                const SHA256_K = new Uint32Array([
                    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
                    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
                    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
                    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
                    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
                    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
                    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
                    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
                ]);
                function sha256(bytes) {
                    const bitLen = bytes.length * 8;
                    const paddedLen = ((bytes.length + 9 + 63) & ~63);
                    const buf = new Uint8Array(paddedLen);
                    buf.set(bytes);
                    buf[bytes.length] = 0x80;
                    const dv = new DataView(buf.buffer);
                    dv.setUint32(paddedLen - 8, Math.floor(bitLen / 0x100000000), false);
                    dv.setUint32(paddedLen - 4, bitLen >>> 0, false);
                    let h0 = 0x6a09e667, h1 = 0xbb67ae85, h2 = 0x3c6ef372, h3 = 0xa54ff53a;
                    let h4 = 0x510e527f, h5 = 0x9b05688c, h6 = 0x1f83d9ab, h7 = 0x5be0cd19;
                    const w = new Uint32Array(64);
                    const rotr = (x, n) => (x >>> n) | (x << (32 - n));
                    for (let off = 0; off < paddedLen; off += 64) {
                        for (let i = 0; i < 16; ++i) w[i] = dv.getUint32(off + i * 4, false);
                        for (let i = 16; i < 64; ++i) {
                            const s0 = rotr(w[i-15], 7) ^ rotr(w[i-15], 18) ^ (w[i-15] >>> 3);
                            const s1 = rotr(w[i-2], 17) ^ rotr(w[i-2], 19) ^ (w[i-2] >>> 10);
                            w[i] = (w[i-16] + s0 + w[i-7] + s1) >>> 0;
                        }
                        let a = h0, b = h1, c = h2, d = h3, e = h4, f = h5, g = h6, h = h7;
                        for (let i = 0; i < 64; ++i) {
                            const S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
                            const ch = (e & f) ^ (~e & g);
                            const t1 = (h + S1 + ch + SHA256_K[i] + w[i]) >>> 0;
                            const S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
                            const maj = (a & b) ^ (a & c) ^ (b & c);
                            const t2 = (S0 + maj) >>> 0;
                            h = g; g = f; f = e; e = (d + t1) >>> 0;
                            d = c; c = b; b = a; a = (t1 + t2) >>> 0;
                        }
                        h0 = (h0 + a) >>> 0; h1 = (h1 + b) >>> 0; h2 = (h2 + c) >>> 0; h3 = (h3 + d) >>> 0;
                        h4 = (h4 + e) >>> 0; h5 = (h5 + f) >>> 0; h6 = (h6 + g) >>> 0; h7 = (h7 + h) >>> 0;
                    }
                    const out = new ArrayBuffer(32);
                    const odv = new DataView(out);
                    odv.setUint32(0, h0, false); odv.setUint32(4, h1, false);
                    odv.setUint32(8, h2, false); odv.setUint32(12, h3, false);
                    odv.setUint32(16, h4, false); odv.setUint32(20, h5, false);
                    odv.setUint32(24, h6, false); odv.setUint32(28, h7, false);
                    return out;
                }
                function sha1(bytes) {
                    const bitLen = bytes.length * 8;
                    const paddedLen = ((bytes.length + 9 + 63) & ~63);
                    const buf = new Uint8Array(paddedLen);
                    buf.set(bytes);
                    buf[bytes.length] = 0x80;
                    const dv = new DataView(buf.buffer);
                    dv.setUint32(paddedLen - 8, Math.floor(bitLen / 0x100000000), false);
                    dv.setUint32(paddedLen - 4, bitLen >>> 0, false);
                    let h0 = 0x67452301, h1 = 0xefcdab89, h2 = 0x98badcfe, h3 = 0x10325476, h4 = 0xc3d2e1f0;
                    const w = new Uint32Array(80);
                    const rotl = (x, n) => (x << n) | (x >>> (32 - n));
                    for (let off = 0; off < paddedLen; off += 64) {
                        for (let i = 0; i < 16; ++i) w[i] = dv.getUint32(off + i * 4, false);
                        for (let i = 16; i < 80; ++i) w[i] = rotl(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
                        let a = h0, b = h1, c = h2, d = h3, e = h4;
                        for (let i = 0; i < 80; ++i) {
                            let f, k;
                            if (i < 20)      { f = (b & c) | (~b & d); k = 0x5a827999; }
                            else if (i < 40) { f = b ^ c ^ d; k = 0x6ed9eba1; }
                            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8f1bbcdc; }
                            else             { f = b ^ c ^ d; k = 0xca62c1d6; }
                            const t = (rotl(a, 5) + f + e + k + w[i]) >>> 0;
                            e = d; d = c; c = rotl(b, 30); b = a; a = t;
                        }
                        h0 = (h0 + a) >>> 0; h1 = (h1 + b) >>> 0; h2 = (h2 + c) >>> 0;
                        h3 = (h3 + d) >>> 0; h4 = (h4 + e) >>> 0;
                    }
                    const out = new ArrayBuffer(20);
                    const odv = new DataView(out);
                    odv.setUint32(0, h0, false); odv.setUint32(4, h1, false);
                    odv.setUint32(8, h2, false); odv.setUint32(12, h3, false);
                    odv.setUint32(16, h4, false);
                    return out;
                }
                const subtle = {
                    digest(algorithm, data) {
                        const name = (typeof algorithm === 'string' ? algorithm : (algorithm && algorithm.name) || '').toUpperCase();
                        let bytes;
                        if (data instanceof ArrayBuffer) bytes = new Uint8Array(data);
                        else if (ArrayBuffer.isView(data)) bytes = new Uint8Array(data.buffer, data.byteOffset, data.byteLength);
                        else return Promise.reject(new TypeError('crypto.subtle.digest requires BufferSource'));
                        if (name === 'SHA-256') return Promise.resolve(sha256(bytes));
                        if (name === 'SHA-1') return Promise.resolve(sha1(bytes));
                        return Promise.reject(new DOMException('Unsupported digest algorithm: ' + name, 'NotSupportedError'));
                    }
                };
                globalThis.SubtleCrypto = function SubtleCrypto() {};
                globalThis.Crypto = function Crypto() {};
                globalThis.crypto = {
                    subtle,
                    getRandomValues: function(arr) { for (let i = 0; i < arr.length; i++) arr[i] = Math.floor(Math.random() * 256); return arr; },
                    randomUUID: function() { return 'xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx'.replace(/[xy]/g, c => { const r = Math.random()*16|0; return (c==='x'?r:(r&3|8)).toString(16); }); }
                };
            })();
            (function(){
                const activeObservers = new Set();
                class ResizeObserver {
                    constructor(cb) {
                        this._cb = typeof cb === 'function' ? cb : null;
                        this._targets = new Map();
                    }
                    observe(target) {
                        if (!target || typeof target !== 'object') return;
                        if (!this._targets.has(target)) {
                            this._targets.set(target, { w: -1, h: -1 });
                            activeObservers.add(this);
                            requestAnimationFrame(() => this._check());
                        }
                    }
                    unobserve(target) {
                        this._targets.delete(target);
                        if (this._targets.size === 0) activeObservers.delete(this);
                    }
                    disconnect() {
                        this._targets.clear();
                        activeObservers.delete(this);
                    }
                    _check() {
                        if (!this._cb || this._targets.size === 0) return;
                        const entries = [];
                        for (const [el, prev] of this._targets) {
                            if (el && el.isConnected === false) continue;
                            const r = typeof el.getBoundingClientRect === 'function'
                                ? el.getBoundingClientRect()
                                : new DOMRect(0, 0, 0, 0);
                            if (r.width !== prev.w || r.height !== prev.h) {
                                prev.w = r.width;
                                prev.h = r.height;
                                const box = [{ inlineSize: r.width, blockSize: r.height }];
                                entries.push({
                                    target: el,
                                    contentRect: new DOMRectReadOnly(0, 0, r.width, r.height),
                                    borderBoxSize: box,
                                    contentBoxSize: box,
                                    devicePixelContentBoxSize: box
                                });
                            }
                        }
                        if (entries.length) {
                            try { this._cb(entries, this); } catch (e) { console.error(e); }
                        }
                    }
                }
                globalThis.ResizeObserver = ResizeObserver;
                globalThis.__ftCheckResizeObservers = function() {
                    for (const obs of Array.from(activeObservers)) obs._check();
                };
            })();
            globalThis.IntersectionObserver = class { observe(){} unobserve(){} disconnect(){} };
            globalThis.MutationObserver = class { observe(){} disconnect(){} takeRecords(){ return []; } };
            globalThis.DOMParser = class {
                parseFromString(str) {
                    const d = document.createElement('div'); d.innerHTML = str;
                    return { body: d, documentElement: d, querySelector: s => d.querySelector(s), querySelectorAll: s => d.querySelectorAll(s) };
                }
            };

            (function(){
                const definitions = new Map();
                const pending = new Map();
                const nativeCreate = document.createElement.bind(document);
                const proto = HTMLElement.prototype;
                const genericElProto = Object.getPrototypeOf(nativeCreate('ft-proto-probe'));
                const nativeAppendChild = proto.appendChild;
                const nativeInsertBefore = proto.insertBefore;
                const nativeReplaceChild = proto.replaceChild;
                const nativeRemoveChild = proto.removeChild;
                const nativeRemove = proto.remove;
                const nativeSetAttribute = proto.setAttribute;
                const nativeRemoveAttribute = proto.removeAttribute;
                const nativeToggleAttribute = proto.toggleAttribute;
                const nativeGetAttribute = proto.getAttribute;

                function elements(root) {
                    if (!root) return [];
                    const out = root.nodeType === 1 ? [root] : [];
                    if (typeof root.querySelectorAll === 'function')
                        out.push(...root.querySelectorAll('*'));
                    return out;
                }
                function observed(el) {
                    if (!el.__ftCustomElement) return [];
                    const ctor = el.constructor;
                    return ctor && Array.isArray(ctor.observedAttributes) ? ctor.observedAttributes : [];
                }
                function attributeChanged(el, name, oldValue, newValue) {
                    if (oldValue === newValue || !el.__ftCustomElement) return;
                    if (!observed(el).some(a => String(a).toLowerCase() === String(name).toLowerCase())) return;
                    if (typeof el.attributeChangedCallback === 'function') {
                        try { el.attributeChangedCallback(String(name), oldValue, newValue); }
                        catch (e) { console.error(e); }
                    }
                }
                function upgradeOne(el) {
                    if (!el || el.nodeType !== 1 || el.__ftCustomElement) return el;
                    const def = definitions.get(String(el.tagName).toLowerCase());
                    if (!def) return el;
                    const previous = __ft_set_custom_element(el);
                    try {
                        new def.ctor();
                        Object.defineProperty(el, '__ftCustomElement', { value: true });
                        for (const name of observed(el)) {
                            const value = nativeGetAttribute.call(el, name);
                            if (value !== null) attributeChanged(el, name, null, value);
                        }
                    } catch (e) {
                        console.error(e);
                    } finally {
                        __ft_set_custom_element(previous);
                    }
                    return el;
                }
                function upgradeTree(root) {
                    for (const el of elements(root)) upgradeOne(el);
                }
                function connectTree(root) {
                    upgradeTree(root);
                    for (const el of elements(root)) {
                        if (!el.__ftCustomElement || el.__ftConnected || !el.isConnected) continue;
                        Object.defineProperty(el, '__ftConnected', { value: true, writable: true });
                        if (typeof el.connectedCallback === 'function') {
                            try { el.connectedCallback(); } catch (e) { console.error(e); }
                        }
                    }
                }
                function disconnectTree(root) {
                    for (const el of elements(root)) {
                        if (!el.__ftCustomElement || !el.__ftConnected) continue;
                        el.__ftConnected = false;
                        if (typeof el.disconnectedCallback === 'function') {
                            try { el.disconnectedCallback(); } catch (e) { console.error(e); }
                        }
                    }
                }
                function addedNodes(node) {
                    return node && node.nodeType === 11 ? Array.from(node.childNodes) : [node];
                }

                proto.attachShadow = function(init = {}) {
                    if (this.__ftShadowRoot)
                        throw new DOMException('Shadow root already exists', 'NotSupportedError');
                    const root = nativeCreate('div');
                    root.setAttribute('style', 'display:contents');
                    Object.defineProperty(root, 'host', { value: this });
                    Object.defineProperty(this, '__ftShadowRoot', { value: root });
                    Object.defineProperty(this, 'shadowRoot', {
                        value: init && init.mode === 'closed' ? null : root,
                        configurable: true
                    });
                    nativeAppendChild.call(this, root);
                    return root;
                };

                document.createElement = function(name, options) {
                    return upgradeOne(nativeCreate(name, options));
                };
                proto.appendChild = function(child) {
                    const added = addedNodes(child);
                    const out = nativeAppendChild.call(this, child);
                    for (const node of added) if (node && node.nodeType === 1) connectTree(node);
                    return out;
                };
                proto.insertBefore = function(child, ref) {
                    const added = addedNodes(child);
                    const out = nativeInsertBefore.call(this, child, ref);
                    for (const node of added) if (node && node.nodeType === 1) connectTree(node);
                    return out;
                };
                proto.replaceChild = function(child, old) {
                    const added = addedNodes(child);
                    const out = nativeReplaceChild.call(this, child, old);
                    disconnectTree(old);
                    for (const node of added) if (node && node.nodeType === 1) connectTree(node);
                    return out;
                };
                proto.removeChild = function(child) {
                    const out = nativeRemoveChild.call(this, child);
                    disconnectTree(child);
                    return out;
                };
                proto.remove = function() {
                    nativeRemove.call(this);
                    disconnectTree(this);
                };
                for (const method of ['append', 'prepend', 'before', 'after']) {
                    const native = proto[method];
                    proto[method] = function(...nodes) {
                        const out = native.apply(this, nodes);
                        for (const node of nodes) if (node && node.nodeType === 1) connectTree(node);
                        return out;
                    };
                }
                const nativeReplaceWith = proto.replaceWith;
                proto.replaceWith = function(...nodes) {
                    const out = nativeReplaceWith.apply(this, nodes);
                    disconnectTree(this);
                    for (const node of nodes) if (node && node.nodeType === 1) connectTree(node);
                    return out;
                };
                proto.setAttribute = function(name, value) {
                    const oldValue = nativeGetAttribute.call(this, name);
                    nativeSetAttribute.call(this, name, value);
                    attributeChanged(this, name, oldValue, nativeGetAttribute.call(this, name));
                };
                proto.removeAttribute = function(name) {
                    const oldValue = nativeGetAttribute.call(this, name);
                    nativeRemoveAttribute.call(this, name);
                    if (oldValue !== null) attributeChanged(this, name, oldValue, null);
                };
                proto.toggleAttribute = function(name, force) {
                    const oldValue = nativeGetAttribute.call(this, name);
                    const out = nativeToggleAttribute.call(this, name, force);
                    attributeChanged(this, name, oldValue, nativeGetAttribute.call(this, name));
                    return out;
                };

                globalThis.customElements = {
                    define(name, ctor) {
                        name = String(name).toLowerCase();
                        if (!name.includes('-') || typeof ctor !== 'function')
                            throw new TypeError('Invalid custom element definition');
                        if (definitions.has(name))
                            throw new DOMException('Custom element already defined', 'NotSupportedError');
                        if (Object.getPrototypeOf(ctor.prototype) === HTMLElement.prototype)
                            Object.setPrototypeOf(ctor.prototype, genericElProto);
                        Object.defineProperty(ctor, '__ftCustomTag', { value: name });
                        definitions.set(name, { ctor });
                        const waiters = pending.get(name) || [];
                        pending.delete(name);
                        for (const resolve of waiters) resolve(ctor);
                        upgradeTree(document);
                        connectTree(document);
                    },
                    get(name) {
                        const def = definitions.get(String(name).toLowerCase());
                        return def && def.ctor;
                    },
                    whenDefined(name) {
                        name = String(name).toLowerCase();
                        const def = definitions.get(name);
                        if (def) return Promise.resolve(def.ctor);
                        return new Promise(resolve => {
                            const waiters = pending.get(name) || [];
                            waiters.push(resolve);
                            pending.set(name, waiters);
                        });
                    },
                    upgrade(root) { upgradeTree(root); }
                };
            })();

            class DOMException extends Error {
                constructor(msg = '', name = 'Error') { super(msg); this.name = name; }
            }
            globalThis.DOMException = DOMException;
            globalThis.structuredClone = function(v) {
                const seen = new WeakMap();
                function clone(x) {
                    if (x === null || typeof x !== 'object') return x;
                    if (seen.has(x)) return seen.get(x);
                    if (x instanceof Date) return new Date(x.getTime());
                    if (x instanceof RegExp) return new RegExp(x.source, x.flags);
                    if (x instanceof ArrayBuffer) return x.slice(0);
                    if (ArrayBuffer.isView(x)) {
                        const copy = new Uint8Array(x.byteLength);
                        copy.set(new Uint8Array(x.buffer, x.byteOffset, x.byteLength));
                        if (x instanceof DataView) return new DataView(copy.buffer);
                        return new x.constructor(copy.buffer);
                    }
                    if (x instanceof Map) {
                        const m = new Map();
                        seen.set(x, m);
                        x.forEach((mv, mk) => m.set(clone(mk), clone(mv)));
                        return m;
                    }
                    if (x instanceof Set) {
                        const s = new Set();
                        seen.set(x, s);
                        x.forEach(sv => s.add(clone(sv)));
                        return s;
                    }
                    if (x instanceof Blob) return x.slice(0, x.size, x.type);
                    if (Array.isArray(x)) {
                        const a = new Array(x.length);
                        seen.set(x, a);
                        for (let i = 0; i < x.length; i++) if (i in x) a[i] = clone(x[i]);
                        return a;
                    }
                    const out = {};
                    seen.set(x, out);
                    for (const k of Object.keys(x)) out[k] = clone(x[k]);
                    return out;
                }
                return clone(v);
            };
            globalThis.btoa = function(s) {
                const chars = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
                s = String(s); let out = '';
                for (let i = 0; i < s.length; i += 3) {
                    const a = s.charCodeAt(i), b = i+1 < s.length ? s.charCodeAt(i+1) : 0, c = i+2 < s.length ? s.charCodeAt(i+2) : 0;
                    const n = (a << 16) | (b << 8) | c;
                    out += chars[(n >> 18) & 63] + chars[(n >> 12) & 63] + (i+1 < s.length ? chars[(n >> 6) & 63] : '=') + (i+2 < s.length ? chars[n & 63] : '=');
                }
                return out;
            };
            globalThis.atob = function(s) {
                const chars = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
                s = String(s).replace(/=+$/, ''); let out = '';
                for (let i = 0; i < s.length; i += 4) {
                    const n = (chars.indexOf(s[i]) << 18) | (chars.indexOf(s[i+1]) << 12) |
                              ((i+2 < s.length ? chars.indexOf(s[i+2]) : 0) << 6) |
                              (i+3 < s.length ? chars.indexOf(s[i+3]) : 0);
                    out += String.fromCharCode((n >> 16) & 255);
                    if (i+2 < s.length) out += String.fromCharCode((n >> 8) & 255);
                    if (i+3 < s.length) out += String.fromCharCode(n & 255);
                }
                return out;
            };

            class Headers {
                constructor(init) {
                    this._map = new Map();
                    if (init instanceof Headers) { init.forEach((v, k) => this.append(k, v)); }
                    else if (Array.isArray(init)) { for (const [k, v] of init) this.append(k, v); }
                    else if (init && typeof init === 'object') { for (const k of Object.keys(init)) this.append(k, init[k]); }
                }
                get(k) { const v = this._map.get(String(k).toLowerCase()); return v === undefined ? null : v; }
                has(k) { return this._map.has(String(k).toLowerCase()); }
                set(k, v) { this._map.set(String(k).toLowerCase(), String(v)); }
                append(k, v) {
                    const lk = String(k).toLowerCase();
                    const prev = this._map.get(lk);
                    this._map.set(lk, prev !== undefined ? prev + ', ' + String(v) : String(v));
                }
                delete(k) { this._map.delete(String(k).toLowerCase()); }
                entries() { return this._map.entries(); }
                keys() { return this._map.keys(); }
                values() { return this._map.values(); }
                forEach(cb, thisArg) { this._map.forEach((v, k) => cb.call(thisArg, v, k, this)); }
                [Symbol.iterator]() { return this._map.entries(); }
            }
            globalThis.Headers = Headers;

            class Blob {
                constructor(parts = [], opts = {}) {
                    this.type = String((opts && opts.type) || '').toLowerCase();
                    const chunks = [];
                    let total = 0;
                    const enc = new TextEncoder();
                    for (const p of (parts || [])) {
                        let u8;
                        if (p instanceof Blob) u8 = p._bytes;
                        else if (p instanceof Uint8Array) u8 = p;
                        else if (ArrayBuffer.isView(p)) u8 = new Uint8Array(p.buffer, p.byteOffset, p.byteLength);
                        else if (p instanceof ArrayBuffer) u8 = new Uint8Array(p);
                        else u8 = enc.encode(typeof p === 'string' ? p : String(p));
                        chunks.push(u8);
                        total += u8.byteLength;
                    }
                    const out = new Uint8Array(total);
                    let off = 0;
                    for (const c of chunks) { out.set(c, off); off += c.byteLength; }
                    this._bytes = out;
                    this.size = total;
                }
                get _text() { return new TextDecoder().decode(this._bytes); }
                text() { return Promise.resolve(new TextDecoder().decode(this._bytes)); }
                arrayBuffer() { return Promise.resolve(this._bytes.slice().buffer); }
                bytes() { return Promise.resolve(this._bytes.slice()); }
                slice(a = 0, b = this.size, t = '') {
                    return new Blob([this._bytes.slice(a, b)], { type: t || '' });
                }
            }
            class File extends Blob {
                constructor(parts, name, opts = {}) {
                    super(parts, opts);
                    this.name = String(name || '');
                    this.lastModified = (opts && opts.lastModified) || Date.now();
                    this.webkitRelativePath = '';
                }
            }
            globalThis.Blob = Blob;
            globalThis.File = File;

            class FileReader {
                constructor() {
                    this.readyState = 0;
                    this.result = null;
                    this.error = null;
                    this.onload = null;
                    this.onerror = null;
                    this.onloadstart = null;
                    this.onloadend = null;
                    this.onprogress = null;
                    this.onabort = null;
                    this._ls = {};
                    this._aborted = false;
                }
                addEventListener(t, fn) {
                    if (!fn) return;
                    (this._ls[t] = this._ls[t] || []).push(fn);
                }
                removeEventListener(t, fn) {
                    if (this._ls[t]) this._ls[t] = this._ls[t].filter(f => f !== fn);
                }
                _emit(type, loaded, total) {
                    const ev = new Event(type);
                    ev._target = this;
                    ev._currentTarget = this;
                    ev._eventPhase = 2;
                    ev.loaded = loaded || 0;
                    ev.total = total || 0;
                    ev.lengthComputable = total > 0;
                    const idl = this['on' + type];
                    if (typeof idl === 'function') {
                        try { idl.call(this, ev); } catch (e) { console.error(e); }
                    }
                    for (const fn of (this._ls[type] || []).slice()) {
                        try {
                            if (typeof fn === 'function') fn.call(this, ev);
                            else if (fn && typeof fn.handleEvent === 'function') fn.handleEvent(ev);
                        } catch (e) { console.error(e); }
                    }
                }
                abort() {
                    this._aborted = true;
                    this.readyState = 2;
                    this.result = null;
                    this._emit('abort', 0, 0);
                    this._emit('loadend', 0, 0);
                }
                _readBlob(blob, mode) {
                    this._aborted = false;
                    this.readyState = 1;
                    this.result = null;
                    this.error = null;
                    const bytes = (blob && blob._bytes instanceof Uint8Array)
                        ? blob._bytes
                        : new TextEncoder().encode(String(blob || ''));
                    const mime = (blob && blob.type) ? blob.type : 'application/octet-stream';
                    const total = bytes.byteLength;
                    __ft_enqueue_task(() => {
                        if (this._aborted) return;
                        try {
                            this._emit('loadstart', 0, total);
                            if (mode === 'text') {
                                this.result = new TextDecoder().decode(bytes);
                            } else if (mode === 'arraybuffer') {
                                this.result = bytes.slice().buffer;
                            } else if (mode === 'dataurl') {
                                const chars = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
                                let b64 = '';
                                for (let i = 0; i < bytes.length; i += 3) {
                                    const b0 = bytes[i];
                                    const b1 = i + 1 < bytes.length ? bytes[i + 1] : 0;
                                    const b2 = i + 2 < bytes.length ? bytes[i + 2] : 0;
                                    const trip = (b0 << 16) | (b1 << 8) | b2;
                                    b64 += chars[(trip >> 18) & 63];
                                    b64 += chars[(trip >> 12) & 63];
                                    b64 += (i + 1 < bytes.length) ? chars[(trip >> 6) & 63] : '=';
                                    b64 += (i + 2 < bytes.length) ? chars[trip & 63] : '=';
                                }
                                this.result = 'data:' + mime + ';base64,' + b64;
                            }
                            this.readyState = 2;
                            this._emit('progress', total, total);
                            this._emit('load', total, total);
                            this._emit('loadend', total, total);
                        } catch (e) {
                            this.error = e;
                            this.readyState = 2;
                            this._emit('error', 0, total);
                            this._emit('loadend', 0, total);
                        }
                    });
                }
                readAsText(blob) { this._readBlob(blob, 'text'); }
                readAsArrayBuffer(blob) { this._readBlob(blob, 'arraybuffer'); }
                readAsDataURL(blob) { this._readBlob(blob, 'dataurl'); }
            }
            FileReader.EMPTY = FileReader.prototype.EMPTY = 0;
            FileReader.LOADING = FileReader.prototype.LOADING = 1;
            FileReader.DONE = FileReader.prototype.DONE = 2;
            globalThis.FileReader = FileReader;

            class FormData {
                constructor() { this._entries = []; }
                append(k, v) { this._entries.push([String(k), v]); }
                set(k, v) { this.delete(k); this._entries.push([String(k), v]); }
                get(k) { const f = this._entries.find(e => e[0] === k); return f ? f[1] : null; }
                getAll(k) { return this._entries.filter(e => e[0] === k).map(e => e[1]); }
                has(k) { return this._entries.some(e => e[0] === k); }
                delete(k) { this._entries = this._entries.filter(e => e[0] !== k); }
                entries() { return this._entries[Symbol.iterator](); }
                [Symbol.iterator]() { return this.entries(); }
            }
            globalThis.FormData = FormData;

            class ReadableStream {
                constructor(src = {}) {
                    this._chunks = []; this._closed = false; this._errored = false; this._err = null; this._waiters = [];
                    this._locked = false;
                    const ctrl = {
                        enqueue: (c) => {
                            if (this._closed || this._errored) return;
                            if (this._waiters.length) this._waiters.shift()[0]({ value: c, done: false });
                            else this._chunks.push(c);
                        },
                        close: () => {
                            if (this._closed) return;
                            this._closed = true;
                            while (this._waiters.length) this._waiters.shift()[0]({ value: undefined, done: true });
                        },
                        error: (e) => {
                            if (this._errored) return;
                            this._errored = true; this._err = e; this._closed = true;
                            while (this._waiters.length) this._waiters.shift()[1](e);
                        }
                    };
                    if (src && typeof src.start === 'function') src.start(ctrl);
                    this._src = src; this._ctrl = ctrl;
                }
                get locked() { return this._locked; }
                getReader() {
                    if (this._locked) throw new TypeError('ReadableStream is locked');
                    const self = this;
                    self._locked = true;
                    let released = false;
                    return {
                        read() {
                            if (released) return Promise.reject(new TypeError('Reader has been released'));
                            if (self._chunks.length) return Promise.resolve({ value: self._chunks.shift(), done: false });
                            if (self._errored) return Promise.reject(self._err);
                            if (self._closed) return Promise.resolve({ value: undefined, done: true });
                            if (self._src && typeof self._src.pull === 'function') {
                                Promise.resolve(self._src.pull(self._ctrl));
                                if (self._chunks.length) return Promise.resolve({ value: self._chunks.shift(), done: false });
                                if (self._errored) return Promise.reject(self._err);
                                if (self._closed) return Promise.resolve({ value: undefined, done: true });
                            }
                            return new Promise((res, rej) => self._waiters.push([res, rej]));
                        },
                        releaseLock() {
                            if (!released) { released = true; self._locked = false; }
                        },
                        cancel(reason) {
                            return self._cancelInternal(reason);
                        }
                    };
                }
                _cancelInternal(reason) {
                    const wasClosed = this._closed;
                    this._closed = true;
                    this._chunks.length = 0;
                    while (this._waiters.length) this._waiters.shift()[0]({ value: undefined, done: true });
                    if (!wasClosed && this._src && typeof this._src.cancel === 'function') {
                        try { return Promise.resolve(this._src.cancel(reason)); } catch (e) { return Promise.reject(e); }
                    }
                    return Promise.resolve();
                }
                pipeThrough(t) {
                    const r = this.getReader(), w = t.writable.getWriter();
                    (async () => {
                        try {
                            for (;;) { const { value, done } = await r.read(); if (done) break; await w.write(value); }
                            await w.close();
                        } catch (e) {
                            try { await w.abort(e); } catch {}
                        } finally {
                            try { r.releaseLock(); } catch {}
                        }
                    })();
                    return t.readable;
                }
                cancel(reason) { return this._cancelInternal(reason); }
                [Symbol.asyncIterator]() {
                    const reader = this.getReader();
                    return {
                        next() { return reader.read(); },
                        return() { reader.releaseLock(); return Promise.resolve({ value: undefined, done: true }); }
                    };
                }
            }
            class WritableStream {
                constructor(sink = {}) { this._sink = sink; }
                getWriter() {
                    const s = this._sink;
                    return {
                        write(c) { return Promise.resolve(s && s.write ? s.write(c) : undefined); },
                        close() { return Promise.resolve(s && s.close ? s.close() : undefined); },
                        abort() { return Promise.resolve(); },
                        releaseLock() {}
                    };
                }
            }
            class TransformStream {
                constructor(tr = {}) {
                    let ctrl;
                    this.readable = new ReadableStream({ start(c) { ctrl = c; } });
                    this.writable = new WritableStream({
                        write(chunk) { if (tr && tr.transform) return tr.transform(chunk, ctrl); ctrl.enqueue(chunk); },
                        close() { if (tr && tr.flush) tr.flush(ctrl); ctrl.close(); }
                    });
                }
            }
            globalThis.ReadableStream = ReadableStream;
            globalThis.WritableStream = WritableStream;
            globalThis.TransformStream = TransformStream;

            class Request {
                constructor(input, init = {}) {
                    if (input instanceof Request) {
                        this.url = input.url; this.method = init.method || input.method;
                        this.headers = new Headers(init.headers || input.headers);
                        this._body = init.body !== undefined ? init.body : input._body;
                    } else {
                        this.url = typeof input === 'string' ? input : (input && input.href ? input.href : String(input));
                        this.method = (init.method || 'GET').toUpperCase();
                        this.headers = new Headers(init.headers);
                        this._body = init.body !== undefined ? init.body : null;
                    }
                    this.signal = init.signal || null;
                    this.body = this._body;
                }
                text() { return Promise.resolve(this._body == null ? '' : String(this._body)); }
                json() { return this.text().then(t => JSON.parse(t)); }
                blob() { return Promise.resolve(new Blob(this._body == null ? [] : [this._body])); }
                arrayBuffer() { return this.text().then(t => new TextEncoder().encode(t).buffer); }
                clone() { return new Request(this); }
            }
            class Response {
                constructor(body = '', init = {}) {
                    this.status = init.status !== undefined ? init.status : 200;
                    this.statusText = init.statusText || (this.status === 200 ? 'OK' : '');
                    this.ok = this.status >= 200 && this.status < 300;
                    this.headers = new Headers(init.headers);
                    this.url = init.url || '';
                    this.type = 'basic';
                    this.bodyUsed = false;
                    if (body instanceof ReadableStream) {
                        this._isStream = true;
                        this._body = null;
                        this.body = body;
                    } else {
                        this._isStream = false;
                        this._body = body == null ? '' : (typeof body === 'string' ? body : String(body));
                        const txt = this._body;
                        this.body = new ReadableStream({
                            start(c) { if (txt.length) c.enqueue(new TextEncoder().encode(txt)); c.close(); }
                        });
                    }
                }
                async _readAllBytes() {
                    if (!this._isStream) return new TextEncoder().encode(this._body);
                    const reader = this.body.getReader();
                    const parts = []; let total = 0;
                    for (;;) {
                        const { value, done } = await reader.read();
                        if (done) break;
                        if (value) {
                            const u = value instanceof Uint8Array ? value : new Uint8Array(value);
                            parts.push(u); total += u.byteLength;
                        }
                    }
                    const out = new Uint8Array(total); let off = 0;
                    for (const p of parts) { out.set(p, off); off += p.byteLength; }
                    return out;
                }
                async text() {
                    this.bodyUsed = true;
                    if (!this._isStream) return this._body;
                    const bytes = await this._readAllBytes();
                    return new TextDecoder().decode(bytes);
                }
                async json() { return JSON.parse(await this.text()); }
                async blob() {
                    this.bodyUsed = true;
                    return new Blob([await this._readAllBytes()], { type: this.headers.get('content-type') || '' });
                }
                async arrayBuffer() {
                    this.bodyUsed = true;
                    return (await this._readAllBytes()).buffer;
                }
                clone() {
                    if (!this._isStream) return new Response(this._body, { status: this.status, statusText: this.statusText, headers: this.headers, url: this.url });
                    return this;
                }
                static json(data, init = {}) {
                    const h = new Headers(init.headers); h.set('content-type', 'application/json');
                    return new Response(JSON.stringify(data), { ...init, headers: h });
                }
            }
            globalThis.Request = Request;
            globalThis.Response = Response;

            class XMLHttpRequest extends EventTarget {
                constructor() {
                    super();
                    this.readyState = 0;
                    this.status = 0;
                    this.statusText = '';
                    this.response = null;
                    this.responseText = '';
                    this.responseType = '';
                    this.responseURL = '';
                    this.responseXML = null;
                    this.timeout = 0;
                    this.withCredentials = false;
                    this.upload = new EventTarget();
                    this._method = 'GET';
                    this._url = '';
                    this._headers = {};
                    this._responseHeaders = null;
                    this._controller = null;
                    this._aborted = false;
                    this._timedOut = false;
                }
                open(method, url, async = true) {
                    this._method = String(method || 'GET').toUpperCase();
                    this._url = String(url);
                    this._async = async !== false;
                    this.readyState = 1;
                    this.status = 0; this.statusText = '';
                    this.response = null; this.responseText = ''; this.responseXML = null;
                    this._responseHeaders = null;
                    this._aborted = false; this._timedOut = false;
                    this.dispatchEvent(new Event('readystatechange'));
                }
                setRequestHeader(name, value) {
                    if (this.readyState !== 1 || this._controller)
                        throw new DOMException('Invalid state', 'InvalidStateError');
                    this._headers[String(name)] = String(value);
                }
                getResponseHeader(name) {
                    return this._responseHeaders ? this._responseHeaders.get(String(name)) : null;
                }
                getAllResponseHeaders() {
                    if (!this._responseHeaders) return '';
                    let out = '';
                    this._responseHeaders.forEach((v, k) => { out += k + ': ' + v + '\r\n'; });
                    return out;
                }
                overrideMimeType(value) { this._overrideMimeType = String(value); }
                abort() {
                    this._aborted = true;
                    if (this._controller) this._controller.abort();
                }
                send(body = null) {
                    if (this.readyState !== 1 || this._controller)
                        throw new DOMException('Invalid state', 'InvalidStateError');
                    this._controller = new AbortController();
                    this._aborted = false; this._timedOut = false;
                    const controller = this._controller;
                    let timer = 0;
                    if (this.timeout > 0) {
                        timer = setTimeout(() => {
                            this._timedOut = true;
                            controller.abort();
                        }, this.timeout);
                    }
                    this.dispatchEvent(new Event('loadstart'));
                    (async () => {
                        try {
                            const res = await fetch(this._url, {
                                method: this._method,
                                headers: this._headers,
                                body,
                                signal: controller.signal,
                                credentials: this.withCredentials ? 'include' : 'same-origin'
                            });
                            if (this._aborted) return;
                            this.status = res.status;
                            this.statusText = res.statusText;
                            this.responseURL = res.url;
                            this._responseHeaders = res.headers;
                            this.readyState = 2;
                            this.dispatchEvent(new Event('readystatechange'));
                            this.readyState = 3;
                            this.dispatchEvent(new Event('readystatechange'));
                            if (this.responseType === 'json') {
                                this.responseText = await res.text();
                                this.response = JSON.parse(this.responseText);
                            } else if (this.responseType === 'arraybuffer') {
                                this.response = await res.arrayBuffer();
                            } else if (this.responseType === 'blob') {
                                this.response = await res.blob();
                            } else {
                                this.responseText = await res.text();
                                this.response = this.responseText;
                                if (this.responseType === 'document') {
                                    this.responseXML = new DOMParser().parseFromString(this.responseText, 'text/html');
                                    this.response = this.responseXML;
                                }
                            }
                            this.readyState = 4;
                            this.dispatchEvent(new Event('readystatechange'));
                            this.dispatchEvent(new Event('load'));
                        } catch (e) {
                            this.readyState = 4;
                            this.dispatchEvent(new Event('readystatechange'));
                            if (this._timedOut) this.dispatchEvent(new Event('timeout'));
                            else if (this._aborted) this.dispatchEvent(new Event('abort'));
                            else {
                                this.error = e;
                                this.dispatchEvent(new Event('error'));
                            }
                        } finally {
                            if (timer) clearTimeout(timer);
                            this._controller = null;
                            this.dispatchEvent(new Event('loadend'));
                        }
                    })();
                }
            }
            const xhrStates = { UNSENT: 0, OPENED: 1, HEADERS_RECEIVED: 2, LOADING: 3, DONE: 4 };
            Object.assign(XMLHttpRequest, xhrStates);
            Object.assign(XMLHttpRequest.prototype, xhrStates);
            globalThis.XMLHttpRequest = XMLHttpRequest;

            // W3C IndexedDB 3.0 compliant in-memory implementation
            (function(){
                const dbs = new Map();
                const activeTurnTransactions = new Set();
                const NO_KEY = Symbol('NO_KEY');

                // W3C IDB 3.0 key ordering: number(1) < Date(2) < string(3) < binary(4) < Array(5)
                function keyType(k) {
                    if (typeof k === 'number') return Number.isNaN(k) ? 0 : 1;
                    if (k instanceof Date) return Number.isNaN(k.getTime()) ? 0 : 2;
                    if (typeof k === 'string') return 3;
                    if (k instanceof ArrayBuffer || ArrayBuffer.isView(k)) return 4;
                    if (Array.isArray(k)) return 5;
                    return 0;
                }
                function isValidKey(k) {
                    const t = keyType(k);
                    if (t === 0) return false;
                    if (t === 5) {
                        for (let i = 0; i < k.length; i++) if (!isValidKey(k[i])) return false;
                    }
                    return true;
                }
                function toBytes(k) {
                    if (k instanceof Uint8Array) return k;
                    if (ArrayBuffer.isView(k)) return new Uint8Array(k.buffer, k.byteOffset, k.byteLength);
                    return new Uint8Array(k);
                }
                function cmpKey(a, b) {
                    const ta = keyType(a), tb = keyType(b);
                    if (ta === 0 || tb === 0) throw new DOMException('Invalid key in indexedDB.cmp', 'DataError');
                    if (ta !== tb) return ta < tb ? -1 : 1;
                    switch (ta) {
                        case 1: return a < b ? -1 : (a > b ? 1 : 0);
                        case 2: { const da = a.getTime(), db = b.getTime(); return da < db ? -1 : (da > db ? 1 : 0); }
                        case 3: return a < b ? -1 : (a > b ? 1 : 0);
                        case 4: {
                            const ba = toBytes(a), bb = toBytes(b);
                            const n = Math.min(ba.length, bb.length);
                            for (let i = 0; i < n; i++) if (ba[i] !== bb[i]) return ba[i] < bb[i] ? -1 : 1;
                            return ba.length < bb.length ? -1 : (ba.length > bb.length ? 1 : 0);
                        }
                        case 5: {
                            const n = Math.min(a.length, b.length);
                            for (let i = 0; i < n; i++) { const c = cmpKey(a[i], b[i]); if (c !== 0) return c; }
                            return a.length < b.length ? -1 : (a.length > b.length ? 1 : 0);
                        }
                    }
                    return 0;
                }
                function findExistingKey(map, key) {
                    if ((typeof key === 'string' || typeof key === 'number') && map.has(key))
                        return key;
                    for (const k of map.keys()) {
                        if (cmpKey(k, key) === 0) return k;
                    }
                    return NO_KEY;
                }
                function getPath(obj, path) {
                    if (path == null || path === '') return undefined;
                    if (Array.isArray(path)) {
                        const out = new Array(path.length);
                        for (let i = 0; i < path.length; i++) {
                            const v = getPath(obj, path[i]);
                            if (!isValidKey(v)) return undefined;
                            out[i] = v;
                        }
                        return out;
                    }
                    let cur = obj;
                    for (const p of String(path).split('.')) {
                        if (cur == null || typeof cur !== 'object') return undefined;
                        cur = cur[p];
                    }
                    return cur;
                }
                function setPath(obj, path, val) {
                    const parts = String(path).split('.');
                    let cur = obj;
                    for (let i = 0; i < parts.length - 1; i++) {
                        if (cur[parts[i]] == null || typeof cur[parts[i]] !== 'object') cur[parts[i]] = {};
                        cur = cur[parts[i]];
                    }
                    cur[parts[parts.length - 1]] = val;
                }
                function extractIndexKeys(val, idef) {
                    const raw = getPath(val, idef.keyPath);
                    if (raw === undefined) return [];
                    if (idef.multiEntry && Array.isArray(raw)) {
                        const out = [];
                        for (const item of raw) {
                            if (!isValidKey(item)) continue;
                            if (!out.some(k => cmpKey(k, item) === 0)) out.push(item);
                        }
                        return out;
                    }
                    return isValidKey(raw) ? [raw] : [];
                }
                function makeList(arr) {
                    const a = Array.from(arr);
                    a.contains = x => a.includes(x);
                    a.item = i => (i >= 0 && i < a.length) ? a[i] : null;
                    return a;
                }
                class IDBKeyRange {
                    constructor(l, u, lo, uo) {
                        this.lower = l; this.upper = u;
                        this.lowerOpen = !!lo; this.upperOpen = !!uo;
                    }
                    includes(k) {
                        if (!isValidKey(k)) return false;
                        if (this.lower !== undefined) {
                            const c = cmpKey(k, this.lower);
                            if (c < 0 || (c === 0 && this.lowerOpen)) return false;
                        }
                        if (this.upper !== undefined) {
                            const c = cmpKey(k, this.upper);
                            if (c > 0 || (c === 0 && this.upperOpen)) return false;
                        }
                        return true;
                    }
                    static only(v) { if (!isValidKey(v)) throw new DOMException('Invalid key', 'DataError'); return new IDBKeyRange(v, v, false, false); }
                    static lowerBound(l, lo) { if (!isValidKey(l)) throw new DOMException('Invalid key', 'DataError'); return new IDBKeyRange(l, undefined, lo, false); }
                    static upperBound(u, uo) { if (!isValidKey(u)) throw new DOMException('Invalid key', 'DataError'); return new IDBKeyRange(undefined, u, false, uo); }
                    static bound(l, u, lo, uo) {
                        if (!isValidKey(l) || !isValidKey(u)) throw new DOMException('Invalid key', 'DataError');
                        const c = cmpKey(l, u);
                        if (c > 0 || (c === 0 && (lo || uo))) throw new DOMException('Invalid bounds', 'DataError');
                        return new IDBKeyRange(l, u, lo, uo);
                    }
                }
                class IDBVersionChangeEvent extends Event {
                    constructor(type, init = {}) {
                        super(type, init);
                        this.oldVersion = init.oldVersion || 0;
                        this.newVersion = init.newVersion !== undefined ? init.newVersion : null;
                    }
                }
                class IDBEventTarget {
                    constructor() { this._ls = Object.create(null); }
                    addEventListener(t, fn, opts) {
                        if (!fn) return;
                        const cap = typeof opts === 'boolean' ? opts : !!(opts && opts.capture);
                        const once = !!(opts && typeof opts === 'object' && opts.once);
                        const list = this._ls[t] || (this._ls[t] = []);
                        if (list.some(e => e.fn === fn && e.cap === cap)) return;
                        list.push({ fn, cap, once });
                    }
                    removeEventListener(t, fn, opts) {
                        const list = this._ls[t];
                        if (!list) return;
                        const cap = typeof opts === 'boolean' ? opts : !!(opts && opts.capture);
                        this._ls[t] = list.filter(e => !(e.fn === fn && e.cap === cap));
                    }
                    dispatchEvent(ev) {
                        return dispatchIdbEvent(this, ev);
                    }
                }
                function getIdbParent(target) {
                    if (target instanceof IDBRequest) return target.transaction || null;
                    if (target instanceof IDBTransaction) return target.db || null;
                    return null;
                }
                function dispatchIdbEvent(target, ev) {
                    const path = [];
                    for (let cur = target; cur; cur = getIdbParent(cur)) path.push(cur);
                    ev._target = target;
                    ev._composedPath = path.slice();
                    ev._stopped = false;
                    ev._immediateStopped = false;
                    ev._isTrusted = true;

                    const runPhase = (obj, phase) => {
                        ev._eventPhase = phase;
                        ev._currentTarget = obj;
                        ev._immediateStopped = false;
                        if (phase !== 1) {
                            const handler = obj['on' + ev.type];
                            if (typeof handler === 'function') {
                                try { handler.call(obj, ev); } catch (e) { console.error(e); }
                            }
                        }
                        if (!ev._immediateStopped) {
                            const list = (obj._ls && obj._ls[ev.type]) ? obj._ls[ev.type].slice() : [];
                            for (const entry of list) {
                                if (phase === 1 && !entry.cap) continue;
                                if (phase === 3 && entry.cap) continue;
                                if (entry.once) obj.removeEventListener(ev.type, entry.fn, entry.cap);
                                try {
                                    if (typeof entry.fn === 'function') entry.fn.call(obj, ev);
                                    else if (entry.fn && typeof entry.fn.handleEvent === 'function') entry.fn.handleEvent(ev);
                                } catch (e) { console.error(e); }
                                if (ev._immediateStopped) break;
                            }
                        }
                    };

                    // Capture
                    for (let i = path.length - 1; i >= 1 && !ev._stopped; i--) runPhase(path[i], 1);
                    // At target
                    if (!ev._stopped) runPhase(path[0], 2);
                    // Bubble
                    if (ev.bubbles && !ev._stopped) {
                        for (let i = 1; i < path.length && !ev._stopped; i++) runPhase(path[i], 3);
                    }
                    ev._currentTarget = null;
                    ev._eventPhase = 0;
                    return !ev.defaultPrevented;
                }

                class IDBRequest extends IDBEventTarget {
                    constructor(tx, source) {
                        super();
                        this.readyState = 'pending';
                        this.result = undefined;
                        this.error = null;
                        this.transaction = tx || null;
                        this.source = source || null;
                        this.onsuccess = null;
                        this.onerror = null;
                    }
                }
                class IDBOpenDBRequest extends IDBRequest {
                    constructor() {
                        super(null, null);
                        this.onupgradeneeded = null;
                        this.onblocked = null;
                    }
                }
                class IDBCursor {
                    constructor(source, dir, key, pk, req, advanceFn) {
                        this.source = source;
                        this.direction = dir;
                        this.key = key;
                        this.primaryKey = pk;
                        this.request = req;
                        this._advance = advanceFn;
                        this._gotValue = true;
                    }
                    continue(nextKey) { this._advance('continue', nextKey, undefined); }
                    continuePrimaryKey(nextKey, nextPk) { this._advance('continuePrimaryKey', nextKey, nextPk); }
                    advance(count) { this._advance('advance', count, undefined); }
                }
                class IDBCursorWithValue extends IDBCursor {
                    constructor(source, dir, key, pk, val, req, advanceFn) {
                        super(source, dir, key, pk, req, advanceFn);
                        this.value = val;
                    }
                }
                class IDBIndex {
                    constructor(store, idef) {
                        this._store = store;
                        this._idef = idef;
                        this.name = idef.name;
                        this.keyPath = idef.keyPath;
                        this.unique = idef.unique;
                        this.multiEntry = idef.multiEntry;
                        this.objectStore = store;
                    }
                    get(q) { return this._store._indexQuery(this, 'get', q); }
                    getKey(q) { return this._store._indexQuery(this, 'getKey', q); }
                    getAll(q, cnt) { return this._store._indexQuery(this, 'getAll', q, cnt); }
                    getAllKeys(q, cnt) { return this._store._indexQuery(this, 'getAllKeys', q, cnt); }
                    count(q) { return this._store._indexQuery(this, 'count', q); }
                    openCursor(q, d) { return this._store._openCursor(this, q, d, this._idef, false); }
                    openKeyCursor(q, d) { return this._store._openCursor(this, q, d, this._idef, true); }
                }

                function markTxActiveThisTurn(tx) {
                    if (!tx || tx._aborted || tx._commitRequested || tx._state === 'finished' || tx._state === 'committing')
                        return;
                    tx._state = 'active';
                    activeTurnTransactions.add(tx);
                }
                function scheduleFinishCommit(tx) {
                    if (!tx || tx._aborted || tx._state === 'finished' || tx._commitTaskQueued) return;
                    tx._state = 'committing';
                    tx._commitTaskQueued = true;
                    if (globalThis.__ftDebugEvents)
                        console.log('[idb commit-queue]', Array.from(tx.objectStoreNames).join(','));
                    __ft_enqueue_task(() => {
                        if (tx._aborted || tx._state === 'finished') return;
                        tx._state = 'finished';
                        tx._snapshots.clear();
                        if (tx.mode === 'versionchange' && tx.db && tx.db._upgradeTx === tx)
                            tx.db._upgradeTx = null;
                        if (globalThis.__ftDebugEvents)
                            console.log('[idb complete]', Array.from(tx.objectStoreNames).join(','));
                        dispatchIdbEvent(tx, new Event('complete', { bubbles: false, cancelable: false }));
                        if (typeof tx._onAfterComplete === 'function') {
                            const after = tx._onAfterComplete;
                            tx._onAfterComplete = null;
                            __ft_enqueue_task(after);
                        }
                    });
                }

                // End-of-turn cleanup called by C++ immediately AFTER microtask checkpoint completes
                globalThis.__ftIdbCleanupTransactions = function() {
                    if (activeTurnTransactions.size === 0) return;
                    const batch = Array.from(activeTurnTransactions);
                    activeTurnTransactions.clear();
                    for (const tx of batch) {
                        if (tx._aborted || tx._state === 'finished') continue;
                        if (tx._state === 'active') tx._state = 'inactive';
                        if (globalThis.__ftDebugEvents)
                            console.log('[idb cleanup]', Array.from(tx.objectStoreNames).join(','), 'state=' + tx._state, 'pending=' + tx._pending);
                        if (tx._pending === 0 && (tx._state === 'inactive' || tx._state === 'committing')) {
                            scheduleFinishCommit(tx);
                        }
                    }
                };

                function matchRange(k, q) {
                    if (q === undefined || q === null) return true;
                    if (q instanceof IDBKeyRange) return q.includes(k);
                    if (!isValidKey(q)) return false;
                    return cmpKey(k, q) === 0;
                }

                function pumpTx(tx) {
                    if (tx._queue.length === 0) {
                        tx._pumping = false;
                        return;
                    }
                    const op = tx._queue.shift();
                    if (tx._queue.length > 0) {
                        __ft_enqueue_task(() => pumpTx(tx));
                    } else {
                        tx._pumping = false;
                    }
                    const req = op.req;
                    if (tx._aborted || tx._state === 'finished') {
                        tx._pending = Math.max(0, tx._pending - 1);
                        req.readyState = 'done';
                        req.error = new DOMException('Transaction was aborted', 'AbortError');
                        req.result = undefined;
                        dispatchIdbEvent(req, new Event('error', { bubbles: true, cancelable: true }));
                        return;
                    }
                    let ok = true, result = undefined, err = null;
                    try {
                        result = op.exec();
                    } catch (e) {
                        ok = false;
                        err = e instanceof Error ? e : new DOMException(String(e), 'UnknownError');
                    }
                    tx._pending = Math.max(0, tx._pending - 1);
                    req.readyState = 'done';
                    if (ok) {
                        req.result = result;
                        req.error = null;
                    } else {
                        req.result = undefined;
                        req.error = err;
                    }
                    if (globalThis.__ftDebugEvents)
                        console.log('[idb req]', op.label || 'op', ok ? 'ok' : ('err:' + err.name), 'pending=' + tx._pending);

                    // Reactivate transaction for the duration of this event dispatch + subsequent microtask checkpoint
                    if (!tx._aborted && !tx._commitRequested && tx._state !== 'finished')
                        markTxActiveThisTurn(tx);

                    if (ok) {
                        dispatchIdbEvent(req, new Event('success', { bubbles: false, cancelable: false }));
                    } else {
                        const ev = new Event('error', { bubbles: true, cancelable: true });
                        dispatchIdbEvent(req, ev);
                        if (!ev.defaultPrevented && !tx._aborted && tx._state !== 'finished') {
                            tx._abortInternal(err);
                            return;
                        }
                    }

                    if (tx._commitRequested && tx._pending === 0 && !tx._aborted) {
                        scheduleFinishCommit(tx);
                    }
                }

                function enqueueTxOp(tx, req, label, exec) {
                    if (tx._state !== 'active')
                        throw new DOMException("The transaction is not active.", 'TransactionInactiveError');
                    tx._pending++;
                    tx._queue.push({ req, label, exec });
                    if (!tx._pumping) {
                        tx._pumping = true;
                        __ft_enqueue_task(() => pumpTx(tx));
                    }
                    return req;
                }

                class IDBObjectStore {
                    constructor(def, tx) {
                        this._def = def;
                        this.name = def.name;
                        this.keyPath = def.keyPath;
                        this.autoIncrement = def.autoIncrement;
                        this.transaction = tx;
                    }
                    get indexNames() { return makeList(this._def.indexes.keys()); }
                    _requireWrite() {
                        if (this.transaction._state !== 'active')
                            throw new DOMException('The transaction is not active.', 'TransactionInactiveError');
                        if (this.transaction.mode === 'readonly')
                            throw new DOMException('Transaction is readonly.', 'ReadOnlyError');
                    }
                    _snapshotForRollback() {
                        const tx = this.transaction;
                        if (!tx._snapshots.has(this._def)) {
                            tx._snapshots.set(this._def, {
                                records: new Map(this._def.records),
                                seq: this._def.seq
                            });
                        }
                    }
                    _sortedPrimary() {
                        const arr = [];
                        for (const [k, v] of this._def.records.entries()) arr.push([k, k, v]);
                        arr.sort((a, b) => cmpKey(a[0], b[0]));
                        return arr;
                    }
                    _sortedIndex(idef) {
                        const arr = [];
                        for (const [pk, v] of this._def.records.entries()) {
                            for (const ik of extractIndexKeys(v, idef))
                                arr.push([ik, pk, v]);
                        }
                        arr.sort((a, b) => {
                            const c = cmpKey(a[0], b[0]);
                            return c !== 0 ? c : cmpKey(a[1], b[1]);
                        });
                        return arr;
                    }
                    createIndex(name, keyPath, opts = {}) {
                        if (this.transaction.mode !== 'versionchange' || this.transaction._state !== 'active')
                            throw new DOMException('createIndex requires an active versionchange transaction', 'InvalidStateError');
                        if (this._def.indexes.has(name))
                            throw new DOMException('Index already exists: ' + name, 'ConstraintError');
                        const idef = { name, keyPath, unique: !!opts.unique, multiEntry: !!opts.multiEntry };
                        this._def.indexes.set(name, idef);
                        return new IDBIndex(this, idef);
                    }
                    deleteIndex(name) {
                        if (this.transaction.mode !== 'versionchange' || this.transaction._state !== 'active')
                            throw new DOMException('deleteIndex requires an active versionchange transaction', 'InvalidStateError');
                        this._def.indexes.delete(name);
                    }
                    index(name) {
                        const idef = this._def.indexes.get(name);
                        if (!idef) throw new DOMException('Index not found: ' + name, 'NotFoundError');
                        return new IDBIndex(this, idef);
                    }
                    _writeRecord(val, key, isAdd) {
                        this._requireWrite();
                        const cloned = structuredClone(val);
                        const def = this._def;
                        const req = new IDBRequest(this.transaction, this);
                        return enqueueTxOp(this.transaction, req, def.name + (isAdd ? '.add' : '.put'), () => {
                            let k = key;
                            if (def.keyPath != null) {
                                if (k !== undefined) throw new DOMException('Key argument not allowed with keyPath', 'DataError');
                                k = getPath(cloned, def.keyPath);
                                if (k === undefined && def.autoIncrement) {
                                    k = ++def.seq;
                                    setPath(cloned, def.keyPath, k);
                                }
                            } else if (k === undefined && def.autoIncrement) {
                                k = ++def.seq;
                            }
                            if (!isValidKey(k)) throw new DOMException('Invalid key', 'DataError');

                            const existing = findExistingKey(def.records, k);
                            if (isAdd && existing !== NO_KEY)
                                throw new DOMException('Key already exists in object store', 'ConstraintError');

                            // Validate unique indexes
                            for (const idef of def.indexes.values()) {
                                if (!idef.unique) continue;
                                const newKeys = extractIndexKeys(cloned, idef);
                                if (newKeys.length === 0) continue;
                                for (const [otherPk, otherVal] of def.records.entries()) {
                                    if (existing !== NO_KEY && cmpKey(otherPk, k) === 0) continue;
                                    const otherKeys = extractIndexKeys(otherVal, idef);
                                    for (const nk of newKeys) {
                                        if (otherKeys.some(ok => cmpKey(ok, nk) === 0))
                                            throw new DOMException('Unique index constraint violated: ' + idef.name, 'ConstraintError');
                                    }
                                }
                            }

                            this._snapshotForRollback();
                            if (existing !== NO_KEY && existing !== k) def.records.delete(existing);
                            def.records.set(k, cloned);
                            if (def.autoIncrement && typeof k === 'number' && Number.isFinite(k) && k > def.seq)
                                def.seq = Math.floor(k);
                            return structuredClone(k);
                        });
                    }
                    put(val, key) { return this._writeRecord(val, key, false); }
                    add(val, key) { return this._writeRecord(val, key, true); }
                    get(q) {
                        const req = new IDBRequest(this.transaction, this);
                        return enqueueTxOp(this.transaction, req, this._def.name + '.get', () => {
                            if (q !== undefined && q !== null && !(q instanceof IDBKeyRange)) {
                                const ek = findExistingKey(this._def.records, q);
                                return ek !== NO_KEY ? structuredClone(this._def.records.get(ek)) : undefined;
                            }
                            const m = this._sortedPrimary().find(x => matchRange(x[0], q));
                            return m ? structuredClone(m[2]) : undefined;
                        });
                    }
                    getKey(q) {
                        const req = new IDBRequest(this.transaction, this);
                        return enqueueTxOp(this.transaction, req, this._def.name + '.getKey', () => {
                            const m = this._sortedPrimary().find(x => matchRange(x[0], q));
                            return m ? structuredClone(m[1]) : undefined;
                        });
                    }
                    getAll(q, cnt) {
                        const req = new IDBRequest(this.transaction, this);
                        return enqueueTxOp(this.transaction, req, this._def.name + '.getAll', () => {
                            let a = this._sortedPrimary().filter(x => matchRange(x[0], q)).map(x => structuredClone(x[2]));
                            if (cnt != null && cnt > 0) a = a.slice(0, cnt);
                            return a;
                        });
                    }
                    getAllKeys(q, cnt) {
                        const req = new IDBRequest(this.transaction, this);
                        return enqueueTxOp(this.transaction, req, this._def.name + '.getAllKeys', () => {
                            let a = this._sortedPrimary().filter(x => matchRange(x[0], q)).map(x => structuredClone(x[1]));
                            if (cnt != null && cnt > 0) a = a.slice(0, cnt);
                            return a;
                        });
                    }
                    delete(q) {
                        this._requireWrite();
                        const req = new IDBRequest(this.transaction, this);
                        return enqueueTxOp(this.transaction, req, this._def.name + '.delete', () => {
                            this._snapshotForRollback();
                            for (const [k] of this._sortedPrimary()) {
                                if (matchRange(k, q)) this._def.records.delete(k);
                            }
                            return undefined;
                        });
                    }
                    clear() {
                        this._requireWrite();
                        const req = new IDBRequest(this.transaction, this);
                        return enqueueTxOp(this.transaction, req, this._def.name + '.clear', () => {
                            this._snapshotForRollback();
                            this._def.records.clear();
                            return undefined;
                        });
                    }
                    count(q) {
                        const req = new IDBRequest(this.transaction, this);
                        return enqueueTxOp(this.transaction, req, this._def.name + '.count', () => {
                            return this._sortedPrimary().filter(x => matchRange(x[0], q)).length;
                        });
                    }
                    _indexQuery(idxObj, opName, q, cnt) {
                        const req = new IDBRequest(this.transaction, idxObj);
                        return enqueueTxOp(this.transaction, req, this._def.name + '.' + idxObj.name + '.' + opName, () => {
                            const rows = this._sortedIndex(idxObj._idef).filter(x => matchRange(x[0], q));
                            if (opName === 'get') return rows.length ? structuredClone(rows[0][2]) : undefined;
                            if (opName === 'getKey') return rows.length ? structuredClone(rows[0][1]) : undefined;
                            if (opName === 'count') return rows.length;
                            let out = rows.map(x => structuredClone(opName === 'getAll' ? x[2] : x[1]));
                            if (cnt != null && cnt > 0) out = out.slice(0, cnt);
                            return out;
                        });
                    }
                    _openCursor(source, query, dir, idef, keyOnly) {
                        const direction = dir || 'next';
                        const isPrev = direction === 'prev' || direction === 'prevunique';
                        const isUnique = direction === 'nextunique' || direction === 'prevunique';
                        const req = new IDBRequest(this.transaction, source);
                        const tx = this.transaction;
                        const store = this;

                        let started = false;
                        let posKey = NO_KEY;
                        let posPk = NO_KEY;

                        const getRows = () => {
                            let rows = (idef ? store._sortedIndex(idef) : store._sortedPrimary())
                                .filter(r => matchRange(r[0], query));
                            if (isUnique) {
                                const dedup = [];
                                for (const r of rows) {
                                    if (dedup.length === 0 || cmpKey(dedup[dedup.length - 1][0], r[0]) !== 0)
                                        dedup.push(r);
                                }
                                rows = dedup;
                            }
                            if (isPrev) rows.reverse();
                            return rows;
                        };

                        const scheduleStep = (mode, arg1, arg2) => {
                            req.readyState = 'pending';
                            enqueueTxOp(tx, req, store._def.name + '.cursor', () => {
                                const rows = getRows();
                                let hit = null;
                                if (!started) {
                                    started = true;
                                    hit = rows.length ? rows[0] : null;
                                } else {
                                    // Find current position strictly past (posKey, posPk)
                                    let idx = 0;
                                    while (idx < rows.length) {
                                        const ck = cmpKey(rows[idx][0], posKey);
                                        const cpk = cmpKey(rows[idx][1], posPk);
                                        const past = isPrev
                                            ? (ck < 0 || (ck === 0 && (isUnique ? false : cpk < 0)))
                                            : (ck > 0 || (ck === 0 && (isUnique ? false : cpk > 0)));
                                        if (past) break;
                                        idx++;
                                    }
                                    if (mode === 'advance') {
                                        const n = Math.max(1, Number(arg1) | 0);
                                        idx += (n - 1);
                                    } else if (mode === 'continue' && arg1 !== undefined) {
                                        while (idx < rows.length) {
                                            const c = cmpKey(rows[idx][0], arg1);
                                            if (isPrev ? c <= 0 : c >= 0) break;
                                            idx++;
                                        }
                                    } else if (mode === 'continuePrimaryKey') {
                                        while (idx < rows.length) {
                                            const ck = cmpKey(rows[idx][0], arg1);
                                            const cpk = cmpKey(rows[idx][1], arg2);
                                            const ok = isPrev ? (ck < 0 || (ck === 0 && cpk <= 0)) : (ck > 0 || (ck === 0 && cpk >= 0));
                                            if (ok) break;
                                            idx++;
                                        }
                                    }
                                    hit = idx < rows.length ? rows[idx] : null;
                                }
                                if (!hit) return null;
                                const [k, pk, val] = hit;
                                posKey = k;
                                posPk = pk;
                                const advanceFn = (m, a1, a2) => {
                                    if (tx._state !== 'active')
                                        throw new DOMException('The transaction is not active.', 'TransactionInactiveError');
                                    scheduleStep(m, a1, a2);
                                };
                                const cur = keyOnly
                                    ? new IDBCursor(source, direction, structuredClone(k), structuredClone(pk), req, advanceFn)
                                    : new IDBCursorWithValue(source, direction, structuredClone(k), structuredClone(pk), structuredClone(val), req, advanceFn);
                                cur.update = (nv) => {
                                    store._requireWrite();
                                    const cloned = structuredClone(nv);
                                    const ureq = new IDBRequest(tx, cur);
                                    return enqueueTxOp(tx, ureq, store._def.name + '.cursor.update', () => {
                                        store._snapshotForRollback();
                                        const ek = findExistingKey(store._def.records, pk);
                                        store._def.records.set(ek !== NO_KEY ? ek : pk, cloned);
                                        return structuredClone(pk);
                                    });
                                };
                                cur.delete = () => {
                                    store._requireWrite();
                                    const dreq = new IDBRequest(tx, cur);
                                    return enqueueTxOp(tx, dreq, store._def.name + '.cursor.delete', () => {
                                        store._snapshotForRollback();
                                        const ek = findExistingKey(store._def.records, pk);
                                        if (ek !== NO_KEY) store._def.records.delete(ek);
                                        return undefined;
                                    });
                                };
                                return cur;
                            });
                        };
                        scheduleStep('init');
                        return req;
                    }
                    openCursor(q, d) { return this._openCursor(this, q, d, null, false); }
                    openKeyCursor(q, d) { return this._openCursor(this, q, d, null, true); }
                }

                class IDBTransaction extends IDBEventTarget {
                    constructor(db, names, mode, opts = {}) {
                        super();
                        this.db = db;
                        this.mode = mode || 'readonly';
                        this.durability = (opts && opts.durability) || 'default';
                        this.error = null;
                        this.oncomplete = null;
                        this.onabort = null;
                        this.onerror = null;
                        this._storeNames = typeof names === 'string' ? [names] : Array.from(names);
                        this._state = 'active';
                        this._pending = 0;
                        this._aborted = false;
                        this._commitRequested = false;
                        this._commitTaskQueued = false;
                        this._pumping = false;
                        this._queue = [];
                        this._snapshots = new Map();
                        this._storesCache = new Map();
                        this._onAfterComplete = null;
                        this._onAfterAbort = null;
                        markTxActiveThisTurn(this);
                        if (globalThis.__ftDebugEvents)
                            console.log('[idb tx create]', this.mode, this._storeNames.join(','));
                    }
                    get objectStoreNames() {
                        if (this.mode === 'versionchange') return makeList(this.db._data.stores.keys());
                        return makeList(this._storeNames);
                    }
                    objectStore(name) {
                        if (this._state === 'finished')
                            throw new DOMException('Transaction has already finished', 'InvalidStateError');
                        if (this.mode !== 'versionchange' && !this._storeNames.includes(name))
                            throw new DOMException('Store not in transaction scope: ' + name, 'NotFoundError');
                        const def = this.db._data.stores.get(name);
                        if (!def) throw new DOMException('Store not found: ' + name, 'NotFoundError');
                        let view = this._storesCache.get(name);
                        if (!view) { view = new IDBObjectStore(def, this); this._storesCache.set(name, view); }
                        return view;
                    }
                    commit() {
                        if (this._state !== 'active')
                            throw new DOMException('Cannot commit an inactive or finished transaction', 'InvalidStateError');
                        if (globalThis.__ftDebugEvents)
                            console.log('[idb commit]', Array.from(this.objectStoreNames).join(','), 'pending=' + this._pending);
                        this._commitRequested = true;
                        this._state = 'committing';
                        activeTurnTransactions.delete(this);
                        if (this._pending === 0) scheduleFinishCommit(this);
                    }
                    abort() {
                        if (this._state === 'finished' || this._state === 'committing')
                            throw new DOMException('Cannot abort a committing or finished transaction', 'InvalidStateError');
                        this._abortInternal(null);
                    }
                    _abortInternal(err) {
                        if (this._aborted) return;
                        this._aborted = true;
                        this._state = 'finished';
                        activeTurnTransactions.delete(this);
                        this.error = err || this.error || null;
                        // Roll back all mutations performed in this transaction
                        for (const [def, snap] of this._snapshots.entries()) {
                            def.records = snap.records;
                            def.seq = snap.seq;
                        }
                        this._snapshots.clear();
                        if (this.mode === 'versionchange' && this.db && this.db._upgradeTx === this)
                            this.db._upgradeTx = null;
                        __ft_enqueue_task(() => {
                            // Drain any remaining queued requests with AbortError before firing abort
                            while (this._queue.length > 0) {
                                const op = this._queue.shift();
                                this._pending = Math.max(0, this._pending - 1);
                                op.req.readyState = 'done';
                                op.req.error = new DOMException('Transaction was aborted', 'AbortError');
                                op.req.result = undefined;
                                dispatchIdbEvent(op.req, new Event('error', { bubbles: true, cancelable: true }));
                            }
                            this._pumping = false;
                            if (globalThis.__ftDebugEvents)
                                console.log('[idb abort]', Array.from(this.objectStoreNames).join(','));
                            dispatchIdbEvent(this, new Event('abort', { bubbles: true, cancelable: false }));
                            if (typeof this._onAfterAbort === 'function') {
                                const after = this._onAfterAbort;
                                this._onAfterAbort = null;
                                __ft_enqueue_task(after);
                            }
                        });
                    }
                }

                class IDBDatabase extends IDBEventTarget {
                    constructor(data) {
                        super();
                        this._data = data;
                        this._upgradeTx = null;
                        this._closed = false;
                        this.onabort = null;
                        this.onclose = null;
                        this.onerror = null;
                        this.onversionchange = null;
                    }
                    get name() { return this._data.name; }
                    get version() { return this._data.version; }
                    get objectStoreNames() { return makeList(this._data.stores.keys()); }
                    createObjectStore(name, opts = {}) {
                        if (!this._upgradeTx || this._upgradeTx._state !== 'active')
                            throw new DOMException('createObjectStore requires an active versionchange transaction', 'InvalidStateError');
                        if (this._data.stores.has(name))
                            throw new DOMException('Object store already exists: ' + name, 'ConstraintError');
                        const def = { name, keyPath: opts.keyPath ?? null, autoIncrement: !!opts.autoIncrement, seq: 0, records: new Map(), indexes: new Map() };
                        this._data.stores.set(name, def);
                        return this._upgradeTx.objectStore(name);
                    }
                    deleteObjectStore(name) {
                        if (!this._upgradeTx || this._upgradeTx._state !== 'active')
                            throw new DOMException('deleteObjectStore requires an active versionchange transaction', 'InvalidStateError');
                        this._data.stores.delete(name);
                    }
                    transaction(names, mode = 'readonly', opts = {}) {
                        if (this._closed) throw new DOMException('Database connection is closing', 'InvalidStateError');
                        if (mode !== 'readonly' && mode !== 'readwrite')
                            throw new TypeError('Invalid transaction mode: ' + mode);
                        const list = typeof names === 'string' ? [names] : Array.from(names);
                        if (list.length === 0) throw new DOMException('Transaction requires at least one store', 'InvalidAccessError');
                        for (const n of list) {
                            if (!this._data.stores.has(n))
                                throw new DOMException('Store not found: ' + n, 'NotFoundError');
                        }
                        return new IDBTransaction(this, list, mode, opts);
                    }
                    close() { this._closed = true; }
                }

                globalThis.IDBKeyRange = IDBKeyRange;
                globalThis.IDBVersionChangeEvent = IDBVersionChangeEvent;
                globalThis.IDBDatabase = IDBDatabase;
                globalThis.IDBTransaction = IDBTransaction;
                globalThis.IDBObjectStore = IDBObjectStore;
                globalThis.IDBIndex = IDBIndex;
                globalThis.IDBRequest = IDBRequest;
                globalThis.IDBOpenDBRequest = IDBOpenDBRequest;
                globalThis.IDBCursor = IDBCursor;
                globalThis.IDBCursorWithValue = IDBCursorWithValue;

                globalThis.indexedDB = {
                    cmp: cmpKey,
                    open(name, version) {
                        const req = new IDBOpenDBRequest();
                        __ft_enqueue_task(() => {
                            let data = dbs.get(name);
                            const oldVersion = data ? data.version : 0;
                            if (!data) { data = { name, version: 0, stores: new Map() }; dbs.set(name, data); }
                            const targetVer = version === undefined ? (oldVersion || 1) : Number(version);
                            if (targetVer < oldVersion) {
                                req.readyState = 'done';
                                req.error = new DOMException('Requested version is less than existing version', 'VersionError');
                                dispatchIdbEvent(req, new Event('error', { bubbles: true, cancelable: true }));
                                return;
                            }
                            const db = new IDBDatabase(data);
                            req.result = db;
                            if (targetVer > oldVersion) {
                                data.version = targetVer;
                                const tx = new IDBTransaction(db, Array.from(data.stores.keys()), 'versionchange');
                                db._upgradeTx = tx;
                                req.transaction = tx;
                                req.readyState = 'done';
                                tx._onAfterComplete = () => {
                                    req.transaction = null;
                                    req.readyState = 'done';
                                    dispatchIdbEvent(req, new Event('success', { bubbles: false, cancelable: false }));
                                };
                                tx._onAfterAbort = () => {
                                    data.version = oldVersion;
                                    if (oldVersion === 0) dbs.delete(name);
                                    req.transaction = null;
                                    req.readyState = 'done';
                                    req.result = undefined;
                                    req.error = tx.error || new DOMException('Upgrade transaction aborted', 'AbortError');
                                    dispatchIdbEvent(req, new Event('error', { bubbles: true, cancelable: true }));
                                };
                                const upgEv = new IDBVersionChangeEvent('upgradeneeded', { oldVersion, newVersion: targetVer });
                                dispatchIdbEvent(req, upgEv);
                            } else {
                                req.readyState = 'done';
                                dispatchIdbEvent(req, new Event('success', { bubbles: false, cancelable: false }));
                            }
                        });
                        return req;
                    },
                    deleteDatabase(name) {
                        const req = new IDBOpenDBRequest();
                        __ft_enqueue_task(() => {
                            const oldVersion = dbs.has(name) ? dbs.get(name).version : 0;
                            dbs.delete(name);
                            req.readyState = 'done';
                            req.result = undefined;
                            dispatchIdbEvent(req, new IDBVersionChangeEvent('success', { oldVersion, newVersion: null }));
                        });
                        return req;
                    },
                    databases() {
                        return Promise.resolve(Array.from(dbs.values()).map(d => ({ name: d.name, version: d.version })));
                    }
                };
            })();
            (function(){
                function makeStorage(){
                    var map = Object.create(null);
                    return {
                        getItem: function(k){ return Object.prototype.hasOwnProperty.call(map, k) ? map[k] : null; },
                        setItem: function(k, v){ map[String(k)] = String(v); },
                        removeItem: function(k){ delete map[String(k)]; },
                        clear: function(){ map = Object.create(null); },
                        get length(){ return Object.keys(map).length; },
                        key: function(i){ return Object.keys(map)[i] || null; }
                    };
                }
                globalThis.localStorage = makeStorage();
                globalThis.sessionStorage = makeStorage();
            })();
        )JS";
        JSValue r = JS_Eval(m_ctx, shims, std::strlen(shims), "<web-shims>", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(r))
            emit_console(ConsoleLevel::Error, "web-shims error: " + format_exception());
        JS_FreeValue(m_ctx, r);

        // Cache internal JS helpers once per realm to avoid repeated JS_Eval compilation
        m_idb_cleanup_fn = get_global_prop("__ftIdbCleanupTransactions");
        if (!JS_IsFunction(m_ctx, m_idb_cleanup_fn)) {
            JS_FreeValue(m_ctx, m_idb_cleanup_fn);
            m_idb_cleanup_fn = JS_UNDEFINED;
        }
        m_check_ro_fn = get_global_prop("__ftCheckResizeObservers");
        if (!JS_IsFunction(m_ctx, m_check_ro_fn)) {
            JS_FreeValue(m_ctx, m_check_ro_fn);
            m_check_ro_fn = JS_UNDEFINED;
        }
        m_viewport_change_fn = get_global_prop("__ftNotifyViewportChange");
        if (!JS_IsFunction(m_ctx, m_viewport_change_fn)) {
            JS_FreeValue(m_ctx, m_viewport_change_fn);
            m_viewport_change_fn = JS_UNDEFINED;
        }
        auto eval_helper = [this](const char *src, const char *name) -> JSValue {
            JSValue v = JS_Eval(m_ctx, src, std::strlen(src), name, JS_EVAL_TYPE_GLOBAL);
            if (JS_IsException(v)) {
                emit_console(ConsoleLevel::Error, std::string(name) + ": " + format_exception());
                JS_FreeValue(m_ctx, v);
                return JS_UNDEFINED;
            }
            return v;
        };
        m_make_dom_rect_fn = eval_helper("(function(x,y,w,h){ return new DOMRect(x,y,w,h); })", "<dom-rect>");
        m_classlist_fn = eval_helper(R"JS(
            (function(el){
                function tokens() {
                    const c = el.getAttribute('class') || '';
                    return c.trim() ? c.trim().split(/\s+/) : [];
                }
                return {
                    get length() { return tokens().length; },
                    get value() { return el.getAttribute('class') || ''; },
                    set value(v) { el.setAttribute('class', String(v)); },
                    item(i) { const t = tokens(); return (i >= 0 && i < t.length) ? t[i] : null; },
                    add: function(){ for (var i=0;i<arguments.length;i++) el._clAdd(String(arguments[i])); },
                    remove: function(){ for (var i=0;i<arguments.length;i++) el._clRemove(String(arguments[i])); },
                    replace: function(a, b){
                        const sa = String(a), sb = String(b);
                        if (!el._clContains(sa)) return false;
                        el._clRemove(sa); el._clAdd(sb); return true;
                    },
                    toggle: function(c, force){
                        if (arguments.length >= 2) {
                            if (force) { el._clAdd(String(c)); return true; }
                            el._clRemove(String(c)); return false;
                        }
                        return el._clToggle(String(c));
                    },
                    contains: function(c){ return el._clContains(String(c)); },
                    forEach: function(cb, thisArg){ tokens().forEach((v, i) => cb.call(thisArg, v, i, this)); },
                    entries: function(){ return tokens().entries(); },
                    keys: function(){ return tokens().keys(); },
                    values: function(){ return tokens().values(); },
                    toString: function(){ return el.getAttribute('class') || ''; },
                    [Symbol.iterator]: function(){ return tokens()[Symbol.iterator](); }
                };
            })
        )JS", "<classList>");
        m_dataset_fn = eval_helper(R"JS(
            (function(el){
                function toAttr(p){ return 'data-' + String(p).replace(/[A-Z]/g, m => '-' + m.toLowerCase()); }
                return new Proxy({}, {
                    get: function(_, p){ if (typeof p !== 'string') return undefined; const v = el.getAttribute(toAttr(p)); return v === null ? undefined : v; },
                    set: function(_, p, v){ if (typeof p === 'string') el.setAttribute(toAttr(p), String(v)); return true; },
                    deleteProperty: function(_, p){ if (typeof p === 'string') el.removeAttribute(toAttr(p)); return true; },
                    has: function(_, p){ return typeof p === 'string' && el.hasAttribute(toAttr(p)); }
                });
            })
        )JS", "<dataset>");
        m_attributes_fn = eval_helper(R"JS(
            (function(el){
                function makeAttr(name) {
                    const val = el.getAttribute(name);
                    if (val === null) return null;
                    return {
                        name: name,
                        localName: name,
                        nodeName: name,
                        nodeType: 2,
                        specified: true,
                        ownerElement: el,
                        get value() { const cur = el.getAttribute(name); return cur === null ? val : cur; },
                        set value(v) { el.setAttribute(name, String(v)); },
                        get nodeValue() { return this.value; },
                        set nodeValue(v) { this.value = v; }
                    };
                }
                const methods = {
                    item(i) {
                        const names = el.getAttributeNames();
                        const idx = Number(i);
                        return (idx >= 0 && idx < names.length) ? makeAttr(names[idx]) : null;
                    },
                    getNamedItem(name) { return makeAttr(String(name)); },
                    getNamedItemNS(_, name) { return makeAttr(String(name)); },
                    setNamedItem(attr) {
                        if (attr && attr.name) el.setAttribute(String(attr.name), String(attr.value ?? ''));
                        return null;
                    },
                    setNamedItemNS(attr) { return methods.setNamedItem(attr); },
                    removeNamedItem(name) {
                        const old = makeAttr(String(name));
                        el.removeAttribute(String(name));
                        return old;
                    },
                    removeNamedItemNS(_, name) { return methods.removeNamedItem(name); }
                };
                return new Proxy({}, {
                    get(_, prop) {
                        if (prop === 'length') return el.getAttributeNames().length;
                        if (prop === Symbol.iterator) {
                            return function*() {
                                const names = el.getAttributeNames();
                                for (let i = 0; i < names.length; ++i) {
                                    const a = makeAttr(names[i]);
                                    if (a) yield a;
                                }
                            };
                        }
                        if (typeof prop === 'string') {
                            if (prop in methods) return methods[prop];
                            const idx = Number(prop);
                            if (Number.isInteger(idx) && idx >= 0 && String(idx) === prop) {
                                const names = el.getAttributeNames();
                                return idx < names.length ? makeAttr(names[idx]) : undefined;
                            }
                            if (el.hasAttribute(prop)) return makeAttr(prop);
                        }
                        return undefined;
                    },
                    has(_, prop) {
                        if (prop === 'length') return true;
                        if (typeof prop === 'string') {
                            if (prop in methods) return true;
                            const idx = Number(prop);
                            if (Number.isInteger(idx) && idx >= 0 && String(idx) === prop)
                                return idx < el.getAttributeNames().length;
                            return el.hasAttribute(prop);
                        }
                        return false;
                    },
                    ownKeys() {
                        const names = el.getAttributeNames();
                        const keys = [];
                        for (let i = 0; i < names.length; ++i) keys.push(String(i));
                        return keys;
                    },
                    getOwnPropertyDescriptor(_, prop) {
                        if (typeof prop === 'string') {
                            const idx = Number(prop);
                            if (Number.isInteger(idx) && idx >= 0 && String(idx) === prop) {
                                const names = el.getAttributeNames();
                                if (idx < names.length)
                                    return { configurable: true, enumerable: true, value: makeAttr(names[idx]) };
                            }
                        }
                        return undefined;
                    }
                });
            })
        )JS", "<attributes>");
        m_sheet_fn = eval_helper("(function(el){ return new CSSStyleSheet({ _ownerEl: el }); })", "<style-sheet>");
        m_make_event_fn = eval_helper(R"JS(
            (function(type, bubbles, cancelable) {
                const init = { bubbles: !!bubbles, cancelable: !!cancelable, composed: true };
                if (type === 'click' || type === 'dblclick' || type === 'mousedown' || type === 'mouseup' ||
                    type === 'mousemove' || type === 'mouseover' || type === 'mouseout' ||
                    type === 'mouseenter' || type === 'mouseleave' || type === 'contextmenu')
                    return new MouseEvent(type, init);
                if (type === 'pointerdown' || type === 'pointerup' || type === 'pointermove' ||
                    type === 'pointerenter' || type === 'pointerleave')
                    return new PointerEvent(type, init);
                if (type === 'input' || type === 'beforeinput')
                    return new InputEvent(type, init);
                if (type === 'focus' || type === 'blur' || type === 'focusin' || type === 'focusout')
                    return new FocusEvent(type, init);
                if (type === 'submit')
                    return new SubmitEvent(type, init);
                return new Event(type, init);
            })
        )JS", "<make-event>");
        m_make_stream_resp_fn = eval_helper(R"JS(
            (function(m, fid) {
                let ctrl;
                const stream = new ReadableStream({
                    start(c) { ctrl = c; },
                    cancel() { __ft_abort_fetch(fid); }
                });
                const res = new Response(stream, {
                    status: m.status, statusText: m.statusText,
                    headers: m.headers, url: m.url
                });
                return {
                    res,
                    push(u8) { if (ctrl && u8 && u8.byteLength > 0) ctrl.enqueue(u8); },
                    end(ok, err) {
                        if (!ctrl) return;
                        if (ok) ctrl.close();
                        else ctrl.error(new DOMException(
                            err || 'Stream aborted',
                            err === 'AbortError' ? 'AbortError' : 'NetworkError'
                        ));
                    }
                };
            })
        )JS", "<fetch-stream>");
        m_make_fetch_err_fn = eval_helper(R"JS(
            (function(m) {
                return m === 'AbortError'
                    ? new DOMException('The operation was aborted.', 'AbortError')
                    : new TypeError('Failed to fetch: ' + m);
            })
        )JS", "<fetch-err>");
        m_sync_ce_fn = eval_helper(R"JS(
            (function(el, text) {
                try {
                    const view = el && el.cmTile && el.cmTile.root && el.cmTile.root.view;
                    if (view && view.state && typeof view.dispatch === 'function') {
                        const cur = view.state.doc.toString();
                        if (cur !== text) {
                            view.dispatch({
                                changes: { from: 0, to: cur.length, insert: text },
                                selection: { anchor: text.length }
                            });
                        }
                        return;
                    }
                    el.textContent = text;
                    el.dispatchEvent(new InputEvent('input', { bubbles: true, data: text, inputType: 'insertText' }));
                } catch (e) { console.error(e); }
            })
        )JS", "<sync-ce>");
        m_wire_abort_fn = eval_helper(R"JS(
            (function(sig, fid) {
                if (!sig) return;
                if (sig.aborted) { __ft_abort_fetch(fid); return; }
                if (typeof sig.addEventListener === 'function')
                    sig.addEventListener('abort', () => __ft_abort_fetch(fid), { once: true });
            })
        )JS", "<wire-abort>");
        m_wire_listener_signal_fn = eval_helper(R"JS(
            (function(target, type, fn, cap, sig) {
                if (sig && typeof sig.addEventListener === 'function')
                    sig.addEventListener('abort', () => target.removeEventListener(type, fn, cap), { once: true });
            })
        )JS", "<wire-listener-signal>");
#ifdef FT_DEBUG_EVENTS
        JSValue debug = JS_Eval(m_ctx, "globalThis.__ftDebugEvents = true", 32,
                                "<debug-events>", JS_EVAL_TYPE_GLOBAL);
        JS_FreeValue(m_ctx, debug);
#endif
    }

    static JSClassID s_node_class_id;

    JSRuntime      *m_rt = nullptr;
    JSContext      *m_ctx = nullptr;
    DomDocument    *m_doc = nullptr;
    DomNode        *m_current_script = nullptr;
    JsHostCallbacks m_cb;

    JSValue         m_style_proxy_fn = JS_UNDEFINED;
    JSValue         m_idb_cleanup_fn = JS_UNDEFINED;
    JSValue         m_make_event_fn = JS_UNDEFINED;
    JSValue         m_make_stream_resp_fn = JS_UNDEFINED;
    JSValue         m_make_fetch_err_fn = JS_UNDEFINED;
    JSValue         m_sync_ce_fn = JS_UNDEFINED;
    JSValue         m_wire_abort_fn = JS_UNDEFINED;
    JSValue         m_wire_listener_signal_fn = JS_UNDEFINED;
    JSValue         m_check_ro_fn = JS_UNDEFINED;
    JSValue         m_viewport_change_fn = JS_UNDEFINED;
    JSValue         m_make_dom_rect_fn = JS_UNDEFINED;
    JSValue         m_classlist_fn = JS_UNDEFINED;
    JSValue         m_dataset_fn = JS_UNDEFINED;
    JSValue         m_attributes_fn = JS_UNDEFINED;
    JSValue         m_sheet_fn = JS_UNDEFINED;
    JSValue         m_custom_constructing = JS_UNDEFINED;

    bool            m_perf_enabled = false;
    JsPerfStats     m_perf_stats;

    int               m_js_depth = 0;
    bool              m_in_microtask_checkpoint = false;
    bool              m_has_enter_capture = false;
    bool              m_deadline_armed = false;
    Clock::time_point m_deadline;

    uint64_t m_next_listener_id = 0;
    uint64_t m_next_timer_id = 0;
    uint64_t m_next_seq = 0;
    uint64_t m_next_fetch_id = 0;

    std::weak_ptr<DomNode>                                   m_active_element;
    std::unordered_map<uint64_t, std::vector<ListenerEntry>> m_listeners;
    std::deque<TaskEntry>                                    m_tasks;
    std::vector<TimerEntry>                                  m_timers;
    std::vector<RafEntry>                                    m_rafs;
    std::unordered_map<uint64_t, PendingFetch>               m_fetches;
    std::unordered_map<uint64_t, JSValue>                    m_node_wrappers;
    std::unordered_map<std::string, JSValue>                 m_tag_protos;
    std::unordered_map<std::string, std::string>             m_mem_cookies;
};

JSClassID QuickJsEngine::s_node_class_id = 0;

} // namespace

std::unique_ptr<JsEngine> create_quickjs_engine() {
    return std::make_unique<QuickJsEngine>();
}

} // namespace ft
