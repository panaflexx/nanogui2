/*
 * fourty-two/browser_tab.cpp — Tab lifecycle, async CSS/JS/image loading,
 * WebP/HEIF/stb image decoding, history, and QuickJS-NG integration.
 */
#include "browser_tab.h"
#include "svg_raster.h"
#include "url.h"

#include <nanogui/layout.h>
#include <nanogui/nanogui.h>
#include <GLFW/glfw3.h>

#ifdef FT_HAVE_WEBP
#include <webp/decode.h>
#endif

#ifdef FT_HAVE_HEIF
#include "../nmail/heif_decode.h"
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <thread>

namespace ft {

using namespace nanogui;

// Fast scanner for ES module imports:
// - static `import ... from "..."` and `import "..."` (first 48 KB)
// - optional dynamic `import("...")` / `import('...')` / `import(`...`)` across the file
//   (enabled for entry / small modules so Vite/Rollup boot chunks download in parallel).
static std::vector<std::string> extract_static_es_imports(const std::string &code,
                                                          bool include_dynamic = false) {
    std::vector<std::string> out;
    size_t limit = std::min(code.size(), (size_t)49152);
    size_t i = 0;
    auto push_spec = [&](size_t q0, size_t q1) {
        if (q1 <= q0 || q1 - q0 > 512) return;
        std::string s = code.substr(q0, q1 - q0);
        if (s.rfind("./", 0) == 0 || s.rfind("../", 0) == 0 || s.rfind("/", 0) == 0 ||
            s.rfind("http://", 0) == 0 || s.rfind("https://", 0) == 0) {
            if (std::find(out.begin(), out.end(), s) == out.end())
                out.push_back(std::move(s));
        }
    };
    while (i + 6 < limit && out.size() < 48) {
        bool is_from = (code.compare(i, 4, "from") == 0 &&
                        (i == 0 || (!std::isalnum((unsigned char)code[i - 1]) && code[i - 1] != '_' && code[i - 1] != '$')));
        bool is_imp  = (!is_from && code.compare(i, 6, "import") == 0 &&
                        (i == 0 || (!std::isalnum((unsigned char)code[i - 1]) && code[i - 1] != '_' && code[i - 1] != '$')));
        if (is_from || is_imp) {
            size_t j = i + (is_from ? 4 : 6);
            while (j < limit && std::isspace((unsigned char)code[j])) ++j;
            if (j < limit && (code[j] == '"' || code[j] == '\'')) {
                char q = code[j++];
                size_t q0 = j;
                while (j < limit && code[j] != q && code[j] != '\n' && code[j] != '\\') ++j;
                if (j < limit && code[j] == q) {
                    push_spec(q0, j);
                    i = j + 1;
                    continue;
                }
            }
        }
        ++i;
    }
    if (include_dynamic) {
        size_t dlim = std::min(code.size(), (size_t)131072);
        size_t pos = 0;
        size_t dyn_added = 0;
        while (pos + 10 < dlim && dyn_added < 24 && out.size() < 64) {
            size_t p = code.find("import(", pos);
            if (p == std::string::npos || p >= dlim) break;
            if (p > 0 && (std::isalnum((unsigned char)code[p - 1]) || code[p - 1] == '_' || code[p - 1] == '$' || code[p - 1] == '.')) {
                pos = p + 7;
                continue;
            }
            size_t j = p + 7;
            while (j < dlim && std::isspace((unsigned char)code[j])) ++j;
            if (j < dlim && (code[j] == '"' || code[j] == '\'' || code[j] == '`')) {
                char q = code[j++];
                size_t q0 = j;
                while (j < dlim && code[j] != q && code[j] != '\n' && code[j] != '\\' && code[j] != '$') ++j;
                if (j < dlim && code[j] == q) {
                    size_t before = out.size();
                    push_spec(q0, j);
                    if (out.size() > before) ++dyn_added;
                    pos = j + 1;
                    continue;
                }
            }
            pos = p + 7;
        }
    }
    return out;
}

// Extract explicit https://...js module URLs from small inline boot scripts (e.g. signerHref)
static std::vector<std::string> extract_inline_module_urls(const std::string &code) {
    std::vector<std::string> out;
    size_t limit = std::min(code.size(), (size_t)16384);
    size_t pos = 0;
    while (pos + 12 < limit && out.size() < 4) {
        size_t p = code.find("https://", pos);
        if (p == std::string::npos || p >= limit) break;
        if (p > 0 && (code[p - 1] == '"' || code[p - 1] == '\'' || code[p - 1] == '`')) {
            char q = code[p - 1];
            size_t j = p + 8;
            while (j < limit && code[j] != q && code[j] != '\n' && code[j] != ' ' && code[j] != '\\') ++j;
            if (j < limit && code[j] == q && j - p <= 256) {
                std::string u = code.substr(p, j - p);
                if (u.size() > 12 && u.compare(u.size() - 3, 3, ".js") == 0) {
                    if (std::find(out.begin(), out.end(), u) == out.end())
                        out.push_back(std::move(u));
                }
                pos = j + 1;
                continue;
            }
        }
        pos = p + 8;
    }
    return out;
}

BrowserTab::BrowserTab(Widget *tab_host, NetClient *net,
                       NVGcontext *nvg, bool dark_mode, int frame_depth)
    : m_net(net), m_nvg(nvg), m_alive(std::make_shared<std::atomic<bool>>(true)),
      m_frame_depth(frame_depth), m_dark(dark_mode) {
    m_root = new Widget(tab_host);
    m_root->set_layout(new FlexLayout(FlexDirection::Column,
                                      JustifyContent::FlexStart,
                                      AlignItems::Stretch, 0, 0));

    m_scroll = new ZoomScrollPanel(m_root, ZoomScrollPanel::ScrollTypes::Both);
    m_scroll->set_reflow_on_zoom(false);
    m_scroll->set_zoom_range(0.5, 3.0);
    m_scroll->set_zoom_enabled(true);
    m_scroll->set_height_flex(SizeMode::Expanding);
    if (auto *fl = dynamic_cast<FlexLayout *>(m_root->layout()))
        fl->set_flex_item(m_scroll, FlexLayout::FlexItem(1.0f));

    m_view = new PageView(m_scroll);
    m_view->image_resolver = [this](const std::string &src) {
        return resolve_image(src);
    };
    m_view->on_image_ready = [this](const std::string &abs_url, int w, int h, bool ok) {
        m_pending_img_notify.push_back(PendingImgNotify{abs_url, w, h, ok});
        if (!m_img_notify_scheduled) {
            m_img_notify_scheduled = true;
            uint64_t gen = m_gen;
            auto alive = m_alive;
            nanogui::async([this, alive, gen]() {
                if (!alive || !alive->load() || gen != m_gen) return;
                m_img_notify_scheduled = false;
                auto batch = std::move(m_pending_img_notify);
                m_pending_img_notify.clear();
                for (const auto &item : batch)
                    notify_img_loaded(item.url, item.w, item.h, item.ok);
            });
            glfwPostEmptyEvent();
        }
    };
    m_view->video_resolver = [this](DomNode *node) {
        return resolve_video(node);
    };
    m_view->on_video_control = [this](DomNode *node, const std::string &cmd, double num) {
        if (!node) return;
        if (cmd == "toggle_play") {
            auto it = m_video_slots.find(node->uid);
            bool playing = (it != m_video_slots.end() && it->second.player && it->second.player->is_playing());
            if (playing) {
                handle_media_command(node, "pause", "", 0.0);
            } else {
                std::string raw_src = node->get_attr("src");
                if (raw_src.empty()) {
                    for (const auto &ch : node->children) {
                        if (ch->is_element() && ch->tag == "source" && !ch->get_attr("src").empty()) {
                            raw_src = ch->get_attr("src");
                            break;
                        }
                    }
                }
                std::string abs_src = raw_src.empty() ? "" : resolve_url(m_doc.base_url(), raw_src);
                if (!abs_src.empty())
                    handle_media_command(node, "play", abs_src, 0.0);
            }
        } else if (cmd == "toggle_mute") {
            auto it = m_video_slots.find(node->uid);
            bool muted = (it != m_video_slots.end() && it->second.player)
                ? it->second.player->snapshot().muted
                : node->has_attr("muted");
            handle_media_command(node, "muted", "", muted ? 0.0 : 1.0);
        } else if (cmd == "seek") {
            handle_media_command(node, "seek", "", num);
        }
    };
    m_view->on_link_hover = [this](const std::string &u) {
        if (on_hover_changed) on_hover_changed(u);
    };
    m_view->on_link_click = [this](const std::string &u, bool new_tab) {
        if (u.rfind("javascript:", 0) == 0) {
            if (m_js) {
                m_js->eval(url_decode(u.substr(11)), "<javascript-url>");
                if (m_doc.dirty() || m_render_dirty)
                    request_deferred_render(/*immediate=*/true);
                schedule_timer_wakeup();
            }
            return;
        }
        if (new_tab && on_open_new_tab)
            on_open_new_tab(u);
        else
            navigate(u, true);
    };
    m_view->on_dom_event = [this](DomNode *node, const std::string &type) -> bool {
        if (!m_js) return false;
        if (type == "ce_live_input" && node->get_attr("contenteditable") == "true") {
            m_js->sync_contenteditable(node, node->form_value);
            // Keep CodeMirror & Svelte button.disabled live-synced on every keystroke
            // without tearing down the focused ContentEditableBox mid-typing.
            m_doc.clear_dirty();
            m_render_dirty = false;
            schedule_timer_wakeup();
            return false;
        }
        bool prevented = false;
        if (type == "input" && node->get_attr("contenteditable") == "true")
            m_js->sync_contenteditable(node, node->form_value);
        else
            prevented = m_js->dispatch_event(node, type);
        if (m_doc.dirty() || m_render_dirty)
            request_deferred_render(/*immediate=*/true);
        schedule_timer_wakeup();
        return prevented;
    };
    m_view->on_pointer_event = [this](DomNode *node, const std::string &type,
                                      float cx, float cy, int button, int buttons, int detail,
                                      bool shift, bool ctrl, bool meta, bool alt) -> bool {
        if (!m_js) return false;
        bool prevented = m_js->dispatch_pointer_event(node, type, cx, cy, button, buttons, detail,
                                                      shift, ctrl, meta, alt);
        if (m_doc.dirty() || m_render_dirty)
            request_deferred_render(/*immediate=*/true);
        schedule_timer_wakeup();
        return prevented;
    };
    m_view->on_key_event = [this](DomNode *node, const std::string &type,
                                  const std::string &key, bool shift,
                                  bool ctrl, bool meta, bool alt) -> bool {
        if (!m_js || !node) return false;
        bool prevented = m_js->dispatch_key_event(node, type, key, shift, ctrl, meta, alt);
        if (m_doc.dirty() || m_render_dirty)
            request_deferred_render(/*immediate=*/true);
        schedule_timer_wakeup();
        return prevented;
    };
    m_view->on_focus_change = [this](DomNode *node, bool focused) {
        if (!m_js || !node) return;
        m_js->sync_focus(node, focused);
        if (m_doc.dirty() || m_render_dirty)
            request_deferred_render(/*immediate=*/true);
        schedule_timer_wakeup();
    };
    m_view->on_layout_rects_updated = [this]() {
        if (m_ro_notify_armed || !m_js) return;
        m_ro_notify_armed = true;
        auto alive = m_alive;
        nanogui::async([this, alive]() {
            if (!alive || !alive->load()) return;
            m_ro_notify_armed = false;
            if (!m_js) return;
            m_js->notify_resize_observers();
            if (m_doc.dirty() || m_render_dirty)
                flush_render_if_dirty(/*force=*/false);
            schedule_timer_wakeup();
        });
        glfwPostEmptyEvent();
    };
    m_view->on_form_submit = [this](const FormSubmission &sub) {
        handle_form_submit(sub);
    };
    m_view->on_context_menu = [this](const ContextHit &hit) {
        if (on_context_menu) on_context_menu(hit);
    };
    m_view->iframe_factory = [this](Widget *parent, const IframeSpec &spec) -> Widget * {
        return create_iframe(parent, spec);
    };

    m_js = create_quickjs_engine();
    JsHostCallbacks jcb;
    jcb.on_console = [this](ConsoleLevel lvl, const std::string &msg) {
        add_console(lvl, msg);
    };
    jcb.on_navigate = [this](const std::string &target) {
        auto alive = m_alive;
        nanogui::async([this, alive, target]() {
            if (!alive || !alive->load()) return;
            navigate(target, true);
        });
        glfwPostEmptyEvent();
    };
    jcb.on_reload = [this]() {
        auto alive = m_alive;
        nanogui::async([this, alive]() {
            if (!alive || !alive->load()) return;
            reload();
        });
        glfwPostEmptyEvent();
    };
    jcb.on_fetch = [this](uint64_t fid, NetRequest req) {
        uint64_t gen = m_gen;
        auto alive = m_alive;
        std::string url_copy = req.url;
        std::shared_ptr<std::atomic<bool>> abort_flag(new std::atomic<bool>(false));
        std::shared_ptr<std::atomic<bool>> streamed_headers(new std::atomic<bool>(false));
        m_fetch_aborts[fid] = abort_flag;
        req.abort_flag = abort_flag;
        ++m_pending_fetch;

        auto chunk_buf = std::make_shared<StreamChunkBuf>();
        chunk_buf->gen = gen;
        chunk_buf->fid = fid;
        m_stream_bufs[fid] = chunk_buf;

        req.on_headers = [this, alive, gen, fid, streamed_headers, chunk_buf](
                int status, const std::string &final_url,
                const std::vector<std::pair<std::string, std::string>> &headers) {
            streamed_headers->store(true);
            auto hdrs_copy = headers;
            std::string url_final = final_url;
            nanogui::async([this, alive, gen, fid, chunk_buf, status, url_final = std::move(url_final),
                            hdrs_copy = std::move(hdrs_copy)]() mutable {
                if (!alive || !alive->load() || gen != m_gen) return;
                if (m_js) m_js->deliver_fetch_headers(fid, status, url_final, hdrs_copy);
                {
                    std::lock_guard<std::mutex> lk(chunk_buf->mtx);
                    chunk_buf->headers_delivered = true;
                }
                drain_stream_chunks(/*allow_render=*/false);
                if (m_doc.dirty() || m_render_dirty)
                    flush_render_if_dirty(/*force=*/false);
                schedule_timer_wakeup();
            });
            glfwPostEmptyEvent();
        };

        req.on_chunk = [this, alive, gen, fid, chunk_buf](const char *data, size_t len) {
            if (!data || len == 0) return;
            auto now = std::chrono::steady_clock::now();
            bool need_immediate = false;
            std::chrono::steady_clock::time_point wake_at{};
            bool need_delayed = false;
            auto coalesce = std::chrono::milliseconds(m_stream_coalesce_ms.load(std::memory_order_relaxed));
            {
                std::lock_guard<std::mutex> lk(chunk_buf->mtx);
                chunk_buf->pending.append(data, len);
                if (chunk_buf->headers_delivered && !chunk_buf->scheduled) {
                    chunk_buf->scheduled = true;
                    // Coalesce high-frequency SSE tokens adaptively while keeping
                    // the first token immediate (0ms latency).
                    if (chunk_buf->last_deliver.time_since_epoch().count() == 0 ||
                        (now - chunk_buf->last_deliver) >= coalesce) {
                        need_immediate = true;
                    } else {
                        wake_at = chunk_buf->last_deliver + coalesce;
                        need_delayed = true;
                    }
                }
            }
            if (need_immediate) {
                request_tick();
            } else if (need_delayed) {
                arm_wakeup_at(wake_at);
            }
        };

        m_net->fetch_async(std::move(req), [this, alive, gen, fid, url_copy, streamed_headers, chunk_buf](NetResponse resp) mutable {
            nanogui::async([this, alive, gen, fid, url_copy, streamed_headers, chunk_buf, resp = std::move(resp)]() mutable {
                if (!alive || !alive->load() || gen != m_gen) return;
                m_fetch_aborts.erase(fid);
                m_stream_bufs.erase(fid);
                if (m_pending_fetch > 0) --m_pending_fetch;
                add_net_log("FETCH", url_copy, resp);
                if (url_copy.find("/v1/chat/completions") != std::string::npos)
                    ++m_perf.completions_finished;
                if (m_js) {
                    auto tf0 = std::chrono::steady_clock::now();
                    if (streamed_headers->load()) {
                        // Drain any remaining coalesced bytes before closing the stream
                        std::string tail;
                        {
                            std::lock_guard<std::mutex> lk(chunk_buf->mtx);
                            tail.swap(chunk_buf->pending);
                            chunk_buf->scheduled = false;
                        }
                        if (!tail.empty())
                            m_js->deliver_fetch_chunk(fid, tail.data(), tail.size());
                        m_js->deliver_fetch_end(fid, resp.ok, resp.error);
                    } else {
                        m_js->deliver_fetch(fid, resp);
                    }
                    double del_ms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - tf0).count();
                    if (m_load_prof.active && m_load_prof.ms_since_nav() < 20000.0 &&
                        (resp.elapsed_ms >= 80.0 || del_ms >= 30.0)) {
                        std::fprintf(stderr, "[LOAD +%5.0fms] fetch %d net=%.0fms del=%.0fms %zuB %.90s\n",
                                     m_load_prof.ms_since_nav(), resp.status, resp.elapsed_ms, del_ms,
                                     resp.received_bytes, url_copy.c_str());
                    }
                }
                if (m_doc.dirty() || m_render_dirty)
                    flush_render_if_dirty(/*force=*/false);
                schedule_timer_wakeup();
            });
            glfwPostEmptyEvent();
        });
    };
    jcb.on_fetch_abort = [this](uint64_t fid) {
        auto it = m_fetch_aborts.find(fid);
        if (it != m_fetch_aborts.end()) {
            if (it->second) it->second->store(true);
            m_fetch_aborts.erase(it);
        }
    };
    jcb.on_fetch_module = [this](const std::string &mod_url, std::string &code_out) -> bool {
        auto t0 = std::chrono::steady_clock::now();
        {
            std::unique_lock<std::mutex> lk(m_mod_mtx);
            auto it = m_module_cache.find(mod_url);
            if (it != m_module_cache.end()) {
                code_out = it->second;
                ++m_load_prof.mod_cache_hits;
                return true;
            }
            if (m_mod_inflight.count(mod_url)) {
                uint64_t cur_gen = m_gen.load();
                m_mod_cv.wait_for(lk, std::chrono::seconds(15), [&]() {
                    return !m_alive->load() || m_gen.load() != cur_gen ||
                           !m_mod_inflight.count(mod_url);
                });
                auto it2 = m_module_cache.find(mod_url);
                if (it2 != m_module_cache.end()) {
                    code_out = it2->second;
                    ++m_load_prof.mod_cache_hits;
                    double wms = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0).count();
                    m_load_prof.mod_wait_ms += wms;
                    if (m_load_prof.active && m_load_prof.ms_since_nav() < 20000.0 && wms >= 80.0)
                        std::fprintf(stderr, "[LOAD +%5.0fms] mod_wait_hit %.0fms %.80s\n",
                                     m_load_prof.ms_since_nav(), wms, mod_url.c_str());
                    return true;
                }
                if (m_mod_failed.count(mod_url)) return false;
            }
        }
        NetResponse r = m_net->get_sync(mod_url, m_url);
        add_net_log("MOD", mod_url, r);
        ++m_load_prof.mod_fetches;
        double wms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
        m_load_prof.mod_wait_ms += wms;
        if (m_load_prof.active && m_load_prof.ms_since_nav() < 20000.0 && wms >= 80.0)
            std::fprintf(stderr, "[LOAD +%5.0fms] mod_sync %d %.0fms %zuKB %.80s\n",
                         m_load_prof.ms_since_nav(), r.status, wms, (r.body.size() + 1023) / 1024, mod_url.c_str());
        if (!r.ok || r.status < 200 || r.status >= 300)
            return false;
#ifdef FT_DEBUG_EVENTS
        if (mod_url.find("Djr4PgLW.js") != std::string::npos) {
            const std::string original = R"JS(static async createMessageBranch(e,t){return await J.transaction(`rw`,[J[U.conversations],J[U.messages]],async()=>{if(t!==null&&!await J[U.messages].get(t))throw Error(`Parent message ${t} not found`);let n={...e,children:[],id:fT(),parent:t,toolCalls:e.toolCalls??``};return await J[U.messages].add(n),t!==null&&await this.addChildToParent(t,n.id),await this.updateConversation(e.convId,{currNode:n.id}),n})})JS";
            const std::string traced = R"JS(static async createMessageBranch(e,t){console.log('[branch] start',e.role,t);return await J.transaction(`rw`,[J[U.conversations],J[U.messages]],async()=>{console.log('[branch] tx');if(t!==null){let p=await J[U.messages].get(t);console.log('[branch] parent',!!p);if(!p)throw Error(`Parent message ${t} not found`)}let n={...e,children:[],id:fT(),parent:t,toolCalls:e.toolCalls??``};console.log('[branch] before add');await J[U.messages].add(n);console.log('[branch] after add');if(t!==null)await this.addChildToParent(t,n.id);console.log('[branch] after child');await this.updateConversation(e.convId,{currNode:n.id});console.log('[branch] after update');return n})})JS";
            size_t pos = r.body.find(original);
            if (pos != std::string::npos) r.body.replace(pos, original.size(), traced);
            const std::string active_old = "N.resolve(c).then(function(e){return s.active?e:ht(new O.PrematureCommit";
            const std::string active_new = "N.resolve(c).then(function(e){return console.log('[dexie active]',s.active),s.active?e:ht(new O.PrematureCommit";
            pos = r.body.find(active_old);
            if (pos != std::string::npos) r.body.replace(pos, active_old.size(), active_new);
            const std::string complete_old = "e.oncomplete=P(function(){t.active=!1,t._resolve()";
            const std::string complete_new = "e.oncomplete=P(function(){console.log('[dexie complete]',t.active),t.active=!1,t._resolve()";
            pos = r.body.find(complete_old);
            if (pos != std::string::npos) r.body.replace(pos, complete_old.size(), complete_new);
            const std::string promise_old = "ln.prototype._promise=function(e,t,n){var r,i=this;return";
            const std::string promise_new = "ln.prototype._promise=function(e,t,n){var r,i=this;console.log('[tx promise]',this.active,M.trans===this,e,this._reculock,this._locked());return";
            pos = r.body.find(promise_old);
            if (pos != std::string::npos) r.body.replace(pos, promise_old.size(), promise_new);
            const std::string node_old = "async updateCurrentNode(e){let t=this.activeConversation?.id;t&&(await Y.updateCurrentNode(t,e)";
            const std::string node_new = "async updateCurrentNode(e){console.log('[update node]');let t=this.activeConversation?.id;t&&(await Y.updateCurrentNode(t,e)";
            pos = r.body.find(node_old);
            if (pos != std::string::npos) r.body.replace(pos, node_old.size(), node_new);
        }
#endif
        std::vector<std::string> next_urls;
        {
            std::lock_guard<std::mutex> lk(m_mod_mtx);
            m_module_cache[mod_url] = r.body;
            if (m_mod_resolve_fn) {
                for (const std::string &sp : extract_static_es_imports(r.body)) {
                    std::string u = m_mod_resolve_fn(mod_url, sp);
                    if (!u.empty() && (u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0))
                        next_urls.push_back(std::move(u));
                }
            }
        }
        uint64_t g = m_gen.load();
        for (const std::string &u : next_urls)
            prefetch_module(g, u, 1);
        code_out = std::move(r.body);
        return true;
    };
    jcb.on_timer_armed = [this]() { schedule_timer_wakeup(); };
    jcb.viewport_width = [this]() { return m_scroll && m_scroll->width() > 0 ? m_scroll->width() : 1100; };
    jcb.viewport_height = [this]() { return m_scroll && m_scroll->height() > 0 ? m_scroll->height() : 760; };
    jcb.is_dark_mode = [this]() { return m_dark; };
    jcb.on_get_cookies = [this](const std::string &url) {
        return m_net ? m_net->get_document_cookies(url) : std::string{};
    };
    jcb.on_set_cookie = [this](const std::string &url, const std::string &raw) {
        if (m_net) m_net->set_document_cookie(url, raw);
    };
    jcb.on_media_command = [this](DomNode *node, const std::string &cmd, const std::string &arg, double num) {
        return handle_media_command(node, cmd, arg, num);
    };
    jcb.on_media_query = [this](DomNode *node, JsMediaState &out) {
        return query_media_state(node, out);
    };
    jcb.on_media_can_play = [](const std::string &mime) {
        return MediaPlayer::can_play_type(mime);
    };
    jcb.on_focus_element = [this](DomNode *node) {
        if (m_view && node) m_view->focus_dom_node(node);
    };
    jcb.on_submit_form = [this](DomNode *form_node) {
        if (!form_node) return;
        uint64_t fuid = form_node->uid;
        auto alive = m_alive;
        uint64_t gen = m_gen.load();
        nanogui::async([this, alive, gen, fuid]() {
            if (!alive || !alive->load() || gen != m_gen.load()) return;
            if (DomNode *fn = m_doc.find_node(fuid)) {
                if (m_view) m_view->submit_form(fn);
            }
        });
        glfwPostEmptyEvent();
    };
    jcb.on_file_dialog = [this](bool multiple, const std::string &accept) -> std::vector<std::string> {
        std::vector<std::pair<std::string, std::string>> filters;
        if (!accept.empty() && accept.find("*/*") == std::string::npos) {
            bool all_known = true;
            size_t pos = 0;
            while (pos < accept.size()) {
                size_t comma = accept.find(',', pos);
                std::string tok = (comma == std::string::npos)
                    ? accept.substr(pos) : accept.substr(pos, comma - pos);
                size_t a = 0; while (a < tok.size() && std::isspace((unsigned char)tok[a])) ++a;
                size_t b = tok.size(); while (b > a && std::isspace((unsigned char)tok[b - 1])) --b;
                tok = tok.substr(a, b - a);
                if (tok.size() >= 2 && tok[0] == '.') {
                    std::string ext = tok.substr(1);
                    filters.emplace_back(ext, "." + ext + " files");
                } else if (tok == "image/*") {
                    for (const char *e : {"png", "jpg", "jpeg", "gif", "webp", "svg"})
                        filters.emplace_back(e, std::string(e) + " image");
                } else if (tok == "audio/*") {
                    for (const char *e : {"mp3", "wav", "ogg", "m4a"})
                        filters.emplace_back(e, std::string(e) + " audio");
                } else if (tok == "video/*") {
                    for (const char *e : {"mp4", "webm", "mov"})
                        filters.emplace_back(e, std::string(e) + " video");
                } else if (!tok.empty()) {
                    all_known = false;
                }
                if (comma == std::string::npos) break;
                pos = comma + 1;
            }
            if (!all_known) filters.clear();
        }
        // Guard against re-entrant JS timer ticks / widget rebuilds while
        // nanogui::file_dialog pumps draw_all() during the modal OS picker.
        m_in_modal_dialog = true;
        auto chosen = nanogui::file_dialog(filters, /*save=*/false, multiple, "");
        m_in_modal_dialog = false;
        return chosen;
    };
    m_js->set_callbacks(std::move(jcb));
