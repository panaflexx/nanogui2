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
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace ft {

namespace {

using Clock = std::chrono::steady_clock;

struct NodeBox {
    DomNode::Ptr node;
};

struct ListenerEntry {
    uint64_t    id = 0;
    std::string type;
    JSValue     func = JS_UNDEFINED;
};

struct TimerEntry {
    uint64_t          id = 0;
    JSValue           func = JS_UNDEFINED;
    Clock::time_point fire_at;
    int               interval_ms = 0; // 0 = one-shot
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
        arm_deadline(2000);
        int flags = as_module ? JS_EVAL_TYPE_MODULE : JS_EVAL_TYPE_GLOBAL;
        JSValue val = JS_Eval(m_ctx, code.c_str(), code.size(), filename.c_str(), flags);
        clear_deadline();

        if (JS_IsException(val)) {
            res.ok = false;
            res.error = format_exception();
            emit_console(ConsoleLevel::Error, res.error);
            JS_FreeValue(m_ctx, val);
            return res;
        }
        res.ok = true;
        if (!JS_IsUndefined(val)) {
            const char *s = JS_ToCString(m_ctx, val);
            if (s) { res.value = s; JS_FreeCString(m_ctx, s); }
        }
        JS_FreeValue(m_ctx, val);
        pump_microtasks();
        return res;
    }

    bool dispatch_event(DomNode *target, const std::string &type) override {
        if (!m_ctx || !m_doc || !target) return false;

        // Build bubble path: target -> parent -> ... -> root
        std::vector<DomNode::Ptr> path;
        for (DomNode *cur = target; cur; cur = cur->parent) {
            try { path.push_back(cur->shared_from_this()); }
            catch (...) { break; }
        }

        JSValue ev = create_event_object(type, target);
        JSValue path_arr = JS_NewArray(m_ctx);
        uint32_t pi = 0;
        for (const auto &node : path)
            JS_SetPropertyUint32(m_ctx, path_arr, pi++, wrap_node(node));
        JS_SetPropertyUint32(m_ctx, path_arr, pi++, get_global_prop("document"));
        JS_SetPropertyUint32(m_ctx, path_arr, pi++, JS_GetGlobalObject(m_ctx));
        JS_SetPropertyStr(m_ctx, ev, "_composedPath", path_arr);
        bool stopped = false;

#ifdef FT_DEBUG_EVENTS
        {
            fprintf(stderr, "[event] %s target=%s#%s uid=%llu path=", type.c_str(),
                    target->tag.c_str(), target->id().c_str(),
                    (unsigned long long)target->uid);
            for (const auto &node : path) {
                auto listeners = m_listeners.find(node->uid);
                size_t count = 0;
                if (listeners != m_listeners.end())
                    for (const auto &entry : listeners->second)
                        if (entry.type == type) ++count;
                fprintf(stderr, "%s(%llu:%zu)>", node->tag.c_str(),
                        (unsigned long long)node->uid, count);
            }
            auto doc_listeners = m_listeners.find(kDocTargetId);
            fprintf(stderr, "document:%zu\n", doc_listeners == m_listeners.end() ? 0 : doc_listeners->second.size());
        }
#endif

        // Walk DOM path (target -> ancestors)
        for (const auto &node : path) {
            if (stopped) break;
            set_event_current_target(ev, wrap_node(node));

            // 1. Inline HTML attribute handler: onclick="..." / onsubmit="..."
            std::string attr_name = "on" + type;
            std::string inline_code = node->get_attr(attr_name);
            if (!inline_code.empty()) {
                JSValue this_val = wrap_node(node);
                std::string wrapped = "(function(event){" + inline_code + "})";
                arm_deadline(2000);
                JSValue fn = JS_Eval(m_ctx, wrapped.c_str(), wrapped.size(), "<inline-handler>", JS_EVAL_TYPE_GLOBAL);
                if (!JS_IsException(fn)) {
                    JSValue argv[1] = { ev };
                    JSValue ret = JS_Call(m_ctx, fn, this_val, 1, argv);
                    if (JS_IsException(ret)) {
                        emit_console(ConsoleLevel::Error, format_exception());
                    } else if (JS_IsBool(ret) && !JS_ToBool(m_ctx, ret)) {
                        // `return false;` in inline handler prevents default
                        JS_SetPropertyStr(m_ctx, ev, "defaultPrevented", JS_NewBool(m_ctx, true));
                    }
                    JS_FreeValue(m_ctx, ret);
                } else {
                    emit_console(ConsoleLevel::Error, format_exception());
                }
                clear_deadline();
                JS_FreeValue(m_ctx, fn);
                JS_FreeValue(m_ctx, this_val);
            }

            // 2. Registered addEventListener callbacks on this node
            invoke_listeners(node->uid, type, wrap_node(node), ev, stopped);
        }

        // 3. Document listeners (uid == 0 reserved for document, uid == ~0ULL for window)
        if (!stopped) {
            JSValue doc_obj = get_global_prop("document");
            set_event_current_target(ev, JS_DupValue(m_ctx, doc_obj));
            invoke_listeners(kDocTargetId, type, doc_obj, ev, stopped);
        }
        if (!stopped) {
            JSValue win_obj = JS_GetGlobalObject(m_ctx);
            set_event_current_target(ev, JS_DupValue(m_ctx, win_obj));
            invoke_listeners(kWinTargetId, type, win_obj, ev, stopped);
        }

        JSValue dp = JS_GetPropertyStr(m_ctx, ev, "defaultPrevented");
        bool prevented = JS_ToBool(m_ctx, dp) > 0;
        JS_FreeValue(m_ctx, dp);
        JS_FreeValue(m_ctx, ev);

        pump_microtasks();
        return prevented;
    }

    bool dispatch_key_event(DomNode *target, const std::string &type,
                            const std::string &key, bool shift,
                            bool ctrl, bool meta, bool alt) override {
        if (!m_ctx || !m_doc || !target) return false;

        std::vector<DomNode::Ptr> path;
        for (DomNode *cur = target; cur; cur = cur->parent) {
            try { path.push_back(cur->shared_from_this()); }
            catch (...) { break; }
        }

        JSValue ev = create_event_object(type, target);
        JS_SetPropertyStr(m_ctx, ev, "key", JS_NewString(m_ctx, key.c_str()));
        JS_SetPropertyStr(m_ctx, ev, "code", JS_NewString(m_ctx, key == "Enter" ? "Enter" : key.c_str()));
        int kc = (key == "Enter") ? 13 : (key == "Escape") ? 27 : (key == "Backspace") ? 8 : (key.size() == 1 ? (unsigned char)key[0] : 0);
        JS_SetPropertyStr(m_ctx, ev, "keyCode", JS_NewInt32(m_ctx, kc));
        JS_SetPropertyStr(m_ctx, ev, "which", JS_NewInt32(m_ctx, kc));
        JS_SetPropertyStr(m_ctx, ev, "shiftKey", JS_NewBool(m_ctx, shift));
        JS_SetPropertyStr(m_ctx, ev, "ctrlKey", JS_NewBool(m_ctx, ctrl));
        JS_SetPropertyStr(m_ctx, ev, "metaKey", JS_NewBool(m_ctx, meta));
        JS_SetPropertyStr(m_ctx, ev, "altKey", JS_NewBool(m_ctx, alt));
        JS_SetPropertyStr(m_ctx, ev, "repeat", JS_NewBool(m_ctx, false));
        JS_SetPropertyStr(m_ctx, ev, "isComposing", JS_NewBool(m_ctx, false));

        JSValue path_arr = JS_NewArray(m_ctx);
        uint32_t pi = 0;
        for (const auto &node : path)
            JS_SetPropertyUint32(m_ctx, path_arr, pi++, wrap_node(node));
        JS_SetPropertyUint32(m_ctx, path_arr, pi++, get_global_prop("document"));
        JS_SetPropertyUint32(m_ctx, path_arr, pi++, JS_GetGlobalObject(m_ctx));
        JS_SetPropertyStr(m_ctx, ev, "_composedPath", path_arr);

        bool stopped = false;
        for (const auto &node : path) {
            if (stopped) break;
            set_event_current_target(ev, wrap_node(node));
            invoke_listeners(node->uid, type, wrap_node(node), ev, stopped);
        }
        if (!stopped) {
            JSValue doc_obj = get_global_prop("document");
            set_event_current_target(ev, JS_DupValue(m_ctx, doc_obj));
            invoke_listeners(kDocTargetId, type, doc_obj, ev, stopped);
        }
        if (!stopped) {
            JSValue win_obj = JS_GetGlobalObject(m_ctx);
            set_event_current_target(ev, JS_DupValue(m_ctx, win_obj));
            invoke_listeners(kWinTargetId, type, win_obj, ev, stopped);
        }

        JSValue dp = JS_GetPropertyStr(m_ctx, ev, "defaultPrevented");
        bool prevented = JS_ToBool(m_ctx, dp) > 0;
        JS_FreeValue(m_ctx, dp);
        JS_FreeValue(m_ctx, ev);

        pump_microtasks();
        return prevented;
    }

    void sync_contenteditable(DomNode *target, const std::string &text) override {
        if (!m_ctx || !m_doc || !target) return;
        JSValue el = wrap_raw(target);
        if (JS_IsNull(el) || JS_IsUndefined(el)) return;
        JSValue txt = JS_NewStringLen(m_ctx, text.data(), text.size());
        static const char kSyncCE[] = R"JS(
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
        )JS";
        arm_deadline(1500);
        JSValue fn = JS_Eval(m_ctx, kSyncCE, std::strlen(kSyncCE), "<sync-ce>", JS_EVAL_TYPE_GLOBAL);
        if (!JS_IsException(fn)) {
            JSValue args[2] = { el, txt };
            JSValue ret = JS_Call(m_ctx, fn, JS_UNDEFINED, 2, args);
            if (JS_IsException(ret)) emit_console(ConsoleLevel::Error, format_exception());
            JS_FreeValue(m_ctx, ret);
        }
        clear_deadline();
        JS_FreeValue(m_ctx, fn);
        JS_FreeValue(m_ctx, txt);
        JS_FreeValue(m_ctx, el);
        target->form_value = text;
        target->form_value_dirty = true;
        pump_microtasks();
    }

    void dispatch_lifecycle(const std::string &type) override {
        if (!m_ctx || !m_doc) return;
        JSValue ev = create_event_object(type, m_doc->root().get());
        bool stopped = false;
        JSValue doc_obj = get_global_prop("document");
        invoke_listeners(kDocTargetId, type, doc_obj, ev, stopped);
        if (!stopped) {
            JSValue win_obj = JS_GetGlobalObject(m_ctx);
            invoke_listeners(kWinTargetId, type, win_obj, ev, stopped);
        }
        JS_FreeValue(m_ctx, ev);
        pump_microtasks();
    }

    void pump_microtasks() override {
        if (!m_rt || !m_ctx) return;
        arm_deadline(1500);
        auto drain_jobs = [this]() {
            JSContext *jctx = nullptr;
            int safety = 0;
            while (safety++ < 512) {
                int rc = JS_ExecutePendingJob(m_rt, &jctx);
                if (rc <= 0) {
                    if (rc < 0)
                        emit_console(ConsoleLevel::Error, format_exception(jctx));
                    break;
                }
            }
        };
        drain_jobs();
        static const char kDrainMicrotasks[] =
            "if (globalThis.__ftDrainMicrotasks) globalThis.__ftDrainMicrotasks()";
        JSValue drained = JS_Eval(m_ctx, kDrainMicrotasks, std::strlen(kDrainMicrotasks),
                                  "<microtask-checkpoint>", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(drained))
            emit_console(ConsoleLevel::Error, format_exception());
        JS_FreeValue(m_ctx, drained);
        drain_jobs();
        static const char kFlushTransactions[] =
            "if (globalThis.__ftFlushTransactions) globalThis.__ftFlushTransactions()";
        JSValue flushed = JS_Eval(m_ctx, kFlushTransactions, std::strlen(kFlushTransactions),
                                  "<transaction-checkpoint>", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(flushed))
            emit_console(ConsoleLevel::Error, format_exception());
        JS_FreeValue(m_ctx, flushed);
        drain_jobs();
        clear_deadline();
    }

    bool tick_timers() override {
        if (!m_ctx || m_timers.empty()) return false;
        auto now = Clock::now();
        bool any = false;

        // Snapshot due timer IDs so callbacks can freely add/clear timers
        std::vector<uint64_t> due;
        for (const auto &t : m_timers) {
            if (!t.cancelled && t.fire_at <= now)
                due.push_back(t.id);
        }
        for (uint64_t id : due) {
            auto it = std::find_if(m_timers.begin(), m_timers.end(),
                                   [id](const TimerEntry &t) { return t.id == id; });
            if (it == m_timers.end() || it->cancelled) continue;
            JSValue fn = JS_DupValue(m_ctx, it->func);
            bool repeat = (it->interval_ms > 0);
            if (repeat) {
                it->fire_at = now + std::chrono::milliseconds(it->interval_ms);
            } else {
                it->cancelled = true;
            }

            any = true;
            static const char kResetZone[] =
                "if (globalThis.__ftResetPromiseZone) globalThis.__ftResetPromiseZone()";
            JSValue reset = JS_Eval(m_ctx, kResetZone, std::strlen(kResetZone),
                                    "<timer-task-boundary>", JS_EVAL_TYPE_GLOBAL);
            if (JS_IsException(reset))
                emit_console(ConsoleLevel::Error, format_exception());
            JS_FreeValue(m_ctx, reset);
            arm_deadline(1500);
            JSValue ret = JS_Call(m_ctx, fn, JS_UNDEFINED, 0, nullptr);
            clear_deadline();
            if (JS_IsException(ret))
                emit_console(ConsoleLevel::Error, format_exception());
            JS_FreeValue(m_ctx, ret);
            JS_FreeValue(m_ctx, fn);
            pump_microtasks();
        }

        // Garbage-collect cancelled timers
        for (auto it = m_timers.begin(); it != m_timers.end(); ) {
            if (it->cancelled) {
                JS_FreeValue(m_ctx, it->func);
                it = m_timers.erase(it);
            } else {
                ++it;
            }
        }
        return any;
    }

    int next_timer_ms() const override {
        if (m_timers.empty()) return -1;
        auto now = Clock::now();
        int best = -1;
        for (const auto &t : m_timers) {
            if (t.cancelled) continue;
            auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(t.fire_at - now).count();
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
        PendingFetch &pf = it->second;
        pf.headers_sent = true;

        JSValue meta = JS_NewObject(m_ctx);
        JS_SetPropertyStr(m_ctx, meta, "status", JS_NewInt32(m_ctx, status > 0 ? status : 200));
        JS_SetPropertyStr(m_ctx, meta, "statusText", JS_NewString(m_ctx, status == 200 ? "OK" : ""));
        JS_SetPropertyStr(m_ctx, meta, "url", JS_NewString(m_ctx, final_url.c_str()));
        JSValue hdrs = JS_NewArray(m_ctx);
        for (uint32_t i = 0; i < (uint32_t)headers.size(); ++i) {
            JSValue pair = JS_NewArray(m_ctx);
            JS_SetPropertyUint32(m_ctx, pair, 0, JS_NewString(m_ctx, headers[i].first.c_str()));
            JS_SetPropertyUint32(m_ctx, pair, 1, JS_NewString(m_ctx, headers[i].second.c_str()));
            JS_SetPropertyUint32(m_ctx, hdrs, i, pair);
        }
        JS_SetPropertyStr(m_ctx, meta, "headers", hdrs);

        static const char kMakeStreamResp[] = R"JS(
            (function(m){
                let ctrl;
                const stream = new ReadableStream({ start(c) { ctrl = c; } });
                const res = new Response(stream, { status: m.status, statusText: m.statusText, headers: m.headers, url: m.url });
                return {
                    res,
                    push(u8) { if (ctrl && u8 && u8.byteLength > 0) ctrl.enqueue(u8); },
                    end(ok, err) {
                        if (!ctrl) return;
                        if (ok) ctrl.close();
                        else ctrl.error(new DOMException(err || 'Stream aborted', err === 'AbortError' ? 'AbortError' : 'NetworkError'));
                    }
                };
            })
        )JS";
        JSValue fn = JS_Eval(m_ctx, kMakeStreamResp, std::strlen(kMakeStreamResp), "<fetch-stream>", JS_EVAL_TYPE_GLOBAL);
        JSValue bundle = JS_Call(m_ctx, fn, JS_UNDEFINED, 1, &meta);
        JS_FreeValue(m_ctx, fn);
        JS_FreeValue(m_ctx, meta);

        if (!JS_IsException(bundle)) {
            JSValue res_obj = JS_GetPropertyStr(m_ctx, bundle, "res");
            pf.push_fn = JS_GetPropertyStr(m_ctx, bundle, "push");
            pf.end_fn  = JS_GetPropertyStr(m_ctx, bundle, "end");
            JSValue ret = JS_Call(m_ctx, pf.resolve, JS_UNDEFINED, 1, &res_obj);
            JS_FreeValue(m_ctx, ret);
            JS_FreeValue(m_ctx, res_obj);
        } else {
            emit_console(ConsoleLevel::Error, format_exception());
        }
        JS_FreeValue(m_ctx, bundle);
        pump_microtasks();
    }

    void deliver_fetch_chunk(uint64_t fetch_id, const char *data, size_t len) override {
        if (!m_ctx || !data || len == 0) return;
        auto it = m_fetches.find(fetch_id);
        if (it == m_fetches.end() || JS_IsUndefined(it->second.push_fn)) return;
        JSValue u8 = JS_NewUint8ArrayCopy(m_ctx, reinterpret_cast<const uint8_t *>(data), len);
        if (!JS_IsException(u8)) {
            arm_deadline(2000);
            JSValue ret = JS_Call(m_ctx, it->second.push_fn, JS_UNDEFINED, 1, &u8);
            clear_deadline();
            if (JS_IsException(ret)) emit_console(ConsoleLevel::Error, format_exception());
            JS_FreeValue(m_ctx, ret);
        }
        JS_FreeValue(m_ctx, u8);
        pump_microtasks();
    }

    void deliver_fetch_end(uint64_t fetch_id, bool ok, const std::string &error) override {
        if (!m_ctx) return;
        auto it = m_fetches.find(fetch_id);
        if (it == m_fetches.end()) return;
        PendingFetch pf = it->second;
        m_fetches.erase(it);

        if (!pf.headers_sent) {
            JSValue err_arg = JS_NewString(m_ctx, error.empty() ? "Network error" : error.c_str());
            static const char kMakeErr[] = "(function(m){ return m === 'AbortError' ? new DOMException('Aborted', 'AbortError') : new TypeError('Failed to fetch: ' + m); })";
            JSValue mk = JS_Eval(m_ctx, kMakeErr, std::strlen(kMakeErr), "<fetch-err>", JS_EVAL_TYPE_GLOBAL);
            JSValue err_obj = JS_Call(m_ctx, mk, JS_UNDEFINED, 1, &err_arg);
            JS_FreeValue(m_ctx, mk);
            JS_FreeValue(m_ctx, err_arg);
            JSValue ret = JS_Call(m_ctx, pf.reject, JS_UNDEFINED, 1, &err_obj);
            JS_FreeValue(m_ctx, ret);
            JS_FreeValue(m_ctx, err_obj);
        } else if (!JS_IsUndefined(pf.end_fn)) {
            JSValue args[2] = { JS_NewBool(m_ctx, ok), JS_NewString(m_ctx, error.c_str()) };
            arm_deadline(2000);
            JSValue ret = JS_Call(m_ctx, pf.end_fn, JS_UNDEFINED, 2, args);
            clear_deadline();
            if (JS_IsException(ret)) emit_console(ConsoleLevel::Error, format_exception());
            JS_FreeValue(m_ctx, ret);
            JS_FreeValue(m_ctx, args[0]);
            JS_FreeValue(m_ctx, args[1]);
        }

        JS_FreeValue(m_ctx, pf.resolve);
        JS_FreeValue(m_ctx, pf.reject);
        JS_FreeValue(m_ctx, pf.push_fn);
        JS_FreeValue(m_ctx, pf.end_fn);
        pump_microtasks();
    }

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

            for (auto &t : m_timers)
                JS_FreeValue(m_ctx, t.func);
            m_timers.clear();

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

            if (!JS_IsUndefined(m_style_proxy_fn)) {
                JS_FreeValue(m_ctx, m_style_proxy_fn);
                m_style_proxy_fn = JS_UNDEFINED;
            }
            JS_FreeContext(m_ctx);
            m_ctx = nullptr;
        }
        if (m_rt) {
            JS_FreeRuntime(m_rt);
            m_rt = nullptr;
        }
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
    // Event helpers
    // -----------------------------------------------------------------------
    static JSValue js_ev_prevent_default(JSContext *ctx, JSValueConst this_val, int, JSValueConst *) {
        JS_SetPropertyStr(ctx, this_val, "defaultPrevented", JS_NewBool(ctx, true));
        return JS_UNDEFINED;
    }
    static JSValue js_ev_stop_prop(JSContext *ctx, JSValueConst this_val, int, JSValueConst *) {
        JS_SetPropertyStr(ctx, this_val, "_stopped", JS_NewBool(ctx, true));
        return JS_UNDEFINED;
    }

    static JSValue js_ev_composed_path(JSContext *ctx, JSValueConst this_val, int, JSValueConst *) {
        JSValue cp = JS_GetPropertyStr(ctx, this_val, "_composedPath");
        if (JS_IsArray(cp)) return cp;
        JS_FreeValue(ctx, cp);
        return JS_NewArray(ctx);
    }

    JSValue create_event_object(const std::string &type, DomNode *target) {
        JSValue ev = JS_NewObject(m_ctx);
        JS_SetPropertyStr(m_ctx, ev, "type", JS_NewString(m_ctx, type.c_str()));
        JS_SetPropertyStr(m_ctx, ev, "target", wrap_raw(target));
        JS_SetPropertyStr(m_ctx, ev, "currentTarget", JS_NULL);
        JS_SetPropertyStr(m_ctx, ev, "bubbles", JS_NewBool(m_ctx, true));
        JS_SetPropertyStr(m_ctx, ev, "cancelable", JS_NewBool(m_ctx, true));
        JS_SetPropertyStr(m_ctx, ev, "defaultPrevented", JS_NewBool(m_ctx, false));
        JS_SetPropertyStr(m_ctx, ev, "button", JS_NewInt32(m_ctx, 0));
        JS_SetPropertyStr(m_ctx, ev, "buttons", JS_NewInt32(m_ctx, 0));
        JS_SetPropertyStr(m_ctx, ev, "metaKey", JS_NewBool(m_ctx, false));
        JS_SetPropertyStr(m_ctx, ev, "ctrlKey", JS_NewBool(m_ctx, false));
        JS_SetPropertyStr(m_ctx, ev, "shiftKey", JS_NewBool(m_ctx, false));
        JS_SetPropertyStr(m_ctx, ev, "altKey", JS_NewBool(m_ctx, false));
        JS_SetPropertyStr(m_ctx, ev, "isTrusted", JS_NewBool(m_ctx, true));
        JS_SetPropertyStr(m_ctx, ev, "_stopped", JS_NewBool(m_ctx, false));
        JS_SetPropertyStr(m_ctx, ev, "preventDefault",
                          JS_NewCFunction(m_ctx, js_ev_prevent_default, "preventDefault", 0));
        JS_SetPropertyStr(m_ctx, ev, "stopPropagation",
                          JS_NewCFunction(m_ctx, js_ev_stop_prop, "stopPropagation", 0));
        JS_SetPropertyStr(m_ctx, ev, "stopImmediatePropagation",
                          JS_NewCFunction(m_ctx, js_ev_stop_prop, "stopImmediatePropagation", 0));
        JS_SetPropertyStr(m_ctx, ev, "composedPath",
                          JS_NewCFunction(m_ctx, js_ev_composed_path, "composedPath", 0));
        return ev;
    }

    void set_event_current_target(JSValue ev, JSValue cur) {
        JS_SetPropertyStr(m_ctx, ev, "currentTarget", cur);
    }

    void invoke_listeners(uint64_t target_id, const std::string &type,
                          JSValue this_val, JSValue ev, bool &stopped) {
        auto it = m_listeners.find(target_id);
        if (it == m_listeners.end()) {
            JS_FreeValue(m_ctx, this_val);
            return;
        }
        // Copy function handles in case callback modifies listeners
        std::vector<JSValue> fns;
        for (const auto &e : it->second) {
            if (e.type == type)
                fns.push_back(JS_DupValue(m_ctx, e.func));
        }
        for (JSValue fn : fns) {
#ifdef FT_DEBUG_EVENTS
            fprintf(stderr, "[event] invoking %s listener for target %llu\n",
                    type.c_str(), (unsigned long long)target_id);
#endif
            arm_deadline(2000);
            JSValue argv[1] = { ev };
            JSValue ret = JS_Call(m_ctx, fn, this_val, 1, argv);
            clear_deadline();
            if (JS_IsException(ret)) {
#ifdef FT_DEBUG_EVENTS
                fprintf(stderr, "[event] listener threw for target %llu\n",
                        (unsigned long long)target_id);
#endif
                emit_console(ConsoleLevel::Error, format_exception());
            }
            JS_FreeValue(m_ctx, ret);
            JS_FreeValue(m_ctx, fn);

            JSValue st = JS_GetPropertyStr(m_ctx, ev, "_stopped");
            if (JS_ToBool(m_ctx, st) > 0) stopped = true;
            JS_FreeValue(m_ctx, st);
            if (stopped) break;
        }
        JS_FreeValue(m_ctx, this_val);
    }

    void add_listener(uint64_t target_id, const std::string &type, JSValueConst fn) {
        if (!JS_IsFunction(m_ctx, fn)) return;
        m_listeners[target_id].push_back(ListenerEntry{
            ++m_next_listener_id, type, JS_DupValue(m_ctx, fn)
        });
    }

    void remove_listener(uint64_t target_id, const std::string &type, JSValueConst fn) {
        auto it = m_listeners.find(target_id);
        if (it == m_listeners.end()) return;
        auto &vec = it->second;
        for (auto vit = vec.begin(); vit != vec.end(); ++vit) {
            if (vit->type == type && JS_IsStrictEqual(m_ctx, vit->func, fn)) {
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
        if (s) { n->set_inner_html(s); JS_FreeCString(ctx, s); }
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
        if (s) { n->set_current_value(s); JS_FreeCString(ctx, s); }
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
    static JSValue el_get_attributes(JSContext *ctx, JSValueConst this_val) {
        auto n = unwrap_node(ctx, this_val);
        JSValue arr = JS_NewArray(ctx);
        if (!n) return arr;
        for (uint32_t i = 0; i < (uint32_t)n->attrs.size(); ++i) {
            JSValue attr = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, attr, "name", JS_NewString(ctx, n->attrs[i].first.c_str()));
            JS_SetPropertyStr(ctx, attr, "value", JS_NewString(ctx, n->attrs[i].second.c_str()));
            JS_SetPropertyUint32(ctx, arr, i, attr);
        }
        return arr;
    }
    static JSValue el_get_dataset(JSContext *ctx, JSValueConst this_val) {
        const char *code = R"JS(
            (function(el){
                function toAttr(p){ return 'data-' + String(p).replace(/[A-Z]/g, m => '-' + m.toLowerCase()); }
                return new Proxy({}, {
                    get: function(_, p){ if (typeof p !== 'string') return undefined; const v = el.getAttribute(toAttr(p)); return v === null ? undefined : v; },
                    set: function(_, p, v){ if (typeof p === 'string') el.setAttribute(toAttr(p), String(v)); return true; },
                    deleteProperty: function(_, p){ if (typeof p === 'string') el.removeAttribute(toAttr(p)); return true; },
                    has: function(_, p){ return typeof p === 'string' && el.hasAttribute(toAttr(p)); }
                });
            })
        )JS";
        JSValue fn = JS_Eval(ctx, code, std::strlen(code), "<dataset>", JS_EVAL_TYPE_GLOBAL);
        JSValue arg = JS_DupValue(ctx, this_val);
        JSValue ret = JS_Call(ctx, fn, JS_UNDEFINED, 1, &arg);
        JS_FreeValue(ctx, arg);
        JS_FreeValue(ctx, fn);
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
        if (!n || n->tag != "template") return JS_UNDEFINED;
        return from_ctx(ctx)->wrap_node(n->get_template_content());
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
        const char *code = R"JS(
            (function(el){
                return {
                    add: function(){ for (var i=0;i<arguments.length;i++) el._clAdd(String(arguments[i])); },
                    remove: function(){ for (var i=0;i<arguments.length;i++) el._clRemove(String(arguments[i])); },
                    toggle: function(c, force){
                        if (arguments.length >= 2) {
                            if (force) { el._clAdd(String(c)); return true; }
                            el._clRemove(String(c)); return false;
                        }
                        return el._clToggle(String(c));
                    },
                    contains: function(c){ return el._clContains(String(c)); }
                };
            })
        )JS";
        JSValue fn = JS_Eval(ctx, code, std::strlen(code), "<classList>", JS_EVAL_TYPE_GLOBAL);
        JSValue arg = JS_DupValue(ctx, this_val);
        JSValue ret = JS_Call(ctx, fn, JS_UNDEFINED, 1, &arg);
        JS_FreeValue(ctx, arg);
        JS_FreeValue(ctx, fn);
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
    static JSValue el_appendChild(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto p = unwrap_node(ctx, this_val);
        if (!p || argc < 1) return JS_NULL;
        auto c = unwrap_node(ctx, argv[0]);
        if (!c) return JS_NULL;
        p->append_child(c);
        // Resolve dynamically inserted <link rel="stylesheet"> preloaders cleanly
        if (c->is_element() && c->tag == "link") {
            auto *self = from_ctx(ctx);
            static const char kLinkLoad[] = "(function(el){ el.dispatchEvent(new Event('load')); })";
            static const char kBind[]     = "(function(f,a){ return function(){ f(a); }; })";
            JSValue cb_fn = JS_Eval(ctx, kLinkLoad, std::strlen(kLinkLoad), "<link-load>", JS_EVAL_TYPE_GLOBAL);
            if (!JS_IsException(cb_fn)) {
                JSValue bound_fn = JS_Eval(ctx, kBind, std::strlen(kBind), "<bind>", JS_EVAL_TYPE_GLOBAL);
                JSValue args[2] = { cb_fn, argv[0] };
                JSValue thunk = JS_Call(ctx, bound_fn, JS_UNDEFINED, 2, args);
                JS_FreeValue(ctx, bound_fn);
                JS_FreeValue(ctx, cb_fn);
                if (!JS_IsException(thunk)) {
                    uint64_t id = ++self->m_next_timer_id;
                    self->m_timers.push_back(TimerEntry{ id, thunk, Clock::now(), 0, false });
                    if (self->m_cb.on_timer_armed) self->m_cb.on_timer_armed();
                } else {
                    JS_FreeValue(ctx, thunk);
                }
            } else {
                JS_FreeValue(ctx, cb_fn);
            }
        }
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
        DomNode *hit = n->query_selector(s);
        JS_FreeCString(ctx, s);
        return from_ctx(ctx)->wrap_raw(hit);
    }
    static JSValue el_querySelectorAll(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1) return JS_NewArray(ctx);
        const char *s = JS_ToCString(ctx, argv[0]);
        if (!s) return JS_NewArray(ctx);
        auto hits = n->query_selector_all(s);
        JS_FreeCString(ctx, s);
        return from_ctx(ctx)->wrap_node_list(hits);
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
            from_ctx(ctx)->add_listener(n->uid, t, argv[1]);
            JS_FreeCString(ctx, t);
        }
        return JS_UNDEFINED;
    }
    static JSValue el_removeEventListener(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 2) return JS_UNDEFINED;
        const char *t = JS_ToCString(ctx, argv[0]);
        if (t) {
            from_ctx(ctx)->remove_listener(n->uid, t, argv[1]);
            JS_FreeCString(ctx, t);
        }
        return JS_UNDEFINED;
    }
    static JSValue dispatch_custom_event(JSContext *ctx, uint64_t target_id, JSValueConst target_obj, JSValueConst ev) {
        auto *self = from_ctx(ctx);
        JSValue tv = JS_GetPropertyStr(ctx, ev, "type");
        const char *ts = JS_ToCString(ctx, tv);
        std::string type = ts ? ts : "";
        if (ts) JS_FreeCString(ctx, ts);
        JS_FreeValue(ctx, tv);
        if (type.empty()) return JS_NewBool(ctx, true);

        JS_SetPropertyStr(ctx, ev, "target", JS_DupValue(ctx, target_obj));
        JS_SetPropertyStr(ctx, ev, "currentTarget", JS_DupValue(ctx, target_obj));
        bool stopped = false;
        self->invoke_listeners(target_id, type, JS_DupValue(ctx, target_obj), ev, stopped);

        JSValue dp = JS_GetPropertyStr(ctx, ev, "defaultPrevented");
        bool prevented = JS_ToBool(ctx, dp) > 0;
        JS_FreeValue(ctx, dp);
        return JS_NewBool(ctx, !prevented);
    }
    static JSValue el_dispatchEvent(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        auto n = unwrap_node(ctx, this_val);
        if (!n || argc < 1 || !JS_IsObject(argv[0])) return JS_NewBool(ctx, true);
        return dispatch_custom_event(ctx, n->uid, this_val, argv[0]);
    }
    static JSValue doc_dispatchEvent(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        if (argc < 1 || !JS_IsObject(argv[0])) return JS_NewBool(ctx, true);
        return dispatch_custom_event(ctx, kDocTargetId, this_val, argv[0]);
    }
    static JSValue win_dispatchEvent(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
        if (argc < 1 || !JS_IsObject(argv[0])) return JS_NewBool(ctx, true);
        return dispatch_custom_event(ctx, kWinTargetId, this_val, argv[0]);
    }
    static JSValue el_click(JSContext *ctx, JSValueConst this_val, int, JSValueConst *) {
        auto n = unwrap_node(ctx, this_val);
        if (n) from_ctx(ctx)->dispatch_event(n.get(), "click");
        return JS_UNDEFINED;
    }
    static JSValue el_requestSubmit(JSContext *ctx, JSValueConst this_val, int, JSValueConst *) {
        auto n = unwrap_node(ctx, this_val);
        if (n) from_ctx(ctx)->dispatch_event(n.get(), "submit");
        return JS_UNDEFINED;
    }
    static JSValue el_getBoundingClientRect(JSContext *ctx, JSValueConst, int, JSValueConst *) {
        JSValue r = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, r, "x", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, r, "y", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, r, "top", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, r, "left", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, r, "right", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, r, "bottom", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, r, "width", JS_NewInt32(ctx, 0));
        JS_SetPropertyStr(ctx, r, "height", JS_NewInt32(ctx, 0));
        return r;
    }
    static JSValue el_noop(JSContext *, JSValueConst, int, JSValueConst *) {
        return JS_UNDEFINED;
    }

    void register_classes() {
        if (s_node_class_id == 0)
            JS_NewClassID(m_rt, &s_node_class_id);
        JSClassDef def{};
        def.class_name = "Element";
        def.finalizer = node_finalizer;
        JS_NewClass(m_rt, s_node_class_id, &def);

        JSValue proto = JS_NewObject(m_ctx);
        auto def_gs = [&](const char *name,
                          JSValue (*get)(JSContext *, JSValueConst),
                          JSValue (*set)(JSContext *, JSValueConst, JSValueConst) = nullptr) {
            JSAtom atom = JS_NewAtom(m_ctx, name);
            JSCFunctionType gfn{}, sfn{};
            gfn.getter = get;
            sfn.setter = set;
            JSValue gf = get ? JS_NewCFunction2(m_ctx, gfn.generic, name, 0, JS_CFUNC_getter, 0) : JS_UNDEFINED;
            JSValue sf = set ? JS_NewCFunction2(m_ctx, sfn.generic, name, 1, JS_CFUNC_setter, 0) : JS_UNDEFINED;
            JS_DefinePropertyGetSet(m_ctx, proto, atom, gf, sf, JS_PROP_CONFIGURABLE);
            JS_FreeAtom(m_ctx, atom);
        };

        def_gs("tagName", el_get_tagName);
        def_gs("nodeName", el_get_tagName);
        def_gs("nodeType", el_get_nodeType);
        def_gs("id", el_get_id, el_set_id);
        def_gs("className", el_get_className, el_set_className);
        def_gs("textContent", el_get_textContent, el_set_textContent);
        def_gs("innerText", el_get_textContent, el_set_textContent);
        def_gs("innerHTML", el_get_innerHTML, el_set_innerHTML);
        def_gs("outerHTML", el_get_outerHTML);
        def_gs("value", el_get_value, el_set_value);
        def_gs("checked", el_get_checked, el_set_checked);
        def_gs("href", el_get_href, el_set_href);
        def_gs("src", el_get_src, el_set_src);
        def_gs("srcdoc", el_get_srcdoc, el_set_srcdoc);
        def_gs("rel", el_get_rel, el_set_rel);
        def_gs("type", el_get_type, el_set_type);
        def_gs("name", el_get_name, el_set_name);
        def_gs("target", el_get_target, el_set_target);
        def_gs("disabled", el_get_disabled, el_set_disabled);
        def_gs("attributes", el_get_attributes);
        def_gs("dataset", el_get_dataset);
        def_gs("parentNode", el_get_parentNode);
        def_gs("parentElement", el_get_parentNode);
        def_gs("children", el_get_children);
        def_gs("childNodes", el_get_childNodes);
        def_gs("firstChild", el_get_firstChild);
        def_gs("lastChild", el_get_lastChild);
        def_gs("firstElementChild", el_get_firstElementChild);
        def_gs("nextElementSibling", el_get_nextElementSibling);
        def_gs("previousElementSibling", el_get_prevElementSibling);
        def_gs("nextSibling", el_get_nextSibling);
        def_gs("previousSibling", el_get_prevSibling);
        def_gs("nodeValue", el_get_nodeValue, el_set_nodeValue);
        def_gs("data", el_get_nodeValue, el_set_nodeValue);
        def_gs("content", el_get_content);
        def_gs("ownerDocument", el_get_ownerDocument);
        def_gs("isConnected", el_get_isConnected);
        def_gs("style", el_get_style);
        def_gs("classList", el_get_classList);

        JS_SetPropertyStr(m_ctx, proto, "_getStyle", JS_NewCFunction(m_ctx, el_getStyleProp, "_getStyle", 1));
        JS_SetPropertyStr(m_ctx, proto, "_setStyle", JS_NewCFunction(m_ctx, el_setStyleProp, "_setStyle", 2));
        JS_SetPropertyStr(m_ctx, proto, "_clAdd", JS_NewCFunction(m_ctx, el_clAdd, "_clAdd", 1));
        JS_SetPropertyStr(m_ctx, proto, "_clRemove", JS_NewCFunction(m_ctx, el_clRemove, "_clRemove", 1));
        JS_SetPropertyStr(m_ctx, proto, "_clToggle", JS_NewCFunction(m_ctx, el_clToggle, "_clToggle", 1));
        JS_SetPropertyStr(m_ctx, proto, "_clContains", JS_NewCFunction(m_ctx, el_clContains, "_clContains", 1));

        JS_SetPropertyStr(m_ctx, proto, "getAttribute", JS_NewCFunction(m_ctx, el_getAttribute, "getAttribute", 1));
        JS_SetPropertyStr(m_ctx, proto, "setAttribute", JS_NewCFunction(m_ctx, el_setAttribute, "setAttribute", 2));
        JS_SetPropertyStr(m_ctx, proto, "setAttributeNS", JS_NewCFunction(m_ctx, el_setAttributeNS, "setAttributeNS", 3));
        JS_SetPropertyStr(m_ctx, proto, "removeAttribute", JS_NewCFunction(m_ctx, el_removeAttribute, "removeAttribute", 1));
        JS_SetPropertyStr(m_ctx, proto, "hasAttribute", JS_NewCFunction(m_ctx, el_hasAttribute, "hasAttribute", 1));
        JS_SetPropertyStr(m_ctx, proto, "toggleAttribute", JS_NewCFunction(m_ctx, el_toggleAttribute, "toggleAttribute", 2));
        JS_SetPropertyStr(m_ctx, proto, "appendChild", JS_NewCFunction(m_ctx, el_appendChild, "appendChild", 1));
        JS_SetPropertyStr(m_ctx, proto, "insertBefore", JS_NewCFunction(m_ctx, el_insertBefore, "insertBefore", 2));
        JS_SetPropertyStr(m_ctx, proto, "removeChild", JS_NewCFunction(m_ctx, el_removeChild, "removeChild", 1));
        JS_SetPropertyStr(m_ctx, proto, "replaceChild", JS_NewCFunction(m_ctx, el_replaceChild, "replaceChild", 2));
        JS_SetPropertyStr(m_ctx, proto, "cloneNode", JS_NewCFunction(m_ctx, el_cloneNode, "cloneNode", 1));
        JS_SetPropertyStr(m_ctx, proto, "contains", JS_NewCFunction(m_ctx, el_contains, "contains", 1));
        JS_SetPropertyStr(m_ctx, proto, "before", JS_NewCFunctionMagic(m_ctx, el_insert_adj_nodes, "before", 1, JS_CFUNC_generic_magic, 0));
        JS_SetPropertyStr(m_ctx, proto, "after", JS_NewCFunctionMagic(m_ctx, el_insert_adj_nodes, "after", 1, JS_CFUNC_generic_magic, 1));
        JS_SetPropertyStr(m_ctx, proto, "append", JS_NewCFunctionMagic(m_ctx, el_insert_adj_nodes, "append", 1, JS_CFUNC_generic_magic, 2));
        JS_SetPropertyStr(m_ctx, proto, "prepend", JS_NewCFunctionMagic(m_ctx, el_insert_adj_nodes, "prepend", 1, JS_CFUNC_generic_magic, 3));
        JS_SetPropertyStr(m_ctx, proto, "replaceWith", JS_NewCFunctionMagic(m_ctx, el_insert_adj_nodes, "replaceWith", 1, JS_CFUNC_generic_magic, 4));
        JS_SetPropertyStr(m_ctx, proto, "closest", JS_NewCFunction(m_ctx, el_closest, "closest", 1));
        JS_SetPropertyStr(m_ctx, proto, "matches", JS_NewCFunction(m_ctx, el_matches, "matches", 1));
        JS_SetPropertyStr(m_ctx, proto, "getRootNode", JS_NewCFunction(m_ctx, el_getRootNode, "getRootNode", 0));
        JS_SetPropertyStr(m_ctx, proto, "remove", JS_NewCFunction(m_ctx, el_remove, "remove", 0));
        JS_SetPropertyStr(m_ctx, proto, "querySelector", JS_NewCFunction(m_ctx, el_querySelector, "querySelector", 1));
        JS_SetPropertyStr(m_ctx, proto, "querySelectorAll", JS_NewCFunction(m_ctx, el_querySelectorAll, "querySelectorAll", 1));
        JS_SetPropertyStr(m_ctx, proto, "getElementsByTagName", JS_NewCFunction(m_ctx, el_getElementsByTagName, "getElementsByTagName", 1));
        JS_SetPropertyStr(m_ctx, proto, "getElementsByClassName", JS_NewCFunction(m_ctx, el_getElementsByClassName, "getElementsByClassName", 1));
        JS_SetPropertyStr(m_ctx, proto, "addEventListener", JS_NewCFunction(m_ctx, el_addEventListener, "addEventListener", 2));
        JS_SetPropertyStr(m_ctx, proto, "removeEventListener", JS_NewCFunction(m_ctx, el_removeEventListener, "removeEventListener", 2));
        JS_SetPropertyStr(m_ctx, proto, "dispatchEvent", JS_NewCFunction(m_ctx, el_dispatchEvent, "dispatchEvent", 1));
        JS_SetPropertyStr(m_ctx, proto, "click", JS_NewCFunction(m_ctx, el_click, "click", 0));
        JS_SetPropertyStr(m_ctx, proto, "requestSubmit", JS_NewCFunction(m_ctx, el_requestSubmit, "requestSubmit", 1));
        JS_SetPropertyStr(m_ctx, proto, "submit", JS_NewCFunction(m_ctx, el_requestSubmit, "submit", 0));
        JS_SetPropertyStr(m_ctx, proto, "focus", JS_NewCFunction(m_ctx, el_noop, "focus", 0));
        JS_SetPropertyStr(m_ctx, proto, "blur", JS_NewCFunction(m_ctx, el_noop, "blur", 0));
        JS_SetPropertyStr(m_ctx, proto, "getBoundingClientRect", JS_NewCFunction(m_ctx, el_getBoundingClientRect, "getBoundingClientRect", 0));
        JS_SetPropertyStr(m_ctx, proto, "getClientRects", JS_NewCFunction(m_ctx, [](JSContext *c, JSValueConst, int, JSValueConst *) { return JS_NewArray(c); }, "getClientRects", 0));
        JS_SetPropertyStr(m_ctx, proto, "scrollIntoView", JS_NewCFunction(m_ctx, el_noop, "scrollIntoView", 1));
        JS_SetPropertyStr(m_ctx, proto, "scrollTo", JS_NewCFunction(m_ctx, el_noop, "scrollTo", 2));
        JS_SetPropertyStr(m_ctx, proto, "scrollBy", JS_NewCFunction(m_ctx, el_noop, "scrollBy", 2));
        JS_SetPropertyStr(m_ctx, proto, "setPointerCapture", JS_NewCFunction(m_ctx, el_noop, "setPointerCapture", 1));
        JS_SetPropertyStr(m_ctx, proto, "releasePointerCapture", JS_NewCFunction(m_ctx, el_noop, "releasePointerCapture", 1));
        JS_SetPropertyStr(m_ctx, proto, "clientWidth", JS_NewInt32(m_ctx, 800));
        JS_SetPropertyStr(m_ctx, proto, "clientHeight", JS_NewInt32(m_ctx, 40));
        JS_SetPropertyStr(m_ctx, proto, "offsetWidth", JS_NewInt32(m_ctx, 800));
        JS_SetPropertyStr(m_ctx, proto, "offsetHeight", JS_NewInt32(m_ctx, 40));
        JS_SetPropertyStr(m_ctx, proto, "scrollWidth", JS_NewInt32(m_ctx, 800));
        JS_SetPropertyStr(m_ctx, proto, "scrollHeight", JS_NewInt32(m_ctx, 40));
        JS_SetPropertyStr(m_ctx, proto, "scrollTop", JS_NewInt32(m_ctx, 0));
        JS_SetPropertyStr(m_ctx, proto, "scrollLeft", JS_NewInt32(m_ctx, 0));
        JS_SetPropertyStr(m_ctx, proto, "offsetTop", JS_NewInt32(m_ctx, 0));
        JS_SetPropertyStr(m_ctx, proto, "offsetLeft", JS_NewInt32(m_ctx, 0));
        JS_SetPropertyStr(m_ctx, proto, "offsetParent", JS_NULL);
        JS_SetPropertyStr(m_ctx, proto, "tabIndex", JS_NewInt32(m_ctx, -1));

        JS_SetClassProto(m_ctx, s_node_class_id, proto);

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
#ifdef FT_DEBUG_EVENTS
            if (true) {
#else
            if (JS_IsError(argv[i])) {
#endif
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
        static auto t0 = Clock::now();
        double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
        return JS_NewFloat64(ctx, ms);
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
    static JSValue doc_addEventListener(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        if (argc < 2) return JS_UNDEFINED;
        const char *t = JS_ToCString(ctx, argv[0]);
        if (t) { from_ctx(ctx)->add_listener(kDocTargetId, t, argv[1]); JS_FreeCString(ctx, t); }
        return JS_UNDEFINED;
    }
    static JSValue doc_removeEventListener(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        if (argc < 2) return JS_UNDEFINED;
        const char *t = JS_ToCString(ctx, argv[0]);
        if (t) { from_ctx(ctx)->remove_listener(kDocTargetId, t, argv[1]); JS_FreeCString(ctx, t); }
        return JS_UNDEFINED;
    }
    static JSValue win_addEventListener(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        if (argc < 2) return JS_UNDEFINED;
        const char *t = JS_ToCString(ctx, argv[0]);
        if (t) { from_ctx(ctx)->add_listener(kWinTargetId, t, argv[1]); JS_FreeCString(ctx, t); }
        return JS_UNDEFINED;
    }
    static JSValue win_removeEventListener(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        if (argc < 2) return JS_UNDEFINED;
        const char *t = JS_ToCString(ctx, argv[0]);
        if (t) { from_ctx(ctx)->remove_listener(kWinTargetId, t, argv[1]); JS_FreeCString(ctx, t); }
        return JS_UNDEFINED;
    }

    static JSValue js_set_timer(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv, int is_interval) {
        auto *self = from_ctx(ctx);
        if (argc < 1 || !JS_IsFunction(ctx, argv[0]))
            return JS_NewInt32(ctx, 0);
        int32_t delay = 0;
        if (argc >= 2) JS_ToInt32(ctx, &delay, argv[1]);
        if (delay < 0) delay = 0;
        if (is_interval && delay < 16) delay = 16;
        uint64_t id = ++self->m_next_timer_id;
        self->m_timers.push_back(TimerEntry{
            id,
            JS_DupValue(ctx, argv[0]),
            Clock::now() + std::chrono::milliseconds(delay),
            is_interval ? delay : 0,
            false
        });
        if (self->m_cb.on_timer_armed) self->m_cb.on_timer_armed();
        return JS_NewInt64(ctx, (int64_t)id);
    }

    static JSValue js_clear_timer(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        auto *self = from_ctx(ctx);
        if (argc < 1) return JS_UNDEFINED;
        int64_t id = 0;
        JS_ToInt64(ctx, &id, argv[0]);
        for (auto &t : self->m_timers)
            if ((int64_t)t.id == id) t.cancelled = true;
        return JS_UNDEFINED;
    }

    static JSValue js_raf(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        auto *self = from_ctx(ctx);
        if (argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_NewInt32(ctx, 0);
        uint64_t id = ++self->m_next_timer_id;
        self->m_timers.push_back(TimerEntry{
            id, JS_DupValue(ctx, argv[0]),
            Clock::now() + std::chrono::milliseconds(16), 0, false
        });
        if (self->m_cb.on_timer_armed) self->m_cb.on_timer_armed();
        return JS_NewInt64(ctx, (int64_t)id);
    }

    static JSValue js_abort_fetch_native(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
        auto *self = from_ctx(ctx);
        if (argc < 1) return JS_UNDEFINED;
        int64_t fid = 0;
        JS_ToInt64(ctx, &fid, argv[0]);
        if (fid > 0 && self->m_cb.on_fetch_abort)
            self->m_cb.on_fetch_abort((uint64_t)fid);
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
                    JSValue bt = JS_GetPropertyStr(ctx, b, "_text");
                    if (JS_IsString(bt)) {
                        const char *bs = JS_ToCString(ctx, bt);
                        if (bs) { req.body = bs; JS_FreeCString(ctx, bs); }
                    }
                    JS_FreeValue(ctx, bt);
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

        uint64_t fid = ++self->m_next_fetch_id;
        // Wire AbortSignal if provided on Request or init
        JSValue sig = JS_UNDEFINED;
        if (argc >= 2 && JS_IsObject(argv[1])) sig = JS_GetPropertyStr(ctx, argv[1], "signal");
        if ((JS_IsUndefined(sig) || JS_IsNull(sig)) && !JS_IsUndefined(src_obj))
            sig = JS_GetPropertyStr(ctx, src_obj, "signal");
        if (JS_IsObject(sig)) {
            static const char kWireAbort[] =
                "(function(sig, fid){ if (!sig) return; "
                "if (sig.aborted) { __ft_abort_fetch(fid); return; } "
                "if (typeof sig.addEventListener === 'function') sig.addEventListener('abort', () => __ft_abort_fetch(fid)); })";
            JSValue wfn = JS_Eval(ctx, kWireAbort, std::strlen(kWireAbort), "<wire-abort>", JS_EVAL_TYPE_GLOBAL);
            JSValue args[2] = { sig, JS_NewInt64(ctx, (int64_t)fid) };
            JSValue wr = JS_Call(ctx, wfn, JS_UNDEFINED, 2, args);
            JS_FreeValue(ctx, wr);
            JS_FreeValue(ctx, args[1]);
            JS_FreeValue(ctx, wfn);
        }
        JS_FreeValue(ctx, sig);

        self->m_fetches[fid] = PendingFetch{ resolving[0], resolving[1], JS_UNDEFINED, JS_UNDEFINED, false };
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
        int vh = m_cb.viewport_height ? m_cb.viewport_height() : 800;
        JS_SetPropertyStr(m_ctx, g, "innerWidth", JS_NewInt32(m_ctx, vw));
        JS_SetPropertyStr(m_ctx, g, "innerHeight", JS_NewInt32(m_ctx, vh));
        JS_SetPropertyStr(m_ctx, g, "outerWidth", JS_NewInt32(m_ctx, vw));
        JS_SetPropertyStr(m_ctx, g, "outerHeight", JS_NewInt32(m_ctx, vh));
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
        JS_SetPropertyStr(m_ctx, nav, "platform", JS_NewString(m_ctx, "Linux x86_64"));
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
        JS_SetPropertyStr(m_ctx, doc, "URL", JS_NewString(m_ctx, (m_doc ? m_doc->url : "").c_str()));
        JS_SetPropertyStr(m_ctx, doc, "baseURI", JS_NewString(m_ctx, (m_doc ? m_doc->base_url() : "").c_str()));
        JS_SetPropertyStr(m_ctx, doc, "documentURI", JS_NewString(m_ctx, (m_doc ? m_doc->url : "").c_str()));
        JS_SetPropertyStr(m_ctx, doc, "readyState", JS_NewString(m_ctx, "interactive"));
        JS_SetPropertyStr(m_ctx, doc, "visibilityState", JS_NewString(m_ctx, "visible"));
        JS_SetPropertyStr(m_ctx, doc, "hidden", JS_NewBool(m_ctx, false));
        JS_SetPropertyStr(m_ctx, doc, "nodeType", JS_NewInt32(m_ctx, 9));
        JS_SetPropertyStr(m_ctx, doc, "activeElement", JS_NULL);
        JS_SetPropertyStr(m_ctx, doc, "defaultView", JS_DupValue(m_ctx, g));
        JS_SetPropertyStr(m_ctx, doc, "styleSheets", JS_NewArray(m_ctx));
        JS_SetPropertyStr(m_ctx, doc, "adoptedStyleSheets", JS_NewArray(m_ctx));
        JS_SetPropertyStr(m_ctx, doc, "cookie", JS_NewString(m_ctx, ""));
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

        // Expose Node / Element / HTMLElement constructors sharing the DOM prototype
        // so frameworks (e.g. Svelte 5) can inspect Object.getOwnPropertyDescriptor(Node.prototype, 'firstChild')
        JSValue dom_proto = JS_GetClassProto(m_ctx, s_node_class_id);
        auto expose_dom_ctor = [&](const char *cname) {
            JSValue ctor = JS_NewCFunction2(m_ctx, el_noop, cname, 0, JS_CFUNC_constructor, 0);
            JS_SetPropertyStr(m_ctx, ctor, "prototype", JS_DupValue(m_ctx, dom_proto));
            JS_SetPropertyStr(m_ctx, g, cname, ctor);
        };
        expose_dom_ctor("Node");
        expose_dom_ctor("Element");
        expose_dom_ctor("HTMLElement");
        expose_dom_ctor("SVGElement");
        expose_dom_ctor("Text");
        expose_dom_ctor("Comment");
        expose_dom_ctor("CharacterData");
        expose_dom_ctor("DocumentFragment");
        expose_dom_ctor("EventTarget");
        // Distinct sub-prototypes so `el instanceof HTMLMediaElement` etc. is false
        // for generic elements while still defining the constructors.
        auto expose_sub_ctor = [&](const char *cname) {
            JSValue sub_proto = JS_NewObjectProto(m_ctx, dom_proto);
            JSValue ctor = JS_NewCFunction2(m_ctx, el_noop, cname, 0, JS_CFUNC_constructor, 0);
            JS_SetPropertyStr(m_ctx, ctor, "prototype", sub_proto);
            JS_SetPropertyStr(m_ctx, g, cname, ctor);
        };
        const char *sub_ctors[] = {
            "HTMLMediaElement", "HTMLVideoElement", "HTMLAudioElement",
            "HTMLInputElement", "HTMLTextAreaElement", "HTMLButtonElement",
            "HTMLSelectElement", "HTMLOptionElement", "HTMLAnchorElement",
            "HTMLFormElement", "HTMLImageElement", "HTMLCanvasElement",
            "HTMLScriptElement", "HTMLLinkElement", "HTMLStyleElement",
            "HTMLDivElement", "HTMLSpanElement", "HTMLIFrameElement",
            "HTMLTemplateElement", "HTMLDialogElement", "HTMLDetailsElement",
            "SVGAElement", "SVGSVGElement", "SVGPathElement", "SVGGElement",
            "ShadowRoot", "Document", "Window"
        };
        for (const char *sc : sub_ctors) expose_sub_ctor(sc);
        JS_FreeValue(m_ctx, dom_proto);

        JS_SetPropertyStr(m_ctx, g, "__ft_parse_url", JS_NewCFunction(m_ctx, js_resolve_url_native, "__ft_parse_url", 2));
        JS_SetPropertyStr(m_ctx, g, "__ft_abort_fetch", JS_NewCFunction(m_ctx, js_abort_fetch_native, "__ft_abort_fetch", 1));
        JSValue perf = JS_NewObject(m_ctx);
        JS_SetPropertyStr(m_ctx, perf, "now", JS_NewCFunction(m_ctx, js_perf_now, "now", 0));
        JS_SetPropertyStr(m_ctx, g, "performance", perf);

        JS_FreeValue(m_ctx, g);

        // Web API shims: URL, URLSearchParams, history, Event/CustomEvent, AbortController,
        // TextEncoder/TextDecoder, crypto, observers, Storage, matchMedia
        const char *shims = R"JS(
            const pendingMicrotasks = new Set();
            globalThis.queueMicrotask = function(fn) {
                const task = () => {
                    if (!pendingMicrotasks.delete(task)) return;
                    fn();
                };
                pendingMicrotasks.add(task);
                Promise.resolve().then(task);
            };
            globalThis.__ftDrainMicrotasks = function() {
                while (pendingMicrotasks.size) {
                    const tasks = Array.from(pendingMicrotasks);
                    for (const task of tasks) task();
                }
            };
            globalThis.__ftResetPromiseZone = function() {
                if (!globalThis.Promise || !globalThis.Promise.PSD) return;
                let zone = globalThis.Promise.PSD;
                if (zone.global) return;
                while (zone.parent) zone = zone.parent;
                globalThis.Promise.PSD = zone;
            };
            globalThis.alert = function(m) { console.warn('[alert]', m); };
            globalThis.confirm = function(m) { console.warn('[confirm]', m); return true; };
            globalThis.matchMedia = function(q) {
                return { matches: false, media: String(q||''), addListener: function(){}, removeListener: function(){}, addEventListener: function(){}, removeEventListener: function(){} };
            };
            globalThis.getComputedStyle = function(el) { return el ? el.style : {}; };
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
                    this.type = String(type); this.bubbles = !!init.bubbles;
                    this.cancelable = !!init.cancelable; this.defaultPrevented = false;
                    this.target = null; this.currentTarget = null;
                }
                preventDefault() { this.defaultPrevented = true; }
                stopPropagation() {}
                stopImmediatePropagation() {}
            }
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
            class NumberFormat {
                constructor(locales, options = {}) { this.options = options; }
                format(value) {
                    const n = Number(value);
                    if (!Number.isFinite(n)) return String(n);
                    const min = this.options.minimumFractionDigits ?? 0;
                    const max = this.options.maximumFractionDigits ?? Math.max(min, 3);
                    let out = n.toFixed(max);
                    if (out.includes('.')) {
                        const parts = out.split('.');
                        parts[1] = parts[1].replace(/0+$/, '').padEnd(min, '0');
                        out = parts[1] ? parts.join('.') : parts[0];
                    }
                    return out;
                }
            }
            class DateTimeFormat {
                format(value) { return new Date(value).toLocaleString(); }
            }
            globalThis.Intl = { NumberFormat, DateTimeFormat };
            Element.prototype.animate = function() { return new Animation(); };
            Element.prototype.getAnimations = function() { return []; };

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
                constructor() { this.aborted = false; this.reason = undefined; this._ls = []; }
                addEventListener(t, fn) { if (t === 'abort') this._ls.push(fn); }
                removeEventListener(t, fn) { this._ls = this._ls.filter(f => f !== fn); }
                throwIfAborted() { if (this.aborted) throw this.reason || new Error('Aborted'); }
            }
            class AbortController {
                constructor() { this.signal = new AbortSignal(); }
                abort(reason) {
                    if (this.signal.aborted) return;
                    this.signal.aborted = true; this.signal.reason = reason;
                    for (const fn of this.signal._ls) { try { fn({ type: 'abort' }); } catch {} }
                }
            }
            globalThis.AbortSignal = AbortSignal;
            globalThis.AbortController = AbortController;

            class TextEncoder {
                encode(str = '') {
                    str = String(str);
                    const out = [];
                    for (let i = 0; i < str.length; i++) {
                        let cp = str.codePointAt(i);
                        if (cp > 0xffff) i++;
                        if (cp < 0x80) out.push(cp);
                        else if (cp < 0x800) out.push(0xc0 | (cp >> 6), 0x80 | (cp & 0x3f));
                        else if (cp < 0x10000) out.push(0xe0 | (cp >> 12), 0x80 | ((cp >> 6) & 0x3f), 0x80 | (cp & 0x3f));
                        else out.push(0xf0 | (cp >> 18), 0x80 | ((cp >> 12) & 0x3f), 0x80 | ((cp >> 6) & 0x3f), 0x80 | (cp & 0x3f));
                    }
                    return new Uint8Array(out);
                }
            }
            class TextDecoder {
                constructor() { this._pending = []; }
                decode(buf, opts = {}) {
                    const stream = !!(opts && opts.stream);
                    let bytes;
                    if (!buf) {
                        bytes = this._pending;
                        this._pending = [];
                    } else {
                        const a = buf instanceof Uint8Array ? buf : (ArrayBuffer.isView(buf) ? new Uint8Array(buf.buffer, buf.byteOffset, buf.byteLength) : new Uint8Array(buf));
                        if (this._pending.length) {
                            bytes = new Uint8Array(this._pending.length + a.length);
                            bytes.set(this._pending, 0);
                            bytes.set(a, this._pending.length);
                            this._pending = [];
                        } else {
                            bytes = a;
                        }
                    }
                    let out = '';
                    let i = 0;
                    const n = bytes.length;
                    while (i < n) {
                        const b0 = bytes[i];
                        if (b0 < 0x80) { out += String.fromCharCode(b0); i++; continue; }
                        let need = 0, cp = 0;
                        if ((b0 & 0xe0) === 0xc0) { need = 2; cp = b0 & 0x1f; }
                        else if ((b0 & 0xf0) === 0xe0) { need = 3; cp = b0 & 0x0f; }
                        else if ((b0 & 0xf8) === 0xf0) { need = 4; cp = b0 & 0x07; }
                        else { out += '\ufffd'; i++; continue; }
                        if (i + need > n) {
                            if (stream) {
                                this._pending = Array.from(bytes.slice(i));
                                break;
                            }
                            out += '\ufffd'; break;
                        }
                        let valid = true;
                        for (let k = 1; k < need; k++) {
                            const bk = bytes[i + k];
                            if ((bk & 0xc0) !== 0x80) { valid = false; break; }
                            cp = (cp << 6) | (bk & 0x3f);
                        }
                        if (!valid) { out += '\ufffd'; i++; continue; }
                        if (cp <= 0xffff) out += String.fromCharCode(cp);
                        else { cp -= 0x10000; out += String.fromCharCode(0xd800 | (cp >> 10), 0xdc00 | (cp & 0x3ff)); }
                        i += need;
                    }
                    if (!stream) this._pending = [];
                    return out;
                }
            }
            globalThis.TextEncoder = TextEncoder;
            globalThis.TextDecoder = TextDecoder;

            globalThis.crypto = {
                getRandomValues: function(arr) { for (let i = 0; i < arr.length; i++) arr[i] = Math.floor(Math.random() * 256); return arr; },
                randomUUID: function() { return 'xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx'.replace(/[xy]/g, c => { const r = Math.random()*16|0; return (c==='x'?r:(r&3|8)).toString(16); }); }
            };
            globalThis.ResizeObserver = class { observe(){} unobserve(){} disconnect(){} };
            globalThis.IntersectionObserver = class { observe(){} unobserve(){} disconnect(){} };
            globalThis.MutationObserver = class { observe(){} disconnect(){} takeRecords(){ return []; } };
            globalThis.DOMParser = class {
                parseFromString(str) {
                    const d = document.createElement('div'); d.innerHTML = str;
                    return { body: d, documentElement: d, querySelector: s => d.querySelector(s), querySelectorAll: s => d.querySelectorAll(s) };
                }
            };

            class DOMException extends Error {
                constructor(msg = '', name = 'Error') { super(msg); this.name = name; }
            }
            globalThis.DOMException = DOMException;
            globalThis.CSS = { supports: function() { return false; }, escape: function(s) { return String(s); } };
            globalThis.structuredClone = function(v) {
                if (v === null || typeof v !== 'object') return v;
                if (v instanceof Date) return new Date(v.getTime());
                if (v instanceof Uint8Array) return new Uint8Array(v);
                if (Array.isArray(v)) return v.map(globalThis.structuredClone);
                const out = {};
                for (const k of Object.keys(v)) out[k] = globalThis.structuredClone(v[k]);
                return out;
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
                    this.type = opts.type || '';
                    let s = '';
                    for (const p of parts) {
                        if (typeof p === 'string') s += p;
                        else if (p instanceof Blob) s += p._text;
                        else if (p instanceof Uint8Array) s += new TextDecoder().decode(p);
                        else if (p instanceof ArrayBuffer) s += new TextDecoder().decode(new Uint8Array(p));
                        else s += String(p);
                    }
                    this._text = s;
                    this.size = s.length;
                }
                text() { return Promise.resolve(this._text); }
                arrayBuffer() { return Promise.resolve(new TextEncoder().encode(this._text).buffer); }
                slice(a, b, t) { return new Blob([this._text.slice(a, b)], { type: t || this.type }); }
            }
            class File extends Blob {
                constructor(parts, name, opts = {}) { super(parts, opts); this.name = String(name || ''); this.lastModified = opts.lastModified || Date.now(); }
            }
            globalThis.Blob = Blob;
            globalThis.File = File;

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
                    const ctrl = {
                        enqueue: (c) => {
                            if (this._closed || this._errored) return;
                            if (this._waiters.length) this._waiters.shift()[0]({ value: c, done: false });
                            else this._chunks.push(c);
                        },
                        close: () => {
                            this._closed = true;
                            while (this._waiters.length) this._waiters.shift()[0]({ value: undefined, done: true });
                        },
                        error: (e) => {
                            this._errored = true; this._err = e; this._closed = true;
                            while (this._waiters.length) this._waiters.shift()[1](e);
                        }
                    };
                    if (src && typeof src.start === 'function') src.start(ctrl);
                    this._src = src; this._ctrl = ctrl;
                }
                getReader() {
                    const self = this;
                    return {
                        read() {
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
                        releaseLock() {},
                        cancel() {
                            self._closed = true;
                            while (self._waiters.length) self._waiters.shift()[0]({ value: undefined, done: true });
                            return Promise.resolve();
                        }
                    };
                }
                pipeThrough(t) {
                    const r = this.getReader(), w = t.writable.getWriter();
                    (async () => {
                        for (;;) { const { value, done } = await r.read(); if (done) break; await w.write(value); }
                        await w.close();
                    })();
                    return t.readable;
                }
                cancel() {
                    this._closed = true;
                    while (this._waiters.length) this._waiters.shift()[0]({ value: undefined, done: true });
                    return Promise.resolve();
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

            // Lightweight in-memory IndexedDB shim (supports Dexie.js & basic IDB apps)
            (function(){
                const dbs = new Map();
                function cmpKey(a, b) {
                    if (a === b) return 0;
                    if (Array.isArray(a) && Array.isArray(b)) {
                        for (let i = 0; i < Math.min(a.length, b.length); i++) { const c = cmpKey(a[i], b[i]); if (c) return c; }
                        return a.length - b.length;
                    }
                    return a < b ? -1 : 1;
                }
                function getPath(obj, path) {
                    if (!path) return undefined;
                    if (Array.isArray(path)) return path.map(p => getPath(obj, p));
                    let cur = obj;
                    for (const p of String(path).split('.')) { if (cur == null) return undefined; cur = cur[p]; }
                    return cur;
                }
                function setPath(obj, path, val) {
                    const parts = String(path).split('.'); let cur = obj;
                    for (let i = 0; i < parts.length - 1; i++) { if (cur[parts[i]] == null) cur[parts[i]] = {}; cur = cur[parts[i]]; }
                    cur[parts[parts.length - 1]] = val;
                }
                function makeList(arr) {
                    const a = Array.from(arr);
                    a.contains = x => a.includes(x);
                    a.item = i => a[i] || null;
                    return a;
                }
                class IDBKeyRange {
                    constructor(l, u, lo, uo) { this.lower = l; this.upper = u; this.lowerOpen = !!lo; this.upperOpen = !!uo; }
                    includes(k) {
                        if (this.lower !== undefined) { const c = cmpKey(k, this.lower); if (c < 0 || (c === 0 && this.lowerOpen)) return false; }
                        if (this.upper !== undefined) { const c = cmpKey(k, this.upper); if (c > 0 || (c === 0 && this.upperOpen)) return false; }
                        return true;
                    }
                    static only(v) { return new IDBKeyRange(v, v, false, false); }
                    static lowerBound(l, lo) { return new IDBKeyRange(l, undefined, lo, false); }
                    static upperBound(u, uo) { return new IDBKeyRange(undefined, u, false, uo); }
                    static bound(l, u, lo, uo) { return new IDBKeyRange(l, u, lo, uo); }
                }
                function makeEvTarget(obj) {
                    obj._ls = {};
                    obj.addEventListener = function(t, fn) { (obj._ls[t] = obj._ls[t] || []).push(fn); };
                    obj.removeEventListener = function(t, fn) { if (obj._ls[t]) obj._ls[t] = obj._ls[t].filter(f => f !== fn); };
                    obj._fire = function(t, ev = {}) {
                        if (globalThis.__ftDebugEvents && ['success', 'complete', 'error', 'abort'].includes(t))
                            console.log('[idb]', t, obj.objectStoreNames ? Array.from(obj.objectStoreNames).join(',') : '');
                        ev.type = t; ev.target = ev.target || obj; ev.currentTarget = obj;
                        if (typeof obj['on' + t] === 'function') { try { obj['on' + t](ev); } catch (e) { console.error(e); } }
                        for (const fn of (obj._ls[t] || []).slice()) { try { fn.call(obj, ev); } catch (e) { console.error(e); } }
                        if (t === 'complete') {
                            obj._completed = false;
                            obj._completionQueued = false;
                            obj._commitRequested = false;
                            const zone = globalThis.Promise && globalThis.Promise.PSD;
                            if (zone && zone.trans) {
                                zone.trans.active = true;
                                zone.trans._reculock = 0;
                                zone.trans._blockedFuncs = [];
                                zone.trans._waitingFor = null;
                                zone.trans._waitingQueue = [];
                                zone.lockOwnerFor = null;
                            }
                        }
                    };
                    return obj;
                }
                function makeReq(tx) {
                    const req = makeEvTarget({ readyState: 'pending', result: undefined, error: null, transaction: tx || null, source: null });
                    return req;
                }
                const completionQueue = [];
                function scheduleTxComplete(tx) {
                    if (!tx) return;
                    if (tx._pending === 0 && globalThis.Promise && globalThis.Promise.PSD) {
                        const zone = globalThis.Promise.PSD;
                        if (zone.trans) {
                            zone.trans._reculock = 0;
                            zone.trans._blockedFuncs = [];
                            zone.trans._waitingFor = null;
                            zone.trans._waitingQueue = [];
                            zone.lockOwnerFor = null;
                        }
                    }
                    if (tx._aborted || tx._completed || tx._completionQueued) return;
                    tx._completionQueued = true;
                    completionQueue.push(tx);
                }
                globalThis.__ftFlushTransactions = function() {
                    for (let i = 0; i < completionQueue.length;) {
                        const tx = completionQueue[i];
                        if (tx._aborted || tx._completed) {
                            completionQueue.splice(i, 1);
                            continue;
                        }
                        if (tx._pending !== 0) { i++; continue; }
                        completionQueue.splice(i, 1);
                        tx._completed = true;
                        tx._fire('complete');
                    }
                };
                function finishReq(req, val) {
                    const tx = req.transaction;
                    if (tx) tx._pending++;
                    if (globalThis.__ftDebugEvents)
                        console.log('[idb schedule]', req._op || 'open', tx ? tx._pending : -1);
                    setTimeout(() => {
                        if (globalThis.__ftDebugEvents) console.log('[idb req]', req._op || 'open', req.readyState);
                        req.readyState = 'done'; req.result = val; req._fire('success', { target: req });
                        if (tx) {
                            tx._pending--;
                            if (globalThis.__ftDebugEvents)
                                console.log('[idb settled]', req._op || 'open', tx._pending, !!tx._aborted, !!tx._completed);
                            scheduleTxComplete(tx);
                        }
                    }, 0);
                }
                function matchRange(k, q) {
                    if (q === undefined || q === null) return true;
                    if (q instanceof IDBKeyRange) return q.includes(k);
                    return cmpKey(k, q) === 0;
                }
                function makeStoreView(def, tx) {
                    function sortedEntries(keyFn) {
                        const arr = [];
                        for (const [k, v] of def.records.entries()) arr.push([keyFn ? keyFn(v, k) : k, k, v]);
                        arr.sort((a, b) => cmpKey(a[0], b[0]));
                        return arr;
                    }
                    function openCursorImpl(query, dir, keyFn, keyOnly) {
                        const req = makeReq(tx);
                        let rows = sortedEntries(keyFn).filter(r => r[0] !== undefined && matchRange(r[0], query));
                        if (dir && dir.startsWith('prev')) rows.reverse();
                        let idx = 0;
                        function step() {
                            if (idx >= rows.length) { finishReq(req, null); return; }
                            const [key, pk, val] = rows[idx];
                            const cur = {
                                key, primaryKey: pk, value: keyOnly ? undefined : structuredClone(val),
                                source: store, direction: dir || 'next',
                                continue(nk) {
                                    idx++;
                                    if (nk !== undefined) while (idx < rows.length && cmpKey(rows[idx][0], nk) < 0) idx++;
                                    step();
                                },
                                advance(n) { idx += n; step(); },
                                update(nv) { def.records.set(pk, structuredClone(nv)); const r = makeReq(tx); finishReq(r, pk); return r; },
                                delete() { def.records.delete(pk); const r = makeReq(tx); finishReq(r, undefined); return r; }
                            };
                            finishReq(req, cur);
                        }
                        step();
                        return req;
                    }
                    const store = {
                        name: def.name, keyPath: def.keyPath, autoIncrement: def.autoIncrement, transaction: tx,
                        get indexNames() { return makeList(def.indexes.keys()); },
                        createIndex(name, keyPath, opts = {}) {
                            const idef = { name, keyPath, unique: !!opts.unique, multiEntry: !!opts.multiEntry };
                            def.indexes.set(name, idef);
                            return store.index(name);
                        },
                        deleteIndex(name) { def.indexes.delete(name); },
                        index(name) {
                            const idef = def.indexes.get(name);
                            if (!idef) throw new DOMException('Index not found: ' + name, 'NotFoundError');
                            const kf = v => getPath(v, idef.keyPath);
                            return {
                                name: idef.name, keyPath: idef.keyPath, unique: idef.unique, multiEntry: idef.multiEntry, objectStore: store,
                                get(q) { const r = makeReq(tx); const m = sortedEntries(kf).find(x => x[0] !== undefined && matchRange(x[0], q)); finishReq(r, m ? structuredClone(m[2]) : undefined); return r; },
                                getKey(q) { const r = makeReq(tx); const m = sortedEntries(kf).find(x => x[0] !== undefined && matchRange(x[0], q)); finishReq(r, m ? m[1] : undefined); return r; },
                                getAll(q, cnt) { const r = makeReq(tx); let a = sortedEntries(kf).filter(x => x[0] !== undefined && matchRange(x[0], q)).map(x => structuredClone(x[2])); if (cnt != null) a = a.slice(0, cnt); finishReq(r, a); return r; },
                                getAllKeys(q, cnt) { const r = makeReq(tx); let a = sortedEntries(kf).filter(x => x[0] !== undefined && matchRange(x[0], q)).map(x => x[1]); if (cnt != null) a = a.slice(0, cnt); finishReq(r, a); return r; },
                                count(q) { const r = makeReq(tx); finishReq(r, sortedEntries(kf).filter(x => x[0] !== undefined && matchRange(x[0], q)).length); return r; },
                                openCursor(q, d) { return openCursorImpl(q, d, kf, false); },
                                openKeyCursor(q, d) { return openCursorImpl(q, d, kf, true); }
                            };
                        },
                        put(val, key) {
                            const r = makeReq(tx); r._op = def.name + '.put';
                            const v = structuredClone(val);
                            let k = key;
                            if (k === undefined && def.keyPath) k = getPath(v, def.keyPath);
                            if (k === undefined && def.autoIncrement) { k = ++def.seq; if (def.keyPath) setPath(v, def.keyPath, k); }
                            def.records.set(k, v);
                            finishReq(r, k);
                            return r;
                        },
                        add(val, key) { return store.put(val, key); },
                        get(q) { const r = makeReq(tx); r._op = def.name + '.get'; const m = sortedEntries().find(x => matchRange(x[0], q)); finishReq(r, m ? structuredClone(m[2]) : undefined); return r; },
                        getKey(q) { const r = makeReq(tx); r._op = def.name + '.getKey'; const m = sortedEntries().find(x => matchRange(x[0], q)); finishReq(r, m ? m[1] : undefined); return r; },
                        getAll(q, cnt) { const r = makeReq(tx); r._op = def.name + '.getAll'; let a = sortedEntries().filter(x => matchRange(x[0], q)).map(x => structuredClone(x[2])); if (cnt != null) a = a.slice(0, cnt); finishReq(r, a); return r; },
                        getAllKeys(q, cnt) { const r = makeReq(tx); let a = sortedEntries().filter(x => matchRange(x[0], q)).map(x => x[1]); if (cnt != null) a = a.slice(0, cnt); finishReq(r, a); return r; },
                        delete(q) {
                            const r = makeReq(tx);
                            for (const [k] of sortedEntries()) if (matchRange(k, q)) def.records.delete(k);
                            finishReq(r, undefined);
                            return r;
                        },
                        clear() { const r = makeReq(tx); def.records.clear(); finishReq(r, undefined); return r; },
                        count(q) { const r = makeReq(tx); finishReq(r, sortedEntries().filter(x => matchRange(x[0], q)).length); return r; },
                        openCursor(q, d) { return openCursorImpl(q, d, null, false); },
                        openKeyCursor(q, d) { return openCursorImpl(q, d, null, true); }
                    };
                    return store;
                }
                function makeTx(db, names, mode) {
                    const tx = makeEvTarget({
                        db, mode: mode || 'readonly', error: null,
                        _pending: 0, _completed: false,
                        objectStoreNames: makeList(Array.isArray(names) ? names : [names]),
                        objectStore(n) {
                            if (globalThis.__ftDebugEvents && tx._completed)
                                console.error('[idb use completed]', n, new Error().stack);
                            const def = db._data.stores.get(n);
                            if (!def) throw new DOMException('Store not found: ' + n, 'NotFoundError');
                            return makeStoreView(def, tx);
                        },
                        abort() { tx._aborted = true; queueMicrotask(() => tx._fire('abort')); },
                        commit() {
                            if (globalThis.__ftDebugEvents) console.log('[idb commit]', tx._pending);
                            tx._commitRequested = true; scheduleTxComplete(tx);
                        }
                    });
                    if (mode !== 'versionchange') scheduleTxComplete(tx);
                    return tx;
                }
                function makeDbHandle(data) {
                    const db = makeEvTarget({
                        _data: data,
                        get name() { return data.name; },
                        get version() { return data.version; },
                        get objectStoreNames() { return makeList(data.stores.keys()); },
                        createObjectStore(name, opts = {}) {
                            const def = { name, keyPath: opts.keyPath ?? null, autoIncrement: !!opts.autoIncrement, seq: 0, records: new Map(), indexes: new Map() };
                            data.stores.set(name, def);
                            return makeStoreView(def, db._upgradeTx);
                        },
                        deleteObjectStore(name) { data.stores.delete(name); },
                        transaction(names, mode) { return makeTx(db, names, mode || 'readonly'); },
                        close() {}
                    });
                    return db;
                }
                globalThis.IDBKeyRange = IDBKeyRange;
                globalThis.IDBDatabase = function(){};
                globalThis.IDBTransaction = function(){};
                globalThis.IDBObjectStore = function(){};
                globalThis.IDBIndex = function(){};
                globalThis.IDBRequest = function(){};
                globalThis.IDBOpenDBRequest = function(){};
                globalThis.IDBCursor = function(){};
                globalThis.indexedDB = {
                    cmp: cmpKey,
                    open(name, version) {
                        const req = makeReq(null);
                        queueMicrotask(() => {
                            let data = dbs.get(name);
                            const oldVersion = data ? data.version : 0;
                            if (!data) { data = { name, version: 0, stores: new Map() }; dbs.set(name, data); }
                            const targetVer = version === undefined ? (oldVersion || 1) : version;
                            const db = makeDbHandle(data);
                            req.result = db;
                            if (targetVer > oldVersion) {
                                data.version = targetVer;
                                const tx = makeTx(db, Array.from(data.stores.keys()), 'versionchange');
                                db._upgradeTx = tx; req.transaction = tx;
                                req._fire('upgradeneeded', { oldVersion, newVersion: targetVer, target: req });
                                db._upgradeTx = null;
                                tx._fire('complete');
                            }
                            req.readyState = 'done';
                            req._fire('success', { target: req });
                        });
                        return req;
                    },
                    deleteDatabase(name) {
                        const req = makeReq(null);
                        queueMicrotask(() => { dbs.delete(name); req.readyState = 'done'; req._fire('success', { target: req }); });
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

    bool              m_deadline_armed = false;
    Clock::time_point m_deadline;

    uint64_t m_next_listener_id = 0;
    uint64_t m_next_timer_id = 0;
    uint64_t m_next_fetch_id = 0;

    std::unordered_map<uint64_t, std::vector<ListenerEntry>> m_listeners;
    std::vector<TimerEntry>                                  m_timers;
    std::unordered_map<uint64_t, PendingFetch>               m_fetches;
    std::unordered_map<uint64_t, JSValue>                    m_node_wrappers;
};

JSClassID QuickJsEngine::s_node_class_id = 0;

} // namespace

std::unique_ptr<JsEngine> create_quickjs_engine() {
    return std::make_unique<QuickJsEngine>();
}

} // namespace ft