#ifdef FT_DEBUG_EVENTS
    JsEvalResult native = m_js->eval("('' + Promise.resolve().then).indexOf('[native code]')", "<debug>");
    fprintf(stderr, "[native check] %s\n", native.value.c_str());
#endif

    m_doc.on_mutate = [this]() { m_render_dirty = true; };
    set_dark_mode(dark_mode);
}

BrowserTab::~BrowserTab() {
    m_alive->store(false);
    clear_module_cache();
    abort_all_fetches();
    stop_wakeup_thread();
    m_subframes.clear();
    m_js.reset();
    clear_textures();
}

void BrowserTab::clear_module_cache() {
    {
        std::lock_guard<std::mutex> lk(m_mod_mtx);
        m_mod_resolve_fn = nullptr;
        m_module_cache.clear();
        m_mod_inflight.clear();
        m_mod_failed.clear();
        m_mod_waiters.clear();
    }
    m_mod_cv.notify_all();
}

void BrowserTab::prefetch_module(uint64_t gen, const std::string &abs_url, int depth) {
    if (!m_net || abs_url.empty() || depth > 5 || gen != m_gen.load()) return;
    if (abs_url.rfind("http://", 0) != 0 && abs_url.rfind("https://", 0) != 0) return;
    {
        std::lock_guard<std::mutex> lk(m_mod_mtx);
        if (m_module_cache.count(abs_url) || m_mod_inflight.count(abs_url) || m_mod_failed.count(abs_url))
            return;
        if (m_module_cache.size() + m_mod_inflight.size() >= 192) return;
        m_mod_inflight.insert(abs_url);
    }
    NetRequest req;
    req.url = abs_url;
    req.referer = m_url;
    req.timeout_sec = 12;
    req.max_bytes = 6u * 1024u * 1024u;
    auto alive = m_alive;
    m_net->fetch_async(std::move(req), [this, alive, gen, abs_url, depth](NetResponse r) mutable {
        if (!alive || !alive->load()) return;
        std::vector<std::string> next_urls;
        std::vector<std::function<void(bool, std::string)>> waiters;
        bool ok_body = false;
        std::string waiter_body;
        {
            std::lock_guard<std::mutex> lk(m_mod_mtx);
            m_mod_inflight.erase(abs_url);
            auto wit = m_mod_waiters.find(abs_url);
            if (wit != m_mod_waiters.end()) {
                waiters = std::move(wit->second);
                m_mod_waiters.erase(wit);
            }
            if (gen == m_gen.load()) {
                if (r.ok && r.status >= 200 && r.status < 300 && !r.body.empty()) {
                    ok_body = true;
                    if (!waiters.empty()) waiter_body = r.body;
                    if (depth < 5 && m_mod_resolve_fn) {
                        bool want_dyn = (depth <= 1 && r.body.size() <= 131072u);
                        for (const std::string &sp : extract_static_es_imports(r.body, want_dyn)) {
                            std::string u = m_mod_resolve_fn(abs_url, sp);
                            if (!u.empty() && (u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0))
                                next_urls.push_back(std::move(u));
                        }
                    }
                    m_module_cache[abs_url] = std::move(r.body);
                } else {
                    m_mod_failed.insert(abs_url);
                }
            }
        }
        m_mod_cv.notify_all();
        if (gen == m_gen.load()) {
            for (const std::string &u : next_urls)
                prefetch_module(gen, u, depth + 1);
            for (auto &cb : waiters)
                cb(ok_body, ok_body ? waiter_body : std::string{});
        }
    });
}

void BrowserTab::maybe_report_load_profile() {
    if (!m_load_prof.active || m_load_prof.reported || has_pending_work()) return;
    double wall_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - m_load_prof.t_start).count();
    m_load_prof.reported = true;
    static const bool kForceProf = (std::getenv("FT_PROFILE_LOAD") != nullptr);
    if (kForceProf || wall_ms >= 500.0) {
        JsPerfStats jp = m_js ? m_js->perf_stats() : JsPerfStats{};
        std::fprintf(stderr,
            "[LOAD] total=%.0fms (doc=%.0fms post=%.0fms) css_parse=%.0fms mods=%d(hits=%d,wait=%.0fms) "
            "js_eval=%.0fms bc=%dh/%dm(rd=%.0fms,cmp=%.0fms) renders=%d(ren=%.0fms,lay=%.0fms) url=%.80s\n",
            m_load_prof.doc_ms + wall_ms, m_load_prof.doc_ms, wall_ms, m_load_prof.css_parse_ms,
            m_load_prof.mod_fetches, m_load_prof.mod_cache_hits, m_load_prof.mod_wait_ms,
            m_load_prof.js_eval_ms, jp.bc_hits, jp.bc_misses, jp.bc_read_ms, jp.bc_compile_ms,
            m_load_prof.renders, m_load_prof.render_ms,
            m_load_prof.layout_ms, m_url.c_str());
    }
}

void BrowserTab::clear_textures() {
    clear_media_players();
    if (m_nvg) {
        for (auto &kv : m_img_tex)
            nvgDeleteImage(m_nvg, kv.second);
    }
    m_img_tex.clear();
    m_img_bytes.clear();
    m_img_inflight.clear();
    m_img_failed.clear();
    m_pending_img_notify.clear();
    m_img_notify_scheduled = false;
}

void BrowserTab::clear_media_players() {
    for (auto &kv : m_video_slots) {
        if (kv.second.player) kv.second.player->stop();
#ifdef FT_HAVE_FFMPEG
        if (m_video_renderer)
            m_video_renderer->destroy_slot(kv.second.tex_slot);
#endif
    }
    m_video_slots.clear();
}

bool BrowserTab::has_active_video() const {
    for (const auto &kv : m_video_slots) {
        if (kv.second.player && kv.second.player->is_playing())
            return true;
    }
    for (const auto &sf : m_subframes) {
        if (sf && sf->has_active_video())
            return true;
    }
    return false;
}

#ifdef FT_HAVE_FFMPEG
void BrowserTab::set_video_renderer(safewatch::VideoTextureRenderer *r) {
    m_video_renderer = r;
    for (auto &sf : m_subframes)
        if (sf) sf->set_video_renderer(r);
}

bool BrowserTab::upload_video_frames(safewatch::VideoTextureRenderer &renderer) {
    bool any = false;
    for (auto &kv : m_video_slots) {
        auto &slot = kv.second;
        if (!slot.player) continue;
        if (slot.player->acquire_latest_frame(slot.ui_frame_buf, slot.last_frame_gen)) {
            if (renderer.upload_frame(m_nvg, slot.tex_slot, slot.ui_frame_buf)) {
                any = true;
                if (!slot.had_frame) {
                    slot.had_frame = true;
                    request_deferred_render(/*immediate=*/false);
                }
            }
        }
    }
    for (auto &sf : m_subframes) {
        if (sf && sf->upload_video_frames(renderer))
            any = true;
    }
    return any;
}
#endif

bool BrowserTab::handle_media_command(DomNode *node, const std::string &cmd,
                                      const std::string &arg, double num) {
    if (!node || !MediaPlayer::is_supported()) return false;
    static const char *kMediaUa =
        "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36";

    auto it = m_video_slots.find(node->uid);
    if (it == m_video_slots.end()) {
        if (cmd == "pause" && arg.empty()) return true;
        VideoSlot slot;
        slot.player = std::make_unique<MediaPlayer>();
        slot.node_ref = node->shared_from_this();
        if (node->has_attr("muted")) slot.player->set_muted(true);
        if (node->has_attr("loop"))  slot.player->set_loop(true);
        it = m_video_slots.emplace(node->uid, std::move(slot)).first;
    }
    auto &slot = it->second;
    if (!slot.player) return false;

    if (cmd == "load") {
        slot.player->load(arg, kMediaUa);
        arm_wakeup_at(std::chrono::steady_clock::now() + std::chrono::milliseconds(30));
        return true;
    }
    if (cmd == "play") {
        if (arg.empty() && slot.player->snapshot().current_src.empty())
            return false;
        if (!arg.empty() && slot.player->snapshot().current_src != arg)
            slot.player->load(arg, kMediaUa);
        slot.player->play();
        arm_wakeup_at(std::chrono::steady_clock::now() + std::chrono::milliseconds(16));
        request_deferred_render(/*immediate=*/false);
        return true;
    }
    if (cmd == "pause") {
        slot.player->pause();
        request_deferred_render(/*immediate=*/false);
        return true;
    }
    if (cmd == "seek") {
        slot.player->seek(num);
        arm_wakeup_at(std::chrono::steady_clock::now() + std::chrono::milliseconds(25));
        return true;
    }
    if (cmd == "muted") {
        slot.player->set_muted(num != 0.0);
        return true;
    }
    if (cmd == "volume") {
        slot.player->set_volume(num);
        return true;
    }
    if (cmd == "loop") {
        slot.player->set_loop(num != 0.0);
        return true;
    }
    if (cmd == "rate") {
        slot.player->set_playback_rate(num);
        return true;
    }
    return false;
}

bool BrowserTab::query_media_state(DomNode *node, JsMediaState &out) {
    if (!node) return false;
    auto it = m_video_slots.find(node->uid);
    if (it == m_video_slots.end() || !it->second.player) return false;
    MediaSnapshot s = it->second.player->snapshot();
    out.paused = s.paused;
    out.ended = s.ended;
    out.seeking = s.seeking;
    out.muted = s.muted;
    out.loop = s.loop;
    out.has_error = s.has_error;
    out.current_time = s.current_time;
    out.duration = s.duration;
    out.volume = s.volume;
    out.playback_rate = s.playback_rate;
    out.buffered_start = s.buffered_start;
    out.buffered_end = s.buffered_end;
    out.played_start = s.played_start;
    out.played_end = s.played_end;
    out.ready_state = s.ready_state;
    out.network_state = s.network_state;
    out.video_width = s.video_width;
    out.video_height = s.video_height;
    out.current_src = s.current_src;
    return true;
}

VideoInfo BrowserTab::resolve_video(DomNode *node) {
    VideoInfo vi;
    if (!node) return vi;
    auto it = m_video_slots.find(node->uid);
    if (it == m_video_slots.end() || !it->second.player) return vi;
    const auto &slot = it->second;
    MediaSnapshot s = slot.player->snapshot();
    vi.playing = !s.paused;
    vi.has_frame = s.has_frame;
    vi.muted = s.muted;
    vi.current_time = s.current_time;
    vi.duration = std::isfinite(s.duration) ? s.duration : 0.0;
    vi.w = (float)s.video_width;
    vi.h = (float)s.video_height;
#ifdef FT_HAVE_FFMPEG
    if (slot.tex_slot.nvg_image > 0) {
        vi.id = slot.tex_slot.nvg_image;
        if (slot.tex_slot.width > 0) vi.w = (float)slot.tex_slot.width;
        if (slot.tex_slot.height > 0) vi.h = (float)slot.tex_slot.height;
    }
#endif
    return vi;
}

void BrowserTab::pump_media_events() {
    if (m_video_slots.empty()) return;
    bool any_loading = false;
    bool any_playing = false;
    bool any_new_frame = false;
    // Copy keys first in case JS event handlers mutate m_video_slots
    std::vector<uint64_t> uids;
    uids.reserve(m_video_slots.size());
    for (const auto &kv : m_video_slots) uids.push_back(kv.first);

    for (uint64_t uid : uids) {
        auto it = m_video_slots.find(uid);
        if (it == m_video_slots.end() || !it->second.player) continue;
        auto node = it->second.node_ref.lock();
        if (!node) {
            it->second.player->stop();
#ifdef FT_HAVE_FFMPEG
            if (m_video_renderer)
                m_video_renderer->destroy_slot(it->second.tex_slot);
#endif
            m_video_slots.erase(it);
            continue;
        }
        MediaSnapshot s = it->second.player->snapshot();
        if (!s.paused) any_playing = true;
        if (s.network_state == 2 || s.seeking) any_loading = true;
#ifdef FT_HAVE_FFMPEG
        if (it->second.player->frame_generation() != it->second.last_frame_gen)
            any_new_frame = true;
#endif
        auto evs = it->second.player->drain_events();
        if (m_js) {
            for (const auto &ev : evs)
                m_js->dispatch_event(node.get(), ev);
        }
    }
    if (any_new_frame && on_state_changed)
        on_state_changed();
    if (any_playing)
        arm_wakeup_at(std::chrono::steady_clock::now() + std::chrono::milliseconds(16));
    else if (any_loading)
        arm_wakeup_at(std::chrono::steady_clock::now() + std::chrono::milliseconds(30));
}

void BrowserTab::set_dark_mode(bool dark) {
    m_dark = dark;
    m_view->set_base_colors(
        dark ? nvgRGB(226, 232, 240) : nvgRGB(15, 23, 42),
        dark ? nvgRGB(148, 163, 184) : nvgRGB(100, 116, 139),
        dark ? nvgRGB(24, 26, 33)    : nvgRGB(255, 255, 255));
    for (auto &sf : m_subframes) sf->set_dark_mode(dark);
    if (!m_url.empty()) {
        if (m_js) m_js->notify_viewport_changed();
        rebuild_stylesheet_and_render(false);
    }
}

void BrowserTab::zoom_by(double factor) {
    if (!m_scroll) return;
    Vector2i anchor(m_scroll->width() / 2, m_scroll->height() / 2);
    m_scroll->zoom_by(factor, anchor);
}

void BrowserTab::reset_zoom() {
    if (m_scroll) m_scroll->reset_view();
}

void BrowserTab::navigate(const std::string &raw_url, bool push_history) {
    std::string url = normalize_user_url(raw_url);
    NetRequest req;
    req.url = url;
    req.method = "GET";
    if (!m_url.empty() && (m_url.rfind("http://", 0) == 0 || m_url.rfind("https://", 0) == 0))
        req.referer = m_url;
    start_request(std::move(req), push_history);
}

void BrowserTab::load_html_string(const std::string &html, const std::string &base_url) {
    uint64_t gen = ++m_gen;
    abort_all_fetches();
    m_loading = false;
    m_url = base_url.empty() ? "about:srcdoc" : base_url;
    m_pending_css = 0;
    m_pending_js = 0;
    m_pending_fetch = 0;
    m_scripts.clear();
    m_ran_script_uids.clear();
    clear_module_cache();
    m_external_css.clear();
    m_fetched_css_urls.clear();
    m_ext_sheet_valid = false;
    m_lifecycle_fired = false;

    NetResponse resp;
    resp.ok = true;
    resp.status = 200;
    resp.final_url = m_url;
    resp.content_type = "text/html; charset=utf-8";
    resp.body = html;
    on_document_loaded(gen, std::move(resp), /*push_history=*/false);
}

void BrowserTab::navigate_post(const std::string &url, const std::string &body,
                               const std::string &content_type) {
    NetRequest req;
    req.url = url;
    req.method = "POST";
    req.body = body;
    req.content_type = content_type;
    if (!m_url.empty()) req.referer = m_url;
    start_request(std::move(req), true);
}

void BrowserTab::reload() {
    if (!m_url.empty()) navigate(m_url, false);
}

void BrowserTab::stop() {
    ++m_gen;
    abort_all_fetches();
    m_loading = false;
    m_pending_css = 0;
    m_pending_js = 0;
    m_pending_fetch = 0;
    m_img_inflight.clear();
    m_status = "Stopped";
    if (on_state_changed) on_state_changed();
}

void BrowserTab::go_back() {
    if (!can_back()) return;
    --m_hist_idx;
    navigate(m_history[(size_t)m_hist_idx], false);
}

void BrowserTab::go_forward() {
    if (!can_forward()) return;
    ++m_hist_idx;
    navigate(m_history[(size_t)m_hist_idx], false);
}

void BrowserTab::start_request(NetRequest req, bool push_history) {
    uint64_t gen = ++m_gen;
    abort_all_fetches();
    m_loading = true;
    m_url = req.url;
    m_status = "Loading " + req.url + "...";
    m_pending_css = 0;
    m_pending_js = 0;
    m_pending_fetch = 0;
    m_scripts.clear();
    m_ran_script_uids.clear();
    clear_module_cache();
    m_external_css.clear();
    m_fetched_css_urls.clear();
    m_ext_sheet_valid = false;
    m_lifecycle_fired = false;
    m_load_prof = LoadProfile{};
    m_load_prof.t_nav = std::chrono::steady_clock::now();
    m_load_prof.active = (m_frame_depth == 0 && req.url.rfind("about:", 0) != 0);
    if (m_load_prof.active) {
        std::fprintf(stderr, "[LOAD +    0ms] nav %.100s\n", req.url.c_str());
    }
    if (on_state_changed) on_state_changed();

    // Fast path for built-in about: pages (synchronous, zero flicker)
    if (req.url.rfind("about:", 0) == 0) {
        NetResponse resp;
        if (NetClient::builtin_page(req.url, resp)) {
            on_document_loaded(gen, std::move(resp), push_history);
            return;
        }
    }

    auto alive = m_alive;
    m_net->fetch_async(std::move(req), [this, alive, gen, push_history](NetResponse resp) mutable {
        nanogui::async([this, alive, gen, push_history, resp = std::move(resp)]() mutable {
            if (!alive || !alive->load() || gen != m_gen) return;
            on_document_loaded(gen, std::move(resp), push_history);
        });
        glfwPostEmptyEvent();
    });
}

void BrowserTab::on_document_loaded(uint64_t gen, NetResponse resp, bool push_history) {
    if (gen != m_gen) return;
    m_loading = false;
    add_net_log("DOC", resp.final_url.empty() ? m_url : resp.final_url, resp);

    if (!resp.final_url.empty())
        m_url = resp.final_url;

    if (push_history) {
        if (m_hist_idx + 1 < (int)m_history.size())
            m_history.resize((size_t)(m_hist_idx + 1));
        if (m_history.empty() || m_history.back() != m_url) {
            m_history.push_back(m_url);
            m_hist_idx = (int)m_history.size() - 1;
        }
    }

    clear_textures();

    std::string html;
    if (!resp.ok) {
        html = "<!doctype html><html><head><title>Error</title><style>"
               "body{padding:36px;max-width:680px;margin:0 auto;}"
               ".err{background:#fef2f2;border:1px solid #fecaca;border-radius:8px;padding:18px;color:#991b1b;}"
               "</style></head><body><div class='err'><h2>Could not load page</h2>"
               "<p><b>URL:</b> " + html_escape(m_url) + "</p>"
               "<p><b>Error:</b> " + html_escape(resp.error) + "</p>"
               "</div><p><a href='about:home'>Return to Home</a></p></body></html>";
        m_status = "Error: " + resp.error;
    } else if (resp.content_type.rfind("image/", 0) == 0) {
        m_img_bytes[m_url] = resp.body;
        html = "<!doctype html><html><head><title>Image</title></head><body style='padding:24px;text-align:center;'>"
               "<img src='" + html_escape(m_url) + "'></body></html>";
        m_status = "Loaded image (" + std::to_string(resp.body.size() / 1024) + " KB)";
    } else if (resp.content_type.rfind("text/plain", 0) == 0 ||
               resp.content_type.rfind("application/json", 0) == 0) {
        html = "<!doctype html><html><head><title>" + html_escape(m_url) +
               "</title></head><body><pre>" + html_escape(resp.body) + "</pre></body></html>";
        char buf[128];
        std::snprintf(buf, sizeof(buf), "HTTP %d — %.0f ms (%zu KB)",
                      resp.status, resp.elapsed_ms, (resp.body.size() + 1023) / 1024);
        m_status = buf;
    } else {
        html = resp.body;
        char buf[128];
        std::snprintf(buf, sizeof(buf), "HTTP %d — %.0f ms (%zu KB)",
                      resp.status, resp.elapsed_ms, (resp.body.size() + 1023) / 1024);
        m_status = buf;
    }

    auto t_doc0 = std::chrono::steady_clock::now();
    m_doc.url = m_url;
    m_doc.parse_html(html);
    auto t_parse1 = std::chrono::steady_clock::now();
    m_sheet_valid = false;
    m_ext_sheet_valid = false;
    m_sheet_inline_css.clear();

    auto prev_nav = m_load_prof.t_nav;
    m_load_prof = LoadProfile{};
    m_load_prof.t_nav = (prev_nav.time_since_epoch().count() != 0) ? prev_nav : t_doc0;
    m_load_prof.t_start = t_doc0;
    m_load_prof.doc_ms = resp.elapsed_ms;
    m_load_prof.active = (m_frame_depth == 0 && m_url.rfind("about:", 0) != 0);

    std::string t = m_doc.title();
    if (!t.empty()) {
        m_title = t;
    } else {
        Url u;
        if (parse_url(m_url, u) && !u.host.empty()) m_title = u.host;
        else m_title = m_url;
    }

    // Reset JS realm for the new document
    auto t_jsr0 = std::chrono::steady_clock::now();
    if (m_js) {
        {
            std::lock_guard<std::mutex> lk(m_mod_mtx);
            m_mod_resolve_fn = nullptr;
        }
        m_js->reset(&m_doc);
        std::string base = m_doc.base_url();
        for (const std::string &imap : m_doc.collect_import_maps())
            m_js->add_import_map(imap, base);
        {
            std::lock_guard<std::mutex> lk(m_mod_mtx);
            m_mod_resolve_fn = [this](const std::string &b, const std::string &sp) {
                return m_js ? m_js->resolve_module_url(b, sp) : resolve_url(b, sp);
            };
        }
        // Kick off parallel background prefetch for <link rel="modulepreload">,
        // inline script module URLs (e.g. signerHref), and external stylesheets immediately!
        for (const std::string &mu : m_doc.collect_modulepreload_urls()) {
            std::string resolved = m_js->resolve_module_url(base, mu);
            prefetch_module(gen, resolved, 0);
        }
        for (const auto &sc : m_doc.collect_scripts()) {
            if (sc.src.empty() && !sc.code.empty()) {
                for (const std::string &iu : extract_inline_module_urls(sc.code)) {
                    std::string resolved = m_js->resolve_module_url(base, iu);
                    prefetch_module(gen, resolved, 1);
                }
            }
        }
    }
    auto t_jsr1 = std::chrono::steady_clock::now();

    // Fetch external stylesheets in parallel right away (before initial render & inline scripts)
    load_external_stylesheets(gen);

    // Paint initial HTML + inline CSS immediately (progressive render!)
    rebuild_stylesheet_and_render(/*reset_scroll=*/true);
    auto t_initr1 = std::chrono::steady_clock::now();

    // Execute inline / fetch external scripts
    run_scripts(gen);
    auto t_scr1 = std::chrono::steady_clock::now();

    if (m_load_prof.active) {
        double parse_ms = std::chrono::duration<double, std::milli>(t_parse1 - t_doc0).count();
        double jsr_ms   = std::chrono::duration<double, std::milli>(t_jsr1 - t_jsr0).count();
        double ir_ms    = std::chrono::duration<double, std::milli>(t_initr1 - t_jsr1).count();
        double sc_ms    = std::chrono::duration<double, std::milli>(t_scr1 - t_initr1).count();
        std::fprintf(stderr,
            "[LOAD +%5.0fms] doc %d net=%.0fms html=%zuKB parse=%.0fms js_reset=%.0fms init_ren=%.0fms inline_js=%.0fms\n",
            m_load_prof.ms_since_nav(), resp.status, resp.elapsed_ms,
            (html.size() + 1023) / 1024, parse_ms, jsr_ms, ir_ms, sc_ms);
    }

    if (on_state_changed) on_state_changed();
}

void BrowserTab::rebuild_stylesheet_and_render(bool reset_scroll) {
    // Sync contenteditable DOM text without CSS selector parsing overhead
    std::function<void(DomNode *)> sync_ce = [&](DomNode *n) {
        if (!n) return;
        if (n->is_element()) {
            const std::string *ce = n->find_attr("contenteditable");
            if (ce && *ce == "true") {
                std::string value = n->text_content();
                std::string placeholder;
                if (DomNode *ph = n->query_selector(".cm-placeholder"))
                    placeholder = ph->text_content();
                if (placeholder.empty()) placeholder = n->get_attr("aria-placeholder");
                if (placeholder.empty()) placeholder = n->get_attr("placeholder");
                if (!placeholder.empty() && value == placeholder) value.clear();
                if (n->form_value != value || !n->form_value_dirty) {
                    n->form_value = value;
                    n->form_value_dirty = true;
                }
                return;
            }
        }
        for (auto &c : n->children) sync_ce(c.get());
    };
    sync_ce(m_doc.body());

    auto t_css0 = std::chrono::steady_clock::now();
    float vw = (m_scroll && m_scroll->width() > 64) ? (float)m_scroll->width() : 1080.0f;
    m_last_render_w = (int)vw;
    if (m_scroll && m_scroll->height() > 64) m_last_render_h = m_scroll->height();
    bool need_sheet = !m_sheet_valid || m_sheet_dark != m_dark || std::abs((int)vw - m_sheet_vw) > 12;
    if (m_doc.styles_dirty())
        load_external_stylesheets(m_gen);
    if (!need_sheet && m_doc.styles_dirty()) {
        std::string cur_inline = m_doc.collect_inline_styles();
        m_doc.clear_styles_dirty();
        if (cur_inline != m_sheet_inline_css) {
            m_sheet_inline_css = std::move(cur_inline);
            need_sheet = true;
        }
    }
    if (need_sheet) {
        if (m_doc.styles_dirty()) {
            m_sheet_inline_css = m_doc.collect_inline_styles();
            m_doc.clear_styles_dirty();
        }
        bool need_ext = !m_ext_sheet_valid || m_ext_sheet_dark != m_dark ||
                        std::abs((int)vw - m_ext_sheet_vw) > 12;
        if (need_ext) {
            m_ext_sheet_cache.clear();
            add_user_agent_styles(m_ext_sheet_cache, m_dark);
            for (const std::string &ext_css : m_external_css)
                parse_stylesheet(ext_css, m_ext_sheet_cache, vw, m_dark, 1);
            m_ext_sheet_valid = true;
            m_ext_sheet_vw = (int)vw;
            m_ext_sheet_dark = m_dark;
        }
        m_sheet = m_ext_sheet_cache;
        m_sheet.indexed = false;
        if (!m_sheet_inline_css.empty())
            parse_stylesheet(m_sheet_inline_css, m_sheet, vw, m_dark, 1);
        m_sheet.build_index();
        m_sheet_valid = true;
        m_sheet_vw = (int)vw;
        m_sheet_dark = m_dark;
    }
    auto t_css1 = std::chrono::steady_clock::now();

    // Tear down old subframe controllers before PageView destroys their container widgets
    m_subframes.clear();
    m_view->render(&m_doc, m_sheet, vw, m_dark);
    auto t_ren1 = std::chrono::steady_clock::now();
    if (reset_scroll && m_scroll)
        m_scroll->set_scroll(0.0f);
    m_render_dirty = false;
    m_doc.clear_dirty();
    if (on_request_layout) on_request_layout();
    auto t_lay1 = std::chrono::steady_clock::now();
    m_last_render_dur_ms = std::chrono::duration<double, std::milli>(t_lay1 - t_css0).count();
    if (m_load_prof.active && !m_load_prof.reported) {
        double css_ms = std::chrono::duration<double, std::milli>(t_css1 - t_css0).count();
        double ren_ms = std::chrono::duration<double, std::milli>(t_ren1 - t_css1).count();
        double lay_ms = std::chrono::duration<double, std::milli>(t_lay1 - t_ren1).count();
        m_load_prof.css_parse_ms += css_ms;
        m_load_prof.render_ms += ren_ms;
        m_load_prof.layout_ms += lay_ms;
        ++m_load_prof.renders;
        if (m_load_prof.ms_since_nav() < 20000.0 && (css_ms + ren_ms + lay_ms >= 35.0)) {
            std::fprintf(stderr,
                "[LOAD +%5.0fms] render #%d total=%.0fms (css=%.0fms ren=%.0fms[clr=%.0f sty=%.0f svg=%.0f calls=%d] lay=%.0fms)\n",
                m_load_prof.ms_since_nav(), m_load_prof.renders, css_ms + ren_ms + lay_ms,
                css_ms, ren_ms, m_view->last_clear_ms(), m_view->last_style_ms(),
                m_view->last_svg_ms(), m_view->last_style_calls(), lay_ms);
        }
    }

    if (m_perf.enabled) {
        double css_ms = std::chrono::duration<double, std::milli>(t_css1 - t_css0).count();
        double ren_ms = std::chrono::duration<double, std::milli>(t_ren1 - t_css1).count();
        double lay_ms = std::chrono::duration<double, std::milli>(t_lay1 - t_ren1).count();
        ++m_perf.renders;
        m_perf.css_parse_ms += css_ms;
        m_perf.page_render_ms += ren_ms;
        m_perf.layout_ms += lay_ms;
        if (css_ms > m_perf.css_parse_max_ms) m_perf.css_parse_max_ms = css_ms;
        if (ren_ms > m_perf.page_render_max_ms) m_perf.page_render_max_ms = ren_ms;
        if (lay_ms > m_perf.layout_max_ms) m_perf.layout_max_ms = lay_ms;
        m_perf.total_style_calls += m_view->last_style_calls();
        m_perf.total_style_cache_hits += m_view->last_style_cache_hits();
        m_perf.render_clear_ms += m_view->last_clear_ms();
        m_perf.render_style_ms += m_view->last_style_ms();
        m_perf.render_svg_ms += m_view->last_svg_ms();
        size_t dom_n = 0;
        std::function<void(const DomNode *)> cdom = [&](const DomNode *n) {
            if (!n) return;
            ++dom_n;
            for (const auto &c : n->children) cdom(c.get());
        };
        cdom(m_doc.root().get());
        if (dom_n > m_perf.peak_dom_nodes) m_perf.peak_dom_nodes = dom_n;
        size_t wid_n = 0;
        std::function<void(const Widget *)> cwid = [&](const Widget *w) {
            if (!w) return;
            ++wid_n;
            for (const Widget *c : w->children()) cwid(c);
        };
        cwid(m_view);
        if (wid_n > m_perf.peak_widgets) m_perf.peak_widgets = wid_n;
        double tot = css_ms + ren_ms + lay_ms;
        if (tot > 80.0) {
            fprintf(stderr, "[PERF] render #%d: total=%.1fms (css=%.1fms render=%.1fms layout=%.1fms) dom=%zu widgets=%zu\n",
                    m_perf.renders, tot, css_ms, ren_ms, lay_ms, dom_n, wid_n);
        }
    }
}

Widget *BrowserTab::create_iframe(Widget *parent, const IframeSpec &spec) {
    static constexpr int kMaxFrameDepth = 4;
    if (m_frame_depth >= kMaxFrameDepth || !parent)
        return nullptr;

    auto sub = std::make_unique<BrowserTab>(parent, m_net, m_nvg, m_dark, m_frame_depth + 1);
    BrowserTab *raw = sub.get();
#ifdef FT_HAVE_FFMPEG
    if (m_video_renderer) raw->set_video_renderer(m_video_renderer);
#endif
    raw->set_foreground(m_foreground.load(std::memory_order_relaxed));
    raw->m_root->set_min_size(Vector2i(spec.full_width ? 0 : spec.width, spec.height));
    raw->m_root->set_height_flex(SizeMode::Expanding);

    raw->on_request_layout = [this]() {
        if (on_request_layout) on_request_layout();
    };
    raw->on_hover_changed = [this](const std::string &u) {
        if (on_hover_changed) on_hover_changed(u);
    };
    raw->on_open_new_tab = [this](const std::string &u) {
        if (on_open_new_tab) on_open_new_tab(u);
    };
    raw->on_context_menu = [this](const ContextHit &hit) {
        if (on_context_menu) on_context_menu(hit);
    };
    raw->on_console_added = [this](const ConsoleEntry &e) {
        add_console(e.level, "[iframe] " + e.text);
    };

    m_subframes.push_back(std::move(sub));

    if (!spec.srcdoc.empty()) {
        raw->load_html_string(spec.srcdoc, m_url);
    } else if (!spec.src.empty()) {
        raw->navigate(spec.src, /*push_history=*/false);
    } else {
        raw->load_html_string("<!doctype html><html><body></body></html>", "about:blank");
    }
    return raw->root_widget();
}

void BrowserTab::load_external_stylesheets(uint64_t gen) {
    if (!m_net) return;
    auto urls = m_doc.collect_stylesheet_urls();
    if (urls.empty()) return;

    auto alive = m_alive;
    for (const std::string &u : urls) {
        // Cap external stylesheets to avoid runaway fetches
        if (m_external_css.size() >= 48) break;
        if (!m_fetched_css_urls.insert(u).second) continue;
        size_t idx = m_external_css.size();
        m_external_css.emplace_back();
        ++m_pending_css;

        NetRequest req;
        req.url = u;
        req.referer = m_url;
        req.timeout_sec = 10;
        req.max_bytes = 4u * 1024u * 1024u;
        std::string ucopy = u;
        m_net->fetch_async(std::move(req), [this, alive, gen, idx, ucopy](NetResponse r) mutable {
            nanogui::async([this, alive, gen, idx, ucopy, r = std::move(r)]() mutable {
                if (!alive || !alive->load() || gen != m_gen) return;
                if (m_pending_css > 0) --m_pending_css;
                add_net_log("CSS", ucopy, r);
                if (r.ok && r.status >= 200 && r.status < 300 && idx < m_external_css.size()) {
                    size_t css_kb = (r.body.size() + 1023) / 1024;
                    double net_ms = r.elapsed_ms;
                    m_external_css[idx] = std::move(r.body);
                    m_sheet_valid = false;
                    m_ext_sheet_valid = false;
                    if (m_load_prof.active && m_load_prof.ms_since_nav() < 20000.0) {
                        std::fprintf(stderr, "[LOAD +%5.0fms] css_net net=%.0fms %zuKB %.80s\n",
                                     m_load_prof.ms_since_nav(), net_ms, css_kb, ucopy.c_str());
                    }
                    rebuild_stylesheet_and_render(false);
                }
                if (on_state_changed) on_state_changed();
                maybe_report_load_profile();
            });
            glfwPostEmptyEvent();
        });
    }
}

void BrowserTab::run_scripts(uint64_t gen) {
    auto specs = m_doc.collect_scripts();
    if (specs.empty()) {
        finish_scripts_if_ready(gen);
        return;
    }
    if (specs.size() > 96) specs.resize(96);
    m_scripts.clear();
    m_scripts.reserve(specs.size());
    for (auto &s : specs) {
        if (s.node) m_ran_script_uids.insert(s.node->uid);
        PendingScript ps;
        ps.spec = std::move(s);
        ps.ready = ps.spec.src.empty();
        m_scripts.push_back(std::move(ps));
    }

    // Fetch external scripts in parallel, execute in document order as they complete
    auto alive = m_alive;
    for (size_t i = 0; i < m_scripts.size(); ++i) {
        if (!m_scripts[i].spec.src.empty()) {
            bool is_mod = m_scripts[i].spec.is_module;
            if (is_mod) {
                std::lock_guard<std::mutex> lk(m_mod_mtx);
                auto it = m_module_cache.find(m_scripts[i].spec.src);
                if (it != m_module_cache.end()) {
                    m_scripts[i].spec.code = it->second;
                    m_scripts[i].ready = true;
                    ++m_load_prof.mod_cache_hits;
                    continue;
                }
            }
            ++m_pending_js;
            NetRequest req;
            req.url = m_scripts[i].spec.src;
            req.referer = m_url;
            req.timeout_sec = 10;
            req.max_bytes = 4u * 1024u * 1024u;
            std::string ucopy = req.url;
            m_net->fetch_async(std::move(req), [this, alive, gen, i, ucopy, is_mod](NetResponse r) mutable {
                if (is_mod && r.ok && r.status >= 200 && r.status < 300 && !r.body.empty()) {
                    std::vector<std::string> next_urls;
                    {
                        std::lock_guard<std::mutex> lk(m_mod_mtx);
                        m_module_cache[ucopy] = r.body;
                        if (gen == m_gen.load() && m_mod_resolve_fn) {
                            for (const std::string &sp : extract_static_es_imports(r.body)) {
                                std::string u = m_mod_resolve_fn(ucopy, sp);
                                if (!u.empty() && (u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0))
                                    next_urls.push_back(std::move(u));
                            }
                        }
                    }
                    m_mod_cv.notify_all();
                    if (gen == m_gen.load()) {
                        for (const std::string &u : next_urls)
                            prefetch_module(gen, u, 1);
                    }
                }
                nanogui::async([this, alive, gen, i, ucopy, r = std::move(r)]() mutable {
                    if (!alive || !alive->load() || gen != m_gen) return;
                    --m_pending_js;
                    add_net_log("JS", ucopy, r);
                    if (i < m_scripts.size()) {
                        if (r.ok && r.status >= 200 && r.status < 300)
                            m_scripts[i].spec.code = std::move(r.body);
                        m_scripts[i].ready = true;
                    }
                    finish_scripts_if_ready(gen);
                });
                glfwPostEmptyEvent();
            });
        }
    }
    finish_scripts_if_ready(gen);
}

void BrowserTab::finish_scripts_if_ready(uint64_t gen) {
    if (gen != m_gen || !m_js) return;
    bool ran_any = false;
    for (auto &ps : m_scripts) {
        if (ps.executed) continue;
        if (!ps.ready) break; // preserve document order
        ps.executed = true;
        if (ps.spec.node) m_ran_script_uids.insert(ps.spec.node->uid);
        if (!ps.spec.code.empty()) {
            std::string fname = ps.spec.src.empty() ? m_doc.base_url() : ps.spec.src;
            auto tj0 = std::chrono::steady_clock::now();
            m_js->set_current_script(ps.spec.node);
            m_js->eval(ps.spec.code, fname, ps.spec.is_module);
            m_js->set_current_script(nullptr);
            if (m_load_prof.active && !m_load_prof.reported)
                m_load_prof.js_eval_ms += std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - tj0).count();
            ran_any = true;
        }
    }

    bool all_done = true;
    for (const auto &ps : m_scripts)
        if (!ps.executed) { all_done = false; break; }

    if (all_done && !m_lifecycle_fired) {
        m_lifecycle_fired = true;
        m_js->dispatch_lifecycle("DOMContentLoaded");
        m_js->dispatch_lifecycle("load");
        ran_any = true;
    }

    if (ran_any && (m_doc.dirty() || m_render_dirty)) {
        run_dynamic_scripts(gen);
        std::string t = m_doc.title();
        if (!t.empty()) m_title = t;
        rebuild_stylesheet_and_render(false);
        if (on_state_changed) on_state_changed();
    }
    schedule_timer_wakeup();
    maybe_report_load_profile();
}

void BrowserTab::run_dynamic_scripts(uint64_t gen) {
    if (gen != m_gen || !m_js) return;
    if (!m_doc.scripts_dirty()) return;
    m_doc.clear_scripts_dirty();
    auto specs = m_doc.collect_scripts();
    auto alive = m_alive;
    for (auto &s : specs) {
        if (!s.node || m_ran_script_uids.count(s.node->uid)) continue;
        m_ran_script_uids.insert(s.node->uid);
        if (s.src.empty()) {
            if (!s.code.empty()) {
                m_js->set_current_script(s.node);
                m_js->eval(s.code, "<dynamic-script>", s.is_module);
                m_js->set_current_script(nullptr);
            }
        } else {
            // Check if already prefetched or currently in-flight via <link rel="modulepreload">.
            // Always schedule async/module dynamic scripts on the next event-loop turn so they
            // never block early boot fetch() callbacks (e.g. activate.json -> settings.json)
            // or initial frame paint.
            std::string ucopy = s.src;
            bool is_mod = s.is_module;
            uint64_t node_uid = s.node->uid;
            auto eval_dynamic_mod = [this, alive, gen, ucopy, is_mod, node_uid](
                    bool ok, std::string body, double net_ms, bool from_cache) {
                nanogui::async([this, alive, gen, ucopy, is_mod, node_uid, ok,
                                body = std::move(body), net_ms, from_cache]() mutable {
                    if (!alive || !alive->load() || gen != m_gen) return;
                    if (m_pending_js > 0) --m_pending_js;
                    DomNode *script_node = m_doc.find_node(node_uid);
                    if (ok && !body.empty() && m_js) {
                        int mf0 = m_load_prof.mod_fetches, mh0 = m_load_prof.mod_cache_hits;
                        double mw0 = m_load_prof.mod_wait_ms;
                        auto tj0 = std::chrono::steady_clock::now();
                        m_js->set_current_script(script_node);
                        m_js->eval(body, ucopy, is_mod);
                        m_js->set_current_script(nullptr);
                        double ev_ms = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - tj0).count();
                        if (m_load_prof.active && !m_load_prof.reported) {
                            if (from_cache) ++m_load_prof.mod_cache_hits;
                            m_load_prof.js_eval_ms += ev_ms;
                        }
                        if (m_load_prof.active && m_load_prof.ms_since_nav() < 20000.0 && ev_ms >= 35.0) {
                            std::fprintf(stderr,
                                "[LOAD +%5.0fms] %s eval=%.0fms (net=%.0fms mod_wait=%.0fms fetches=%d hits=%d) %.80s\n",
                                m_load_prof.ms_since_nav(),
                                from_cache ? "script_eval_cached" : "script_eval",
                                ev_ms, net_ms,
                                m_load_prof.mod_wait_ms - mw0,
                                m_load_prof.mod_fetches - mf0, m_load_prof.mod_cache_hits - mh0,
                                ucopy.c_str());
                        }
                        if (script_node) m_js->dispatch_event(script_node, "load");
                        if (m_doc.dirty() || m_render_dirty) {
                            run_dynamic_scripts(gen);
                            rebuild_stylesheet_and_render(false);
                            if (on_state_changed) on_state_changed();
                        }
                        schedule_timer_wakeup();
                        maybe_report_load_profile();
                    } else if (m_js && script_node) {
                        m_js->dispatch_event(script_node, "error");
                        if (m_doc.dirty() || m_render_dirty) {
                            rebuild_stylesheet_and_render(false);
                            if (on_state_changed) on_state_changed();
                        }
                        schedule_timer_wakeup();
                        maybe_report_load_profile();
                    }
                });
                glfwPostEmptyEvent();
            };

            if (is_mod) {
                std::string prefetched;
                bool attached_inflight = false;
                {
                    std::lock_guard<std::mutex> lk(m_mod_mtx);
                    auto it = m_module_cache.find(ucopy);
                    if (it != m_module_cache.end()) {
                        prefetched = it->second;
                    } else if (m_mod_inflight.count(ucopy)) {
                        attached_inflight = true;
                        m_mod_waiters[ucopy].push_back(
                            [eval_dynamic_mod](bool ok, std::string body) mutable {
                                eval_dynamic_mod(ok, std::move(body), 0.0, true);
                            });
                    }
                }
                if (!prefetched.empty()) {
                    ++m_pending_js;
                    eval_dynamic_mod(true, std::move(prefetched), 0.0, true);
                    continue;
                }
                if (attached_inflight) {
                    ++m_pending_js;
                    continue;
                }
            }
            ++m_pending_js;
            NetRequest req;
            req.url = ucopy;
            req.referer = m_url;
            req.timeout_sec = 10;
            req.max_bytes = 4u * 1024u * 1024u;
            m_net->fetch_async(std::move(req), [this, alive, gen, ucopy, is_mod, eval_dynamic_mod](NetResponse r) mutable {
                if (is_mod && r.ok && r.status >= 200 && r.status < 300 && !r.body.empty()) {
                    std::vector<std::string> next_urls;
                    {
                        std::lock_guard<std::mutex> lk(m_mod_mtx);
                        m_module_cache[ucopy] = r.body;
                        if (gen == m_gen.load() && m_mod_resolve_fn) {
                            bool want_dyn = (r.body.size() <= 131072u);
                            for (const std::string &sp : extract_static_es_imports(r.body, want_dyn)) {
                                std::string u = m_mod_resolve_fn(ucopy, sp);
                                if (!u.empty() && (u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0))
                                    next_urls.push_back(std::move(u));
                            }
                        }
                    }
                    m_mod_cv.notify_all();
                    if (gen == m_gen.load()) {
                        for (const std::string &u : next_urls)
                            prefetch_module(gen, u, 1);
                    }
                }
                bool ok = (r.ok && r.status >= 200 && r.status < 300 && !r.body.empty());
                double net_ms = r.elapsed_ms;
                std::string body = ok ? std::move(r.body) : std::string{};
                nanogui::async([this, alive, gen, ucopy, r_log = std::move(r)]() mutable {
                    if (!alive || !alive->load() || gen != m_gen) return;
                    add_net_log("JS", ucopy, r_log);
                });
                eval_dynamic_mod(ok, std::move(body), net_ms, false);
            });
        }
    }
}

int BrowserTab::decode_image_texture(const std::string &key, const std::string &bytes) {
    if (!m_nvg || bytes.empty()) return 0;

    // 1. Standard formats via stb_image (PNG, JPEG, GIF, BMP, TGA)
    int id = nvgCreateImageMem(m_nvg, NVG_IMAGE_PREMULTIPLIED,
                               (unsigned char *)bytes.data(), (int)bytes.size());

#ifdef FT_HAVE_WEBP
    // 2. WebP via libwebp
    if (id <= 0 && bytes.size() >= 12 &&
        bytes.compare(0, 4, "RIFF") == 0 && bytes.compare(8, 4, "WEBP") == 0) {
        int w = 0, h = 0;
        uint8_t *rgba = WebPDecodeRGBA((const uint8_t *)bytes.data(), bytes.size(), &w, &h);
        if (rgba && w > 0 && h > 0) {
            id = nvgCreateImageRGBA(m_nvg, w, h, 0, rgba);
        }
        if (rgba) WebPFree(rgba);
    }
#endif

    // 3. SVG via pagemade's in-tree XML + SVG importer rasterized in NanoVG
    if (id <= 0 && is_svg_bytes((const uint8_t *)bytes.data(), bytes.size())) {
        bool tint = false;
        float tr = 0.f, tg = 0.f, tb = 0.f, ta = 1.f;
        if (key.rfind("mask:#", 0) == 0 && key.size() > 15 && key[14] == '|') {
            unsigned r = 0, g = 0, b = 0, a = 255;
            if (std::sscanf(key.c_str() + 6, "%02x%02x%02x%02x", &r, &g, &b, &a) == 4) {
                tint = true;
                tr = r / 255.f; tg = g / 255.f; tb = b / 255.f; ta = a / 255.f;
            }
        }
        id = decode_svg_to_nvg(m_nvg, (const uint8_t *)bytes.data(), bytes.size(),
                               nullptr, nullptr, tint, tr, tg, tb, ta);
    }

#ifdef FT_HAVE_HEIF
    // 3. AVIF / HEIC via libheif
    if (id <= 0) {
        std::vector<uint8_t> rgba;
        int w = 0, h = 0;
        if (nmail_heif_decode_rgba((const uint8_t *)bytes.data(), bytes.size(), rgba, w, h))
            id = nvgCreateImageRGBA(m_nvg, w, h, 0, rgba.data());
    }
#endif

    if (id > 0) m_img_tex[key] = id;
    return id;
}

ImageInfo BrowserTab::resolve_image(const std::string &raw_key) {
    auto make_info = [&](int id) {
        ImageInfo info;
        if (id > 0 && m_nvg) {
            int w = 0, h = 0;
            nvgImageSize(m_nvg, id, &w, &h);
            info.id = id;
            info.w = (float)w;
            info.h = (float)h;
        }
        return info;
    };

    auto it = m_img_tex.find(raw_key);
    if (it != m_img_tex.end()) return make_info(it->second);
    if (m_img_failed.count(raw_key)) return ImageInfo{};

    if (raw_key.rfind("svg:", 0) == 0) {
        int id = decode_image_texture(raw_key, raw_key.substr(4));
        if (id > 0) m_img_tex[raw_key] = id;
        else m_img_failed.insert(raw_key);
        return make_info(id);
    }

    // Unwrap optional "mask:#rrggbbaa|<url>" key for CSS mask-image tinting
    std::string abs_url = raw_key;
    if (raw_key.rfind("mask:#", 0) == 0 && raw_key.size() > 15 && raw_key[14] == '|')
        abs_url = raw_key.substr(15);

    if (abs_url.rfind("data:", 0) == 0) {
        std::string bytes;
        if (decode_data_url(abs_url, bytes))
            return make_info(decode_image_texture(raw_key, bytes));
        return ImageInfo{};
    }

    auto bit = m_img_bytes.find(abs_url);
    if (bit != m_img_bytes.end()) {
        int id = decode_image_texture(raw_key, bit->second);
        if (id <= 0) m_img_failed.insert(abs_url);
        return make_info(id);
    }

    if (m_img_failed.count(abs_url) || m_img_inflight.count(abs_url))
        return ImageInfo{};

    if (abs_url.rfind("http://", 0) == 0 || abs_url.rfind("https://", 0) == 0 ||
        abs_url.rfind("file://", 0) == 0) {
        m_img_inflight.insert(abs_url);
        uint64_t gen = m_gen;
        auto alive = m_alive;
        NetRequest req;
        req.url = abs_url;
        req.referer = m_url;
        req.timeout_sec = 15;
        req.max_bytes = 16u * 1024u * 1024u;
        m_net->fetch_async(std::move(req), [this, alive, gen, abs_url](NetResponse r) mutable {
            nanogui::async([this, alive, gen, abs_url, r = std::move(r)]() mutable {
                if (!alive || !alive->load() || gen != m_gen) return;
                m_img_inflight.erase(abs_url);
                add_net_log("IMG", abs_url, r);
                if (r.ok && r.status >= 200 && r.status < 300 && !r.body.empty()) {
                    m_img_bytes[abs_url] = std::move(r.body);
                    int tex_id = decode_image_texture(abs_url, m_img_bytes[abs_url]);
                    int iw = 0, ih = 0;
                    if (tex_id > 0 && m_nvg)
                        nvgImageSize(m_nvg, tex_id, &iw, &ih);
                    if (tex_id <= 0) m_img_failed.insert(abs_url);
                    if (m_view->bind_loaded_images() > 0 && on_request_layout)
                        on_request_layout();
                    notify_img_loaded(abs_url, iw, ih, tex_id > 0);
                } else {
                    m_img_failed.insert(abs_url);
                    notify_img_loaded(abs_url, 0, 0, false);
                }
            });
            glfwPostEmptyEvent();
        });
    }
    return ImageInfo{};
}

void BrowserTab::notify_img_loaded(const std::string &abs_url, int w, int h, bool ok) {
    if (!m_js || !m_doc.root()) return;
    std::string base = m_doc.base_url();
    std::vector<DomNode *> targets;
    std::function<void(DomNode *)> gather = [&](DomNode *n) {
        if (!n) return;
        if (n->is_element() && n->tag == "img") {
            std::string raw = n->get_attr("src");
            if (!raw.empty() && resolve_url(base, raw) == abs_url &&
                n->img_notified_src != abs_url) {
                n->img_notified_src = abs_url;
                n->img_complete = true;
                n->img_natural_w = ok ? w : 0;
                n->img_natural_h = ok ? h : 0;
                targets.push_back(n);
            }
        }
        for (auto &c : n->children) gather(c.get());
    };
    gather(m_doc.root().get());
    if (targets.empty()) return;
    const char *ev_name = ok ? "load" : "error";
    for (DomNode *img : targets)
        m_js->dispatch_event(img, ev_name);
    if (m_doc.dirty() || m_render_dirty) {
        rebuild_stylesheet_and_render(false);
        if (on_request_layout) on_request_layout();
    }
    schedule_timer_wakeup();
}

void BrowserTab::handle_form_submit(const FormSubmission &sub) {
    std::string encoded;
    for (size_t i = 0; i < sub.fields.size(); ++i) {
        if (i > 0) encoded += '&';
        encoded += url_encode_component(sub.fields[i].first) + "=" +
                   url_encode_component(sub.fields[i].second);
    }
    if (sub.method == "POST") {
        navigate_post(sub.action_url, encoded, "application/x-www-form-urlencoded");
    } else {
        std::string target = sub.action_url;
        if (!encoded.empty()) {
            size_t hash = target.find('#');
            std::string frag;
            if (hash != std::string::npos) {
                frag = target.substr(hash);
                target.resize(hash);
            }
            target += (target.find('?') == std::string::npos ? "?" : "&") + encoded + frag;
        }
        navigate(target, true);
    }
}

void BrowserTab::add_console(ConsoleLevel lvl, const std::string &msg) {
    ConsoleEntry e{ lvl, msg };
    m_console.push_back(e);
    if (m_console.size() > 500)
        m_console.erase(m_console.begin());
    if (on_console_added) on_console_added(e);
}

void BrowserTab::add_net_log(const std::string &kind, const std::string &url, const NetResponse &r) {
    size_t sz = r.received_bytes > 0 ? r.received_bytes : r.body.size();
    static const bool kDbgNet = (std::getenv("FT_DEBUG_NET") != nullptr);
    if (kDbgNet) {
        fprintf(stderr, "[net] %-5s %3d (%zu B, %.0fms) %s%s\n",
                kind.c_str(), r.status, sz, r.elapsed_ms, url.c_str(),
                r.ok ? "" : (" ERR=" + r.error).c_str());
    }
    m_net_log.push_back(NetLogEntry{ kind, url, r.status, sz, r.elapsed_ms, r.ok });
    if (m_net_log.size() > 200)
        m_net_log.erase(m_net_log.begin());
}

void BrowserTab::abort_all_fetches() {
    for (auto &kv : m_fetch_aborts)
        if (kv.second) kv.second->store(true);
    m_fetch_aborts.clear();
    m_stream_bufs.clear();
}

void BrowserTab::drain_stream_chunks(bool allow_render) {
    if (m_in_modal_dialog || !m_js || m_stream_bufs.empty()) return;
    auto now = std::chrono::steady_clock::now();
    auto coalesce = std::chrono::milliseconds(m_stream_coalesce_ms.load(std::memory_order_relaxed));
    struct ReadyChunk {
        uint64_t fid;
        std::shared_ptr<StreamChunkBuf> buf;
        std::string data;
    };
    std::vector<ReadyChunk> ready;
    for (auto &kv : m_stream_bufs) {
        auto &buf = kv.second;
        if (!buf) continue;
        std::lock_guard<std::mutex> lk(buf->mtx);
        if (!buf->headers_delivered) continue;
        if (buf->pending.empty()) { buf->scheduled = false; continue; }
        if (buf->gen != m_gen) { buf->pending.clear(); buf->scheduled = false; continue; }
        if (buf->last_deliver.time_since_epoch().count() == 0 ||
            (now - buf->last_deliver) >= coalesce) {
            std::string batch;
            batch.swap(buf->pending);
            buf->scheduled = false;
            ready.push_back(ReadyChunk{ buf->fid, buf, std::move(batch) });
        } else {
            arm_wakeup_at(buf->last_deliver + coalesce);
        }
    }
    if (ready.empty()) return;
    for (auto &item : ready) {
        auto t0 = std::chrono::steady_clock::now();
        m_js->deliver_fetch_chunk(item.fid, item.data.data(), item.data.size());
        auto t1 = std::chrono::steady_clock::now();
        double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        m_last_chunk_dur_ms = ms;
        int next_win = std::clamp((int)std::lround(std::max(33.0, ms * 0.9)), 33, 120);
        m_stream_coalesce_ms.store(next_win, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(item.buf->mtx);
            item.buf->last_deliver = t1;
        }
        if (m_perf.enabled) {
            ++m_perf.chunks;
            m_perf.js_chunk_ms += ms;
            if (ms > m_perf.js_chunk_max_ms) m_perf.js_chunk_max_ms = ms;
        }
    }
    if (allow_render && (m_doc.dirty() || m_render_dirty))
        flush_render_if_dirty(/*force=*/false);
    if (allow_render)
        schedule_timer_wakeup();
}

void BrowserTab::request_deferred_render(bool immediate) {
    m_render_dirty = true;
    if (immediate) m_force_next_render = true;
    request_tick();
}

void BrowserTab::flush_render_if_dirty(bool force) {
    if (m_in_modal_dialog) return;
    if (!m_doc.dirty() && !m_render_dirty) return;
    auto now = std::chrono::steady_clock::now();

    // Avoid rebuilding the NanoGUI widget tree mid-click while the primary mouse
    // button is pressed (e.g. clicking Send while blurring the composer, or clicking
    // Stop during rapid SSE token streaming). Capped so scrollbar drags still paint.
    if (Screen *scr = m_root ? m_root->screen() : nullptr) {
        if (GLFWwindow *gw = scr->glfw_window()) {
            bool lmb_down = glfwGetMouseButton(gw, GLFW_MOUSE_BUTTON_LEFT) == GLFW_PRESS;
            if (lmb_down) {
                auto elapsed = (m_last_render_time.time_since_epoch().count() != 0)
                    ? std::chrono::duration_cast<std::chrono::milliseconds>(now - m_last_render_time).count()
                    : 0;
                if (elapsed < 400) {
                    arm_wakeup_at(now + std::chrono::milliseconds(16));
                    return;
                }
            }
        }
    }

    if (!force && m_last_render_time.time_since_epoch().count() != 0) {
        int min_gap_ms = std::clamp((int)std::lround(std::max(33.0, m_last_render_dur_ms * 1.5)), 33, 200);
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_last_render_time).count();
        if (elapsed < min_gap_ms) {
            arm_wakeup_at(m_last_render_time + std::chrono::milliseconds(min_gap_ms));
            return;
        }
    }
    run_dynamic_scripts(m_gen);
    std::string t = m_doc.title();
    if (!t.empty()) m_title = t;
    rebuild_stylesheet_and_render(false);
    m_last_render_time = std::chrono::steady_clock::now();
    if (on_state_changed) on_state_changed();
}

void BrowserTab::eval_console(const std::string &code) {
    if (!m_js || code.empty()) return;
    add_console(ConsoleLevel::Info, "> " + code);
    JsEvalResult r = m_js->eval(code, "<console>");
    if (r.ok && !r.value.empty())
        add_console(ConsoleLevel::Log, "<- " + r.value);
    if (m_doc.dirty() || m_render_dirty) {
        std::string t = m_doc.title();
        if (!t.empty()) m_title = t;
        rebuild_stylesheet_and_render(false);
        if (on_state_changed) on_state_changed();
    }
    schedule_timer_wakeup();
}

void BrowserTab::clear_console() {
    m_console.clear();
}

void BrowserTab::save_image_to_file(const std::string &img_url, const std::string &dest_path) {
    if (img_url.empty() || dest_path.empty()) return;
    auto write_bytes = [this, dest_path](const std::string &bytes) {
        std::ofstream out(dest_path, std::ios::binary | std::ios::trunc);
        if (out && out.write(bytes.data(), (std::streamsize)bytes.size())) {
            m_status = "Saved image to " + dest_path;
        } else {
            m_status = "Failed to save image to " + dest_path;
        }
        if (on_state_changed) on_state_changed();
    };

    // 1. Check in-memory cache first
    auto it = m_img_bytes.find(img_url);
    if (it != m_img_bytes.end() && !it->second.empty()) {
        write_bytes(it->second);
        return;
    }
    // 2. Decode data: URI
    if (img_url.rfind("data:", 0) == 0) {
        std::string bytes;
        if (decode_data_url(img_url, bytes)) {
            write_bytes(bytes);
            return;
        }
    }
    // 3. Fetch asynchronously and write
    m_status = "Downloading image...";
    if (on_state_changed) on_state_changed();
    auto alive = m_alive;
    NetRequest req;
    req.url = img_url;
    req.referer = m_url;
    m_net->fetch_async(std::move(req), [this, alive, dest_path](NetResponse r) mutable {
        nanogui::async([this, alive, dest_path, r = std::move(r)]() mutable {
            if (!alive || !alive->load()) return;
            if (!r.ok || r.body.empty()) {
                m_status = "Image download failed: " + r.error;
            } else {
                std::ofstream out(dest_path, std::ios::binary | std::ios::trunc);
                if (out && out.write(r.body.data(), (std::streamsize)r.body.size()))
                    m_status = "Saved image to " + dest_path;
                else
                    m_status = "Failed to write " + dest_path;
            }
            if (on_state_changed) on_state_changed();
        });
        glfwPostEmptyEvent();
    });
}

void BrowserTab::set_perf_enabled(bool en) {
    m_perf.enabled = en;
    if (m_js) {
        m_js->set_perf_enabled(en);
        if (en) m_js->reset_perf_stats();
    }
}

void BrowserTab::set_foreground(bool foreground) {
    if (m_foreground.exchange(foreground, std::memory_order_relaxed) == foreground)
        return;
    for (auto &sf : m_subframes)
        sf->set_foreground(foreground);
}

bool BrowserTab::defer_background_tick() {
    if (m_foreground.load(std::memory_order_relaxed)) return false;
    auto now = std::chrono::steady_clock::now();
    int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        now.time_since_epoch()).count();
    int64_t next_ms = m_background_tick_after_ms.load(std::memory_order_relaxed);
    if (next_ms <= now_ms) return false;
    arm_wakeup_at(std::chrono::steady_clock::time_point(std::chrono::milliseconds(next_ms)));
    return true;
}

void BrowserTab::request_tick() {
    if (defer_background_tick()) return;
    if (!m_tick_queued.exchange(true)) {
        auto alive = m_alive;
        nanogui::async([this, alive]() {
            if (!alive || !alive->load()) return;
            m_ticked_in_async = true;
            tick();
        });
        glfwPostEmptyEvent();
    }
}

void BrowserTab::tick() {
    if (m_in_modal_dialog) return;
    if (defer_background_tick()) {
        m_tick_queued.store(false);
        return;
    }
    auto tick_start = std::chrono::steady_clock::now();
    int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        tick_start.time_since_epoch()).count();
    m_background_tick_after_ms.store(now_ms + 1000, std::memory_order_relaxed);
    auto elapsed_ms = [&]() {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tick_start).count();
    };

    // Phase 1: deliver at most one coalesced stream chunk batch per active stream
    drain_stream_chunks(/*allow_render=*/false);
    pump_media_events();
    // Re-evaluate JS matchMedia/resize + CSS @media queries if viewport size changed
    if (m_scroll && m_scroll->width() > 64 && !m_url.empty() &&
        m_last_render_w > 0 &&
        (std::abs(m_scroll->width() - m_last_render_w) > 12 ||
         (m_last_render_h > 0 && std::abs(m_scroll->height() - m_last_render_h) > 12))) {
        if (m_js) m_js->notify_viewport_changed();
        rebuild_stylesheet_and_render(false);
        m_last_render_time = std::chrono::steady_clock::now();
    }

    // Frame-budgeted phase splitting: if Phase 1 already took >= 16ms, yield to
    // draw_all() + glfwPollEvents() before running Phase 2 (timers/rAF) and Phase 3
    // (PageView::render) so heavy JS chunks, rAF callbacks, and DOM renders never
    // stack into a single >200ms UI stall.
    bool yielded = false;
    if (m_js) {
        if (elapsed_ms() >= 16.0 && !m_force_next_render) {
            yielded = true;
        } else {
            auto t0 = std::chrono::steady_clock::now();
            m_js->tick_timers();
            m_js->pump_microtasks();
            double tick_ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - t0).count();
            if (m_load_prof.active && m_load_prof.ms_since_nav() < 20000.0 && tick_ms >= 50.0) {
                std::fprintf(stderr, "[LOAD +%5.0fms] js_tick %.0fms\n",
                             m_load_prof.ms_since_nav(), tick_ms);
            }
            if (m_perf.enabled) {
                double ms = tick_ms;
                ++m_perf.ticks;
                m_perf.js_tick_ms += ms;
                if (ms > m_perf.js_tick_max_ms) m_perf.js_tick_max_ms = ms;
                if (ms > 80.0)
                    fprintf(stderr, "[PERF] js tick #%d: %.1fms\n", m_perf.ticks, ms);
            }
            if (m_doc.dirty() || m_render_dirty) {
                if (!m_force_next_render && elapsed_ms() >= 20.0) {
                    yielded = true;
                } else {
                    bool force = m_force_next_render;
                    m_force_next_render = false;
                    flush_render_if_dirty(force);
                }
            }
        }
    }
    // Release single-flight gate AFTER this frame's work completes so background threads
    // never flood nanogui::m_async_functions with stacked ticks in a single mainloop pass.
    m_tick_queued.store(false);
    if (m_js) {
        if (yielded) {
            request_tick();
        } else {
            schedule_timer_wakeup();
            if (!m_stream_bufs.empty()) {
                auto now = std::chrono::steady_clock::now();
                auto coalesce = std::chrono::milliseconds(m_stream_coalesce_ms.load(std::memory_order_relaxed));
                bool need_now = false;
                for (auto &kv : m_stream_bufs) {
                    auto &buf = kv.second;
                    if (!buf) continue;
                    std::lock_guard<std::mutex> lk(buf->mtx);
                    if (!buf->headers_delivered || buf->pending.empty()) continue;
                    if (buf->last_deliver.time_since_epoch().count() == 0 ||
                        (now - buf->last_deliver) >= coalesce) {
                        need_now = true;
                    } else {
                        arm_wakeup_at(buf->last_deliver + coalesce);
                    }
                }
                if (need_now) request_tick();
            }
        }
    }
    for (auto &sf : m_subframes)
        sf->tick();
    maybe_report_load_profile();
}

int BrowserTab::next_timer_ms() const {
    return m_js ? m_js->next_timer_ms() : -1;
}

bool BrowserTab::dispatch_key_event(const std::string &type, const std::string &key,
                                    bool shift, bool ctrl, bool meta, bool alt) {
    if (!m_js) return false;
    bool prevented = m_js->dispatch_key_event(nullptr, type, key, shift, ctrl, meta, alt);
    if (m_doc.dirty() || m_render_dirty)
        request_deferred_render(/*immediate=*/true);
    schedule_timer_wakeup();
    return prevented;
}

bool BrowserTab::click_selector(const std::string &css_selector) {
    if (!m_js || css_selector.empty()) return false;
    DomNode *el = m_doc.query_selector(css_selector);
    if (!el) return false;
    float cx = el->has_layout_rect ? (el->layout_x + el->layout_w * 0.5f) : 100.0f;
    float cy = el->has_layout_rect ? (el->layout_y + el->layout_h * 0.5f) : 100.0f;
    m_js->dispatch_pointer_event(el, "pointerdown", cx, cy, 0, 1, 1);
    m_js->dispatch_pointer_event(el, "mousedown",   cx, cy, 0, 1, 1);
    m_js->dispatch_pointer_event(el, "pointerup",   cx, cy, 0, 0, 1);
    m_js->dispatch_pointer_event(el, "mouseup",     cx, cy, 0, 0, 1);
    m_js->dispatch_pointer_event(el, "click",       cx, cy, 0, 0, 1);
    if (m_doc.dirty() || m_render_dirty)
        request_deferred_render(/*immediate=*/true);
    schedule_timer_wakeup();
    return true;
}

bool BrowserTab::has_selector(const std::string &css_selector) const {
    return m_doc.query_selector(css_selector) != nullptr;
}

bool BrowserTab::submit_chat_prompt(const std::string &prompt) {
    if (!m_js) return false;
    DomNode *ce = m_doc.query_selector("[contenteditable='true']");
    if (!ce) return false;
    m_js->sync_contenteditable(ce, prompt);
    // On narrow (<768px) viewports Llama Chat defaults sendOnEnter=false (Ctrl+Enter or click Send)
    bool use_ctrl = (m_scroll && m_scroll->width() > 64 && m_scroll->width() < 768);
    m_js->dispatch_key_event(ce, "keydown", "Enter", false, use_ctrl, false, false);
    if (m_doc.dirty() || m_render_dirty)
        request_deferred_render(/*immediate=*/true);
    schedule_timer_wakeup();
    return true;
}

bool BrowserTab::has_pending_work() const {
    if (m_loading || m_pending_css > 0 || m_pending_js > 0 || m_pending_fetch > 0 ||
        !m_img_inflight.empty() || m_render_dirty || m_doc.dirty())
        return true;
    if (m_js) {
        int next_ms = m_js->next_timer_ms();
        if (next_ms >= 0 && next_ms <= 120) return true;
    }
    for (const auto &sf : m_subframes)
        if (sf->has_pending_work()) return true;
    return false;
}

void BrowserTab::stop_wakeup_thread() {
    {
        std::lock_guard<std::mutex> lk(m_wakeup_mtx);
        m_wakeup_stop = true;
        m_wakeup_has_target = false;
    }
    m_wakeup_cv.notify_all();
    if (m_wakeup_thread.joinable())
        m_wakeup_thread.join();
}

void BrowserTab::arm_wakeup_at(std::chrono::steady_clock::time_point target) {
    std::lock_guard<std::mutex> lk(m_wakeup_mtx);
    if (!m_wakeup_thread.joinable()) {
        m_wakeup_stop = false;
        m_wakeup_thread = std::thread([this]() {
            std::unique_lock<std::mutex> ulk(m_wakeup_mtx);
            while (!m_wakeup_stop) {
                if (!m_wakeup_has_target) {
                    m_wakeup_cv.wait(ulk, [this]() { return m_wakeup_stop || m_wakeup_has_target; });
                    continue;
                }
                auto tgt = m_wakeup_target;
                if (m_wakeup_cv.wait_until(ulk, tgt, [this, tgt]() {
                        return m_wakeup_stop || !m_wakeup_has_target || m_wakeup_target < tgt;
                    })) {
                    continue;
                }
                m_wakeup_has_target = false;
                ulk.unlock();
                if (m_alive && m_alive->load())
                    request_tick();
                ulk.lock();
            }
        });
    }
    if (!m_wakeup_has_target || target < m_wakeup_target) {
        m_wakeup_target = target;
        m_wakeup_has_target = true;
        m_wakeup_cv.notify_one();
    }
}

void BrowserTab::schedule_timer_wakeup() {
    int ms = next_timer_ms();
    if (ms < 0) return;
    if (ms == 0) {
        request_tick();
        return;
    }

    int wait_ms = std::clamp(ms, 1, 1000);
    arm_wakeup_at(std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms));
}

} // namespace ft
