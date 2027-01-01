/*
 * fourty-two/main.cpp — Entry point for the Fourty-Two web browser.
 *
 * Usage:
 *   fourty-two [url | file.html]
 *   fourty-two --screenshot out.png [url]
 *   fourty-two --headless-test
 */
#include "browser_app.h"
#include "css.h"
#include "dom.h"
#include "js_engine.h"
#include "media_player.h"
#include "net.h"
#include "page_view.h"
#include "url.h"

#include "plugin/svg_place.h"
#include "vector.h"

#include <nanogui/nanogui.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

namespace {

int run_headless_self_test() {
    int fails = 0;
    auto check = [&](bool cond, const char *name) {
        if (!cond) {
            fprintf(stderr, "[FAIL] %s\n", name);
            ++fails;
        } else {
            printf("[PASS] %s\n", name);
        }
    };

    // 1. URL parsing & resolution
    ft::Url u;
    check(ft::parse_url("https://example.com:8443/a/b/c?x=1#top", u), "parse_url basic");
    check(u.scheme == "https" && u.host == "example.com" && u.port == 8443 &&
          u.path == "/a/b/c" && u.query == "x=1" && u.fragment == "top", "parse_url fields");
    check(ft::resolve_url("https://example.com/a/b/page.html", "../img/logo.png") ==
          "https://example.com/a/img/logo.png", "resolve_url dot segments");
    check(ft::resolve_url("https://example.com/a/b", "//cdn.example.net/app.css") ==
          "https://cdn.example.net/app.css", "resolve_url protocol-relative");
    check(ft::normalize_user_url("news.ycombinator.com") == "https://news.ycombinator.com",
          "normalize_user_url domain");

    // 2. Mutable DOM + CSS cascade + var()
    ft::NetResponse test_page;
    check(ft::NetClient::builtin_page("about:test", test_page), "builtin about:test");
    ft::DomDocument doc;
    doc.url = "about:test";
    check(doc.parse_html(test_page.body), "DomDocument::parse_html");
    check(doc.title() == "Fourty-Two — Engine Test", "DomDocument::title");

    ft::Stylesheet sheet;
    ft::add_user_agent_styles(sheet, false);
    ft::parse_stylesheet(doc.collect_inline_styles(), sheet, 1024.f, false, 1);

    ft::DomNode *counter = doc.get_element_by_id("counter");
    check(counter != nullptr && counter->text_content() == "Count: 0", "getElementById");

    ft::ComputedStyle root_cs;
    root_cs.text.fontSize = ft::kBaseFontPx;
    ft::ComputedStyle html_cs = ft::compute_style(doc.document_element(), root_cs, sheet, 1024.f, false, doc.url);
    ft::ComputedStyle body_cs = ft::compute_style(doc.body(), html_cs, sheet, 1024.f, false, doc.url);
    ft::ComputedStyle pill_cs = ft::compute_style(counter, body_cs, sheet, 1024.f, false, doc.url);
    check(html_cs.get_var("--accent") == "#2563eb", "CSS :root custom property");
    check(pill_cs.background_color.b > 0.8f && pill_cs.background_color.a > 0.9f, "CSS var(--accent) resolution");

    // 3. QuickJS-NG engine: scripts, DOM mutations, events, preventDefault, Promises, timers
    auto js = ft::create_quickjs_engine();
    std::vector<std::string> logs;
    ft::JsHostCallbacks cb;
    cb.on_console = [&](ft::ConsoleLevel, const std::string &s) { logs.push_back(s); };
    js->set_callbacks(cb);
    js->reset(&doc);
#ifdef FT_DEBUG_EVENTS
    for (const auto &log : logs) fprintf(stderr, "[init] %s\n", log.c_str());
#endif

    auto scripts = doc.collect_scripts();
    check(!scripts.empty(), "collect_scripts found inline script");
    for (const auto &sc : scripts) {
        auto r = js->eval(sc.code, "<about:test>");
        check(r.ok, "QuickJS-NG eval about:test script");
    }

    // Promise microtask should have resolved immediately
    ft::DomNode *p_out = doc.get_element_by_id("promise-out");
    check(p_out && p_out->text_content() == "Promise resolved cleanly: 42", "QuickJS-NG Promise microtask");

    // Click #inc-btn twice
    ft::DomNode *inc_btn = doc.get_element_by_id("inc-btn");
    js->dispatch_event(inc_btn, "click");
    js->dispatch_event(inc_btn, "click");
    check(counter->text_content() == "Count: 2", "DOM click listener mutates textContent");

    // Click #add-btn -> appends <li>
    ft::DomNode *add_btn = doc.get_element_by_id("add-btn");
    js->dispatch_event(add_btn, "click");
    auto lis = doc.query_selector_all("#items li");
    check(lis.size() == 2, "DOM createElement + appendChild + querySelectorAll");

    // Click #style-btn -> mutates element.style.backgroundColor via Proxy
    ft::DomNode *style_btn = doc.get_element_by_id("style-btn");
    js->dispatch_event(style_btn, "click");
    check(counter->get_inline_style("background-color") == "#dc2626", "element.style Proxy mutation");

    // Submit form -> preventDefault + reads input.value & checkbox.checked
    ft::DomNode *form = doc.get_element_by_id("demo-form");
    bool prevented = js->dispatch_event(form, "submit");
    ft::DomNode *greet = doc.get_element_by_id("greet-out");
    check(prevented, "form submit event.preventDefault()");
    check(greet && greet->text_content().find("Arthur Dent") != std::string::npos, "form input.value read in JS");

    // Timer fires after 260ms
    std::this_thread::sleep_for(std::chrono::milliseconds(270));
    check(js->tick_timers(), "setTimeout fires on tick_timers()");
    ft::DomNode *t_out = doc.get_element_by_id("timer-out");
    check(t_out && t_out->text_content() == "setTimeout(250ms) fired!", "setTimeout DOM update");

    // 4. Iframe element + srcdoc parsing & JS dynamic iframe creation
    ft::DomNode *iframe_el = doc.get_element_by_id("demo-frame");
    check(iframe_el != nullptr && iframe_el->tag == "iframe" &&
          iframe_el->get_attr("srcdoc").find("Hello from inside an") != std::string::npos,
          "iframe srcdoc attribute parsed");
    auto dyn_res = js->eval(
        "var f = document.createElement('iframe');"
        "f.id = 'dyn-frame';"
        "f.src = 'https://example.com/embed';"
        "f.srcdoc = '<p>Dynamic frame</p>';"
        "document.body.appendChild(f);"
        "f.srcdoc;",
        "<iframe-test>");
    check(dyn_res.ok && dyn_res.value == "<p>Dynamic frame</p>", "JS createElement('iframe') + srcdoc");
    ft::DomNode *dyn_frame = doc.get_element_by_id("dyn-frame");
    check(dyn_frame != nullptr && dyn_frame->get_attr("src") == "https://example.com/embed",
          "JS dynamic iframe appended to DOM");

    auto intl_res = js->eval(
        "new Intl.NumberFormat(undefined, { minimumFractionDigits: 2, maximumFractionDigits: 2 }).format(12.5)",
        "<intl-test>");
    if (!intl_res.ok) fprintf(stderr, "Intl test error: %s\n", intl_res.error.c_str());
    check(intl_res.ok && intl_res.value == "12.50", "Intl.NumberFormat");

    auto animation_res = js->eval("document.body.animate().playState", "<animation-test>");
    if (!animation_res.ok) fprintf(stderr, "Animation test error: %s\n", animation_res.error.c_str());
    check(animation_res.ok && animation_res.value == "finished", "Element.animate");

    auto ce_init = js->eval(
        "var ceSync = document.createElement('div');"
        "ceSync.setAttribute('contenteditable', 'true');"
        "ceSync.cmTile = { root: { view: {"
        "  state: { doc: { toString() { return ''; } } },"
        "  dispatch(change) { this.synced = change.changes.insert; }"
        "} } };"
        "document.body.appendChild(ceSync);",
        "<contenteditable-test>");
    check(ce_init.ok, "contenteditable test setup");
    ft::DomNode *ce_sync = doc.query_selector("[contenteditable='true']");
    js->sync_contenteditable(ce_sync, "hello");
    auto ce_res = js->eval("ceSync.cmTile.root.view.synced", "<contenteditable-test>");
    check(ce_res.ok && ce_res.value == "hello", "CodeMirror contenteditable synchronization");

    auto idb_init = js->eval(R"JS(
        var idbOutcome = '';
        var idbValue = '';
        var idbCommitErr = '';
        var idbRollbackVal = '';
        var idbConstraintErr = '';
        var idbIndexCount = -1;
        var idbCursorKeys = [];
        var idbRangeAllCount = -1;
        var idbOpen = indexedDB.open('fourty-two-selftest', 1);
        idbOpen.onupgradeneeded = function(e) {
            var db = e.target.result;
            var st = db.createObjectStore('items', { keyPath: 'id' });
            st.createIndex('tags', 'tags', { multiEntry: true });
            st.createIndex('byVal', 'value', { unique: false });
        };
        idbOpen.onsuccess = function(e) {
            var db = e.target.result;
            // 1. Sequential chained writes with auto-commit
            var tx = db.transaction('items', 'readwrite');
            var store = tx.objectStore('items');
            store.put({ id: 'a', value: 'first', tags: ['x', 'y'] });
            store.get('a').onsuccess = function(ev) {
                store.put({ id: ev.target.result.id, value: 'second', tags: ['x', 'z'] });
                store.put({ id: 'b', value: 'third', tags: ['y', 'z'] });
            };
            tx.oncomplete = function() {
                idbOutcome = 'complete';
                // 2. Explicit commit + TransactionInactiveError check
                var tx2 = db.transaction('items', 'readwrite');
                tx2.objectStore('items').get('a').onsuccess = function(ev) {
                    idbValue = ev.target.result.value;
                };
                tx2.commit();
                try {
                    tx2.objectStore('items').put({ id: 'c', value: 'nope' });
                } catch (err) {
                    idbCommitErr = err.name;
                }
                // 3. ConstraintError on duplicate add() + abort rollback
                var tx3 = db.transaction('items', 'readwrite');
                var st3 = tx3.objectStore('items');
                st3.put({ id: 'temp', value: 'rolled-back', tags: [] });
                var dup = st3.add({ id: 'a', value: 'dup' });
                dup.onerror = function(ev) {
                    idbConstraintErr = ev.target.error.name;
                    // Do NOT preventDefault -> transaction must abort and roll back 'temp'!
                };
                tx3.onabort = function() {
                    // 4. Verify rollback, multiEntry index, prev cursor, and Dexie all-keys range
                    var rd = db.transaction('items', 'readonly');
                    var rst = rd.objectStore('items');
                    rst.get('temp').onsuccess = function(ev) {
                        idbRollbackVal = ev.target.result === undefined ? 'none' : 'present';
                    };
                    rst.index('tags').getAll('z').onsuccess = function(ev) {
                        idbIndexCount = ev.target.result.length;
                    };
                    rst.getAll(IDBKeyRange.bound(-Infinity, [[]])).onsuccess = function(ev) {
                        idbRangeAllCount = ev.target.result.length;
                    };
                    rst.openCursor(null, 'prev').onsuccess = function(ev) {
                        var c = ev.target.result;
                        if (c) { idbCursorKeys.push(c.key); c.continue(); }
                    };
                };
            };
        };
    )JS", "<indexeddb-test>");
    if (!idb_init.ok) fprintf(stderr, "IndexedDB test error: %s\n", idb_init.error.c_str());
    check(idb_init.ok, "IndexedDB transaction test setup");
    for (int i = 0; i < 20; ++i) {
        js->tick_timers();
        if (js->next_timer_ms() < 0) break;
    }
    auto idb_outcome = js->eval("idbOutcome", "<indexeddb-test>");
    auto idb_value = js->eval("idbValue", "<indexeddb-test>");
    auto idb_commit_err = js->eval("idbCommitErr", "<indexeddb-test>");
    auto idb_constraint_err = js->eval("idbConstraintErr", "<indexeddb-test>");
    auto idb_rollback = js->eval("idbRollbackVal", "<indexeddb-test>");
    auto idb_idx_cnt = js->eval("String(idbIndexCount)", "<indexeddb-test>");
    auto idb_range_cnt = js->eval("String(idbRangeAllCount)", "<indexeddb-test>");
    auto idb_cur_keys = js->eval("idbCursorKeys.join(',')", "<indexeddb-test>");
    check(idb_outcome.ok && idb_outcome.value == "complete", "IndexedDB sequential transaction auto-completion");
    check(idb_value.ok && idb_value.value == "second", "IndexedDB sequential writes");
    check(idb_commit_err.ok && idb_commit_err.value == "TransactionInactiveError", "IndexedDB commit() deactivates transaction");
    check(idb_constraint_err.ok && idb_constraint_err.value == "ConstraintError", "IndexedDB add() duplicate ConstraintError");
    check(idb_rollback.ok && idb_rollback.value == "none", "IndexedDB abort rolls back writes");
    check(idb_idx_cnt.ok && idb_idx_cnt.value == "2", "IndexedDB multiEntry index getAll");
    check(idb_range_cnt.ok && idb_range_cnt.value == "2", "IndexedDB spec key ordering bound(-Infinity, [[]])");
    check(idb_cur_keys.ok && idb_cur_keys.value == "b,a", "IndexedDB reverse cursor iteration");

    // 5. Native queueMicrotask immunity under Dexie-style Promise shadowing + repeat async transactions
    auto qm_res = js->eval(R"JS(
        var qmOrder = [];
        var OrigPromise = globalThis.Promise;
        var origResolve = OrigPromise.resolve;
        var hijacked = false;
        // Simulate Dexie ut(): replace globalThis.Promise AND NativePromise.resolve!
        var FakePromise = { resolve() { hijacked = true; return { then() {} }; } };
        Object.defineProperty(globalThis, 'Promise', { value: FakePromise, configurable: true, writable: true });
        OrigPromise.resolve = FakePromise.resolve;
        queueMicrotask(() => qmOrder.push('native-microtask'));
        OrigPromise.resolve = origResolve;
        Object.defineProperty(globalThis, 'Promise', { value: OrigPromise, configurable: true, writable: true });
        qmOrder.push('sync');
    )JS", "<queuemicrotask-test>");
    check(qm_res.ok, "queueMicrotask Promise-shadowing test setup");
    auto qm_check = js->eval("(!hijacked) + ':' + qmOrder.join(',')", "<queuemicrotask-test>");
    check(qm_check.ok && qm_check.value == "true:sync,native-microtask",
          "Native queueMicrotask immune to Promise/Promise.resolve shadowing");

    // 6. Repeat async/await multi-step IDB transactions (simulating multi-turn chat sends)
    auto multi_tx = js->eval(R"JS(
        var multiTurnsDone = 0;
        var multiTurnsErr = '';
        function idbReq(r) {
            return new Promise((res, rej) => {
                r.onsuccess = e => res(e.target.result);
                r.onerror = e => rej(e.target.error);
            });
        }
        function runTx(db, stores, fn) {
            return new Promise((resolve, reject) => {
                const tx = db.transaction(stores, 'readwrite');
                let out;
                tx.oncomplete = () => resolve(out);
                tx.onabort = () => reject(tx.error || new Error('aborted'));
                Promise.resolve().then(() => fn(tx)).then(v => { out = v; }, err => { try { tx.abort(); } catch {} reject(err); });
            });
        }
        (async () => {
            try {
                const openReq = indexedDB.open('fourty-two-chat-sim', 1);
                openReq.onupgradeneeded = e => {
                    e.target.result.createObjectStore('conv', { keyPath: 'id' });
                    e.target.result.createObjectStore('msgs', { keyPath: 'id' });
                };
                const db = await idbReq(openReq);
                await runTx(db, ['conv'], async tx => {
                    await idbReq(tx.objectStore('conv').add({ id: 'c1', curr: 'root' }));
                });
                await runTx(db, ['msgs'], async tx => {
                    await idbReq(tx.objectStore('msgs').add({ id: 'root', children: [] }));
                });
                let parentId = 'root';
                for (let turn = 1; turn <= 5; turn++) {
                    // User branch (multi-step read -> add -> read parent -> update parent -> update conv)
                    const userId = 'u' + turn;
                    await runTx(db, ['conv', 'msgs'], async tx => {
                        const p = await idbReq(tx.objectStore('msgs').get(parentId));
                        if (!p) throw new Error('missing parent ' + parentId);
                        await idbReq(tx.objectStore('msgs').add({ id: userId, parent: parentId, children: [] }));
                        p.children.push(userId);
                        await idbReq(tx.objectStore('msgs').put(p));
                        const c = await idbReq(tx.objectStore('conv').get('c1'));
                        c.curr = userId;
                        await idbReq(tx.objectStore('conv').put(c));
                    });
                    // Assistant branch
                    const asstId = 'a' + turn;
                    await runTx(db, ['conv', 'msgs'], async tx => {
                        const p = await idbReq(tx.objectStore('msgs').get(userId));
                        await idbReq(tx.objectStore('msgs').add({ id: asstId, parent: userId, children: [] }));
                        p.children.push(asstId);
                        await idbReq(tx.objectStore('msgs').put(p));
                        const c = await idbReq(tx.objectStore('conv').get('c1'));
                        c.curr = asstId;
                        await idbReq(tx.objectStore('conv').put(c));
                    });
                    parentId = asstId;
                    multiTurnsDone = turn;
                }
            } catch (e) {
                multiTurnsErr = String(e);
            }
        })();
    )JS", "<multi-turn-idb>");
    check(multi_tx.ok, "Multi-turn async IDB test setup");
    for (int i = 0; i < 60; ++i) {
        js->tick_timers();
        if (js->next_timer_ms() < 0) break;
    }
    auto multi_done = js->eval("multiTurnsDone + ':' + multiTurnsErr", "<multi-turn-idb>");
    check(multi_done.ok && multi_done.value == "5:", "5 consecutive multi-step async IDB chat turns");

    // 7. DOM Events: capture/bubble, stopPropagation vs stopImmediatePropagation, cancelBubble,
    //    configurable currentTarget (Svelte 5 delegation), once, signal, handleEvent, custom bubbling
    auto ev_res = js->eval(R"JS(
        var evLog = [];
        var outer = document.createElement('div');
        var inner = document.createElement('button');
        outer.appendChild(inner);
        document.body.appendChild(outer);

        outer.addEventListener('click', e => evLog.push('outer-cap:' + e.eventPhase + ':' + (e instanceof MouseEvent)), { capture: true });
        inner.addEventListener('click', e => { evLog.push('inner-1'); e.stopPropagation(); });
        inner.addEventListener('click', e => evLog.push('inner-2:' + e.cancelBubble));
        outer.addEventListener('click', e => evLog.push('outer-bub-should-not-run'));
        inner.click();

        // stopImmediatePropagation + once + AbortSignal + CustomEvent bubbling + Svelte currentTarget override
        var evLog2 = [];
        var ac = new AbortController();
        outer.addEventListener('ping', e => evLog2.push('outer-ping:' + (e.currentTarget === outer)), { signal: ac.signal });
        inner.addEventListener('ping', { handleEvent(e) { evLog2.push('inner-once:' + e.detail); } }, { once: true });
        // Test Svelte 5 style currentTarget defineProperty + delete
        document.addEventListener('ping', function(e) {
            Object.defineProperty(e, 'currentTarget', { configurable: true, get() { return inner; } });
            evLog2.push('svelte-override:' + (e.currentTarget === inner));
            delete e.currentTarget;
            evLog2.push('svelte-restored:' + (e.currentTarget === document));
        }, { once: true });
        inner.dispatchEvent(new CustomEvent('ping', { bubbles: true, detail: 7 }));
        ac.abort();
        inner.dispatchEvent(new CustomEvent('ping', { bubbles: true, detail: 8 }));
        evLog.join('|') + ' ;; ' + evLog2.join('|');
    )JS", "<dom-events-test>");
    check(ev_res.ok &&
          ev_res.value == "outer-cap:1:true|inner-1|inner-2:true ;; inner-once:7|outer-ping:true|svelte-override:true|svelte-restored:true",
          "DOM Event capture/bubble, stopPropagation, cancelBubble, once, signal, Svelte currentTarget");

    // 8. Timers with extra args, rAF timestamp, MessageChannel, BroadcastChannel, AbortSignal.timeout
    auto loop_res = js->eval(R"JS(
        var loopOut = {};
        setTimeout((a, b) => { loopOut.timerArgs = a + b; }, 0, 'hi-', 42);
        requestAnimationFrame(ts => { loopOut.rafTs = typeof ts === 'number' && ts >= 0; });
        var mc = new MessageChannel();
        mc.port2.onmessage = e => { loopOut.mc = e.data.v; };
        mc.port1.postMessage({ v: 'pong' });
        var bc1 = new BroadcastChannel('ft-test'), bc2 = new BroadcastChannel('ft-test');
        bc2.onmessage = e => { loopOut.bc = e.data; bc1.close(); bc2.close(); };
        bc1.postMessage('hello-bc');
        var tsig = AbortSignal.timeout(5);
        tsig.addEventListener('abort', () => { loopOut.timeoutErr = tsig.reason && tsig.reason.name; });
    )JS", "<event-loop-apis>");
    check(loop_res.ok, "Event loop Web APIs setup");
    for (int i = 0; i < 10; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        js->tick_timers();
    }
    auto loop_check = js->eval(
        "loopOut.timerArgs + '|' + loopOut.rafTs + '|' + loopOut.mc + '|' + loopOut.bc + '|' + loopOut.timeoutErr",
        "<event-loop-apis>");
    check(loop_check.ok && loop_check.value == "hi-42|true|pong|hello-bc|TimeoutError",
          "setTimeout args, rAF timestamp, MessageChannel, BroadcastChannel, AbortSignal.timeout");

    // 9. Streaming fetch() headers -> chunks -> end AND AbortController mid-stream abort
    uint64_t mock_fid_1 = 0, mock_fid_2 = 0;
    uint64_t aborted_fid = 0;
    cb.on_fetch = [&](uint64_t fid, ft::NetRequest req) {
        if (req.url.find("stream-ok") != std::string::npos) mock_fid_1 = fid;
        else if (req.url.find("stream-abort") != std::string::npos) mock_fid_2 = fid;
    };
    cb.on_fetch_abort = [&](uint64_t fid) { aborted_fid = fid; };
    js->set_callbacks(cb);
    auto stream_init = js->eval(R"JS(
        var streamChunks = [];
        var streamDone = false;
        var streamAbortErr = '';
        (async () => {
            const res = await fetch('http://local/stream-ok');
            const r = res.body.getReader();
            const td = new TextDecoder();
            for (;;) {
                const { value, done } = await r.read();
                if (done) break;
                streamChunks.push(td.decode(value, { stream: true }));
            }
            streamDone = true;
        })();
        var streamAc = new AbortController();
        (async () => {
            try {
                const res = await fetch('http://local/stream-abort', { signal: streamAc.signal });
                const r = res.body.getReader();
                await r.read();
            } catch (e) {
                streamAbortErr = e.name;
            }
        })();
    )JS", "<streaming-fetch-test>");
    check(stream_init.ok && mock_fid_1 != 0 && mock_fid_2 != 0, "Streaming fetch setup");
    js->deliver_fetch_headers(mock_fid_1, 200, "http://local/stream-ok", {{"content-type", "text/event-stream"}});
    js->deliver_fetch_chunk(mock_fid_1, "data: one\n\n", 11);
    js->deliver_fetch_chunk(mock_fid_1, "data: two\n\n", 11);
    js->deliver_fetch_end(mock_fid_1, true, "");
    js->deliver_fetch_headers(mock_fid_2, 200, "http://local/stream-abort", {{"content-type", "text/event-stream"}});
    js->eval("streamAc.abort()", "<streaming-fetch-abort>");
    auto stream_check = js->eval("streamDone + '|' + streamChunks.length + '|' + streamChunks.join('') + '|' + streamAbortErr", "<streaming-fetch-test>");
    check(stream_check.ok && stream_check.value == "true|2|data: one\n\ndata: two\n\n|AbortError" && aborted_fid == mock_fid_2,
          "Streaming fetch incremental chunks and AbortController cancellation");

    // 14. CSS floating positioning (left/top/translate/cursor) & -200% offscreen sentinel
    {
        ft::DomDocument fdoc;
        fdoc.url = "about:floating";
        fdoc.parse_html(R"HTML(<!doctype html><html><body>
            <div id="f1" style="position:fixed;left:12px;top:24px;transform:translate(100px, 50px);z-index:50;cursor:pointer"></div>
            <div id="f2" style="position:fixed;left:0;top:0;transform:translate(0, -200%)"></div>
        </body></html>)HTML");
        ft::Stylesheet fsheet;
        ft::add_user_agent_styles(fsheet, false);
        ft::ComputedStyle root_cs;
        ft::DomNode *f1 = fdoc.get_element_by_id("f1");
        ft::DomNode *f2 = fdoc.get_element_by_id("f2");
        ft::ComputedStyle cs1 = ft::compute_style(f1, root_cs, fsheet, 1100.f, false, fdoc.url);
        ft::ComputedStyle cs2 = ft::compute_style(f2, root_cs, fsheet, 1100.f, false, fdoc.url);
        check(cs1.position == ft::Position::Fixed && cs1.has_left && cs1.left_px == 12.f &&
              cs1.has_top && cs1.top_px == 24.f && cs1.has_translate &&
              cs1.translate_x == 100.f && cs1.translate_y == 50.f &&
              cs1.z_index == 50 && cs1.cursor_pointer && !cs1.offscreen_hidden,
              "CSS fixed left/top/translate/z-index/cursor parsing");
        check(cs2.offscreen_hidden, "CSS translate(0, -200%) flagged offscreen_hidden");
    }

    // 15. DOMRect, layout-backed getBoundingClientRect/getClientRects, getComputedStyle, TreeWalker
    {
        ft::DomDocument pdoc;
        pdoc.url = "about:popover";
        pdoc.parse_html(R"HTML(<!doctype html><html><body>
            <div id="wrap" class="z-50">
                <button id="trig">Open</button>
                <div id="hid" hidden>Hidden</div>
                <input id="hid-in" type="hidden">
                <button id="dis" disabled>Disabled</button>
                <div id="mi1" role="menuitem" tabindex="0">Item 1</div>
                <span id="plain">Plain</span>
            </div>
            <input id="file-in" type="file" multiple>
        </body></html>)HTML");
        ft::DomNode *trig = pdoc.get_element_by_id("trig");
        trig->layout_x = 40.f; trig->layout_y = 80.f; trig->layout_w = 32.f; trig->layout_h = 32.f;
        trig->has_layout_rect = true;

        std::string tmp_file = "/tmp/ft_headless_attach_test.txt";
        {
            std::ofstream ofs(tmp_file, std::ios::binary | std::ios::trunc);
            ofs << "Hello Fourty-Two!";
        }
        bool file_dialog_called = false;
        ft::JsHostCallbacks pcb;
        pcb.viewport_width = []() { return 1200; };
        pcb.viewport_height = []() { return 800; };
        pcb.on_file_dialog = [&](bool mult, const std::string &) -> std::vector<std::string> {
            file_dialog_called = mult;
            return { tmp_file };
        };
        auto pjs = ft::create_quickjs_engine();
        pjs->set_callbacks(pcb);
        pjs->reset(&pdoc);

        auto geom = pjs->eval(R"JS(
            const dr = DOMRect.fromRect({ x: 5, y: 10, width: 20, height: 30 });
            const t = document.getElementById('trig');
            const r = t.getBoundingClientRect();
            const rects = t.getClientRects();
            const hRects = document.getElementById('hid').getClientRects();
            const dEl = document.createElement('div');
            const dRects = dEl.getClientRects();
            const cs = getComputedStyle(document.getElementById('wrap'));
            [
                dr instanceof DOMRect, dr.right === 25, dr.bottom === 40,
                r.x === 40, r.y === 80, r.width === 32, r.height === 32,
                t.offsetWidth === 32, t.clientHeight === 32,
                rects.length === 1, hRects.length === 0, dRects.length === 0,
                cs.paddingLeft === '0px', cs.visibility === 'visible', cs.zIndex === '50',
                window.innerWidth === 1200, window.innerHeight === 800
            ].every(Boolean);
        )JS", "<geom-test>");
        check(geom.ok && geom.value == "true",
              "DOMRect, layout-backed getBoundingClientRect/getClientRects, and getComputedStyle");

        auto tw = pjs->eval(R"JS(
            const root = document.getElementById('wrap');
            const w = document.createTreeWalker(root, NodeFilter.SHOW_ELEMENT, {
                acceptNode(el) {
                    const isHidIn = el.tagName === 'INPUT' && el.type === 'hidden';
                    if (el.disabled || el.hidden || isHidIn) return NodeFilter.FILTER_SKIP;
                    return el.tabIndex >= 0 ? NodeFilter.FILTER_ACCEPT : NodeFilter.FILTER_SKIP;
                }
            });
            const ids = [];
            while (w.nextNode()) ids.push(w.currentNode.id);
            ids.join(',');
        )JS", "<treewalker-test>");
        check(tw.ok && tw.value == "trig,mi1", "NodeFilter and document.createTreeWalker focus traversal");

        // PointerEvent + bits-ui trigger toggle semantics (pointerdown opens; click with detail=1 does NOT close)
        auto ptr_setup = pjs->eval(R"JS(
            var menuOpen = false;
            var ptrMeta = '';
            const pt = document.getElementById('trig');
            pt.addEventListener('pointerdown', (e) => {
                ptrMeta = e.pointerType + '|' + e.clientX + '|' + e.clientY + '|' + e.button;
                if (e.button === 0 && !e.ctrlKey) menuOpen = !menuOpen;
            });
            pt.addEventListener('click', (e) => {
                if (e.detail === 0) menuOpen = !menuOpen;
            });
            'ok';
        )JS", "<ptr-test>");
        check(ptr_setup.ok, "PointerEvent test setup");
        pjs->dispatch_pointer_event(trig, "pointerdown", 55.f, 95.f, 0, 1, 1);
        pjs->dispatch_pointer_event(trig, "mousedown", 55.f, 95.f, 0, 1, 1);
        pjs->dispatch_pointer_event(trig, "pointerup", 55.f, 95.f, 0, 0, 1);
        pjs->dispatch_pointer_event(trig, "mouseup", 55.f, 95.f, 0, 0, 1);
        pjs->dispatch_pointer_event(trig, "click", 55.f, 95.f, 0, 0, 1);
        auto ptr_after_mouse = pjs->eval("menuOpen + '|' + ptrMeta", "<ptr-test>");
        pjs->eval("document.getElementById('trig').click()", "<ptr-test>");
        auto ptr_after_kb = pjs->eval("String(menuOpen)", "<ptr-test>");
        check(ptr_after_mouse.ok && ptr_after_mouse.value == "true|mouse|55|95|0" &&
              ptr_after_kb.ok && ptr_after_kb.value == "false",
              "PointerEvent coordinates and detail=1 vs detail=0 trigger toggle");

        // File input click + lossless Blob/File + FileReader (text, arrayBuffer, dataURL)
        auto file_setup = pjs->eval(R"JS(
            var fileRes = '';
            const fi = document.getElementById('file-in');
            fi.addEventListener('change', async (e) => {
                const f = e.target.files.item(0);
                const readWith = (mode, blob) => new Promise((res, rej) => {
                    const fr = new FileReader();
                    fr.onload = (ev) => res(ev.target.result);
                    fr.onerror = () => rej(fr.error);
                    if (mode === 'text') fr.readAsText(blob);
                    else if (mode === 'ab') fr.readAsArrayBuffer(blob);
                    else fr.readAsDataURL(blob);
                });
                const txt = await readWith('text', f);
                const ab = await readWith('ab', f);
                const url = await readWith('url', f);
                const bin = new Blob([new Uint8Array([0, 255, 128, 65])], { type: 'application/octet-stream' });
                const binAb = await readWith('ab', bin);
                const binArr = Array.from(new Uint8Array(binAb)).join(',');
                fileRes = [f.name, f.type, txt, ab.byteLength, url.startsWith('data:text/plain;base64,'), binArr].join('|');
            });
            fi.click();
            'ok';
        )JS", "<file-test>");
        for (int i = 0; i < 10; ++i) { pjs->tick_timers(); pjs->pump_microtasks(); }
        auto file_out = pjs->eval("fileRes", "<file-test>");
        std::remove(tmp_file.c_str());
        check(file_setup.ok && file_dialog_called && file_out.ok &&
              file_out.value == "ft_headless_attach_test.txt|text/plain|Hello Fourty-Two!|17|true|0,255,128,65",
              "File input dialog, lossless Blob/File, and FileReader (text/arrayBuffer/dataURL)");
    }

    // 16. Live matchMedia(), viewport resize/change events, non-bubbling mouseenter/mouseleave, nested CSS translateX(min(...))
    {
        ft::DomDocument mdoc;
        mdoc.url = "about:media";
        mdoc.parse_html(R"HTML(<!doctype html><html><body>
            <aside id="sb"><div id="inner">Sidebar</div></aside>
        </body></html>)HTML");
        int cur_vw = 1200, cur_vh = 800;
        bool cur_dark = true;
        auto mjs = ft::create_quickjs_engine();
        ft::JsHostCallbacks mcb;
        mcb.viewport_width = [&]() { return cur_vw; };
        mcb.viewport_height = [&]() { return cur_vh; };
        mcb.is_dark_mode = [&]() { return cur_dark; };
        mjs->set_callbacks(mcb);
        mjs->reset(&mdoc);
        auto m_init = mjs->eval(R"JS(
            var log = [];
            const mqMob = window.matchMedia('(max-width: 767px)');
            const mqDark = window.matchMedia('(prefers-color-scheme: dark)');
            const mqRange = window.matchMedia('(width >= 48rem)');
            log.push('init:' + mqMob.matches + ',' + mqDark.matches + ',' + mqRange.matches + ',' + window.innerWidth);
            mqMob.addEventListener('change', e => log.push('mob:' + e.matches));
            mqDark.addEventListener('change', e => log.push('dark:' + e.matches));
            window.addEventListener('resize', () => log.push('resize:' + window.innerWidth));
            const sb = document.getElementById('sb');
            const inner = document.getElementById('inner');
            sb.addEventListener('mouseenter', e => log.push('sb-enter:' + e.bubbles));
            sb.addEventListener('mouseleave', e => log.push('sb-leave:' + e.bubbles));
            inner.addEventListener('mouseenter', e => log.push('inner-enter:' + e.bubbles));
            'ok';
        )JS", "<media-test>");
        cur_vw = 720; cur_dark = false;
        mjs->notify_viewport_changed();
        ft::DomNode *sb = mdoc.get_element_by_id("sb");
        ft::DomNode *inner = mdoc.get_element_by_id("inner");
        mjs->dispatch_pointer_event(inner, "mouseenter", 10.f, 10.f, 0, 0, 0);
        mjs->dispatch_pointer_event(sb, "mouseenter", 10.f, 10.f, 0, 0, 0);
        mjs->dispatch_pointer_event(sb, "mouseleave", 200.f, 10.f, 0, 0, 0);
        auto m_res = mjs->eval("log.join('|')", "<media-test>");
        check(m_init.ok && m_res.ok &&
              m_res.value == "init:false,true,true,1200|mob:true|dark:false|resize:720|inner-enter:false|sb-enter:false|sb-leave:false",
              "Live matchMedia, viewport/dark change notifications, and non-bubbling mouseenter/mouseleave");

        // Nested CSS transform: translateX(min(80dvw, 20rem)) + pointer-events: none + env() fallback
        ft::DomDocument tdoc;
        tdoc.url = "about:transform";
        tdoc.parse_html(R"HTML(<!doctype html><html><body>
            <div id="tx" style="position: fixed; top: calc(1rem + env(safe-area-inset-top, 0px)); transform: translateX(min(80dvw, 20rem)); pointer-events: none;"></div>
        </body></html>)HTML");
        ft::Stylesheet tsheet;
        ft::add_user_agent_styles(tsheet, false);
        ft::ComputedStyle rcs;
        ft::ComputedStyle tcs = ft::compute_style(tdoc.get_element_by_id("tx"), rcs, tsheet, 720.f, false, tdoc.url);
        auto cnv = mjs->eval(
            "(() => { const c = document.createElement('canvas'); const ctx = c.getContext('2d'); "
            "ctx.fillStyle = 'rgba(0,0,0,0)'; ctx.fillRect(0,0,1,1); "
            "return (ctx instanceof CanvasRenderingContext2D) && c.getContext('webgl') === null && ctx.measureText('abc').width > 0; })()",
            "<canvas-test>");
        check(tcs.has_translate && std::fabs(tcs.translate_x - 320.f) < 1.f &&
              tcs.pointer_events_none && tcs.has_top && std::fabs(tcs.top_px - 16.f) < 0.5f &&
              cnv.ok && cnv.value == "true",
              "CSS transform translateX(min(...)), env() fallback, pointer-events: none, Canvas 2D context");

        // Element prototype chain (Svelte 5 get_setters() walks up to HTMLElement.prototype)
        auto proto_res = mjs->eval(R"JS((() => {
            const b = document.createElement('button');
            const p = Object.getPrototypeOf(b);
            const disDesc = Object.getOwnPropertyDescriptor(p, 'disabled');
            const fcDesc = Object.getOwnPropertyDescriptor(Node.prototype, 'firstChild');
            b.disabled = true;
            const a1 = b.hasAttribute('disabled');
            b.disabled = false;
            const a2 = b.hasAttribute('disabled');
            return [
                p !== HTMLElement.prototype,
                Object.getPrototypeOf(p) === HTMLElement.prototype,
                b instanceof HTMLElement && b instanceof Element && b instanceof Node,
                !!(disDesc && disDesc.set),
                !!(fcDesc && fcDesc.get),
                a1,
                !a2
            ].join(',');
        })())JS", "<proto-test>");
        check(proto_res.ok && proto_res.value == "true,true,true,true,true,true,true",
              "Two-level DOM prototype chain exposes IDL setters below HTMLElement.prototype");
    }

    // 17. Image constructor and root-module import.meta.url asset resolution
    {
        ft::DomDocument cdoc;
        cdoc.url = "https://digmed.org/signup/index.html";
        cdoc.parse_html("<!doctype html><html><body></body></html>");
        auto cjs = ft::create_quickjs_engine();
        cjs->reset(&cdoc);
        auto image_res = cjs->eval(R"JS((() => {
            const img = new Image(32, 16);
            img.src = 'pixel.png';
            return [
                img.tagName,
                img.getAttribute('width'),
                img.getAttribute('height'),
                img.src,
                img instanceof HTMLImageElement,
                img instanceof Image
            ].join('|');
        })())JS", "<image-test>");
        check(image_res.ok &&
              image_res.value == "IMG|32|16|https://digmed.org/signup/pixel.png|true|true",
              "Image constructor creates an HTMLImageElement");
        auto module_eval = cjs->eval(
            "globalThis.rootModuleRuns = (globalThis.rootModuleRuns || 0) + 1;"
            "globalThis.rootModuleAsset = new URL('Ochsner_DigitalMedicine_Logo_Color-DKA321cu.svg', import.meta.url).href;",
            "https://digmed.org/signup/assets/index-CPWb-l9K.js", true);
        auto module_url = cjs->eval("globalThis.rootModuleAsset", "<module-url-check>");
        auto module_runs = cjs->eval("globalThis.rootModuleRuns", "<module-run-check>");
        if (!module_eval.ok) fprintf(stderr, "Root module URL error: %s\n", module_eval.error.c_str());
        check(module_eval.ok && module_url.ok && module_runs.value == "1" &&
              module_url.value == "https://digmed.org/signup/assets/Ochsner_DigitalMedicine_Logo_Color-DKA321cu.svg",
              "Root module import.meta.url resolves relative assets");
    }

    // 18. Background tabs throttle their timer pump and resume immediately in the foreground
    {
        nanogui::ref<nanogui::Widget> host = new nanogui::Widget(nullptr);
        ft::BrowserTab tab(host, nullptr, nullptr, false);
        tab.load_html_string("<!doctype html><html><body>Background test</body></html>", "about:background");
        tab.set_perf_enabled(true);
        tab.tick();
        int foreground_ticks = tab.perf().ticks;
        tab.set_foreground(false);
        tab.tick();
        bool hidden_deferred = tab.perf().ticks == foreground_ticks;
        tab.set_foreground(true);
        tab.tick();
        check(hidden_deferred && tab.perf().ticks == foreground_ticks + 1,
              "Background tab tick throttling and foreground resumption");
    }

    // 19. XMLHttpRequest response delivery and EventTarget callbacks
    {
        uint64_t xhr_fid = 0;
        std::string xhr_method, xhr_body, xhr_header;
        cb.on_fetch = [&](uint64_t fid, ft::NetRequest req) {
            xhr_fid = fid;
            xhr_method = req.method;
            xhr_body = req.body;
            for (const auto &h : req.headers) {
                std::string name = h.first;
                for (char &c : name) c = (char)std::tolower((unsigned char)c);
                if (name == "x-test") xhr_header = h.second;
            }
        };
        js->set_callbacks(cb);
        auto xhr_setup = js->eval(R"JS(
            var xhrResult = '';
            var xhrEvents = [];
            var xhr = new XMLHttpRequest();
            xhr.onreadystatechange = function() { xhrEvents.push('rs' + xhr.readyState); };
            xhr.onload = function() {
                xhrResult = [xhr.status, xhr.responseText, xhr.getResponseHeader('x-test'), xhrEvents.join(',')].join('|');
            };
            xhr.open('POST', 'http://local/xhr');
            xhr.setRequestHeader('X-Test', 'yes');
            xhr.send('request-body');
        )JS", "<xhr-test>");
        check(xhr_setup.ok && xhr_fid != 0 && xhr_method == "POST" &&
              xhr_body == "request-body" && xhr_header == "yes",
              "XMLHttpRequest open, headers, and send");
        if (xhr_fid) {
            js->deliver_fetch_headers(xhr_fid, 200, "http://local/xhr",
                                      {{"content-type", "text/plain"}, {"x-test", "ok"}});
            js->deliver_fetch_chunk(xhr_fid, "response-body", 13);
            js->deliver_fetch_end(xhr_fid, true, "");
        }
        auto xhr_result = js->eval("xhrResult", "<xhr-result>");
        check(xhr_result.ok && xhr_result.value == "200|response-body|ok|rs1,rs2,rs3,rs4",
              "XMLHttpRequest response and EventTarget load callbacks");
    }

    // 20. Custom elements, shadow roots, and lifecycle callbacks
    {
        ft::DomDocument xdoc;
        xdoc.url = "about:custom-elements";
        xdoc.parse_html("<!doctype html><html><body></body></html>");
        auto xjs = ft::create_quickjs_engine();
        xjs->reset(&xdoc);
        auto custom_res = xjs->eval(R"JS(
            class XThing extends HTMLElement {
                static get observedAttributes() { return ['label']; }
                constructor() {
                    super();
                    this.events = ['ctor'];
                    this.attachShadow({ mode: 'open' });
                    this.shadowRoot.append(document.createElement('span'));
                }
                connectedCallback() { this.events.push('connected'); }
                disconnectedCallback() { this.events.push('disconnected'); }
                attributeChangedCallback(name, oldValue, newValue) { this.events.push(name + ':' + newValue); }
            }
            customElements.define('x-thing', XThing);
            const x = document.createElement('x-thing');
            x.setAttribute('label', 'one');
            document.body.appendChild(x);
            x.setAttribute('label', 'two');
            x.remove();
            const direct = new XThing();
            globalThis.customResult = [
                x.tagName,
                x instanceof XThing,
                x instanceof HTMLElement,
                x.shadowRoot.childNodes.length,
                direct.tagName === 'X-THING' && direct instanceof XThing,
                customElements.get('x-thing') === XThing,
                x.events.join(',')
            ].join('|');
        )JS", "<custom-elements-test>");
        if (!custom_res.ok) fprintf(stderr, "Custom elements error: %s\n", custom_res.error.c_str());
        check(custom_res.ok &&
              custom_res.value == "X-THING|true|true|1|true|true|ctor,label:one,connected,label:two,disconnected",
              "Custom elements construction, shadow root, and lifecycle");
    }

    // 21. URL query percent-encoding, quoted CSS url() with inner parens, SVG fill, and box-shadow
    {
        check(ft::resolve_url("https://digmed.org/signup/",
                              "/api/PageView?sessionId=abc&pageName=Signup Page") ==
                  "https://digmed.org/api/PageView?sessionId=abc&pageName=Signup%20Page",
              "resolve_url percent-encodes spaces in query string");
        ft::DomDocument sdoc;
        sdoc.url = "https://digmed.org/signup/";
        sdoc.parse_html(
            "<!doctype html><html><head><style>"
            ".hero{background-size:100vw;background-position:top;}"
            ".card{box-shadow:1px 5px 20px 0px rgba(7, 43, 97, 0.15);flex:1;}"
            ".icon-wrap{color:#0075c9;} .icon-wrap svg{fill:currentColor;}"
            "</style></head><body>"
            "<div id='h' class='hero' style=\"background-image:url(&quot;data:image/svg+xml,%3Csvg%3E%3Cg%20clip-path%3D%22url(%23clip0)%22%3E%3C/g%3E%3C/svg%3E&quot;)\"></div>"
            "<div id='c' class='card'></div>"
            "<div class='icon-wrap'><svg id='ic' style='fill:#f8d680'></svg><svg id='ic2'></svg></div>"
            "</body></html>");
        ft::Stylesheet ssheet;
        ft::add_user_agent_styles(ssheet, false);
        ft::parse_stylesheet(sdoc.collect_inline_styles(), ssheet, 1280.f, false, 1);
        ft::ComputedStyle rcs;
        rcs.text.fontSize = ft::kBaseFontPx;
        ft::ComputedStyle bcs = ft::compute_style(sdoc.body(), rcs, ssheet, 1280.f, false, sdoc.url);
        ft::ComputedStyle hcs = ft::compute_style(sdoc.get_element_by_id("h"), bcs, ssheet, 1280.f, false, sdoc.url);
        ft::ComputedStyle ccs = ft::compute_style(sdoc.get_element_by_id("c"), bcs, ssheet, 1280.f, false, sdoc.url);
        ft::DomNode *iw = sdoc.query_selector(".icon-wrap");
        ft::ComputedStyle iwcs = ft::compute_style(iw, bcs, ssheet, 1280.f, false, sdoc.url);
        ft::ComputedStyle iccs = ft::compute_style(sdoc.get_element_by_id("ic"), iwcs, ssheet, 1280.f, false, sdoc.url);
        ft::ComputedStyle ic2cs = ft::compute_style(sdoc.get_element_by_id("ic2"), iwcs, ssheet, 1280.f, false, sdoc.url);
        check(hcs.background_image_url.find("%3C/svg%3E") != std::string::npos &&
              hcs.bg_cover && hcs.bg_pos_top,
              "Quoted CSS url() preserves inner parens and background-size/position");
        check(ccs.has_box_shadow && std::fabs(ccs.shadow_y - 5.f) < 0.5f &&
              std::fabs(ccs.shadow_blur - 20.f) < 0.5f && ccs.shadow_color.a > 0.1f &&
              ccs.flex_grow == 1.f && ccs.flex_basis_zero,
              "CSS box-shadow and flex:1 (zero basis) parse cleanly");
        check(iccs.has_svg_fill && iccs.svg_fill.r > 0.9f && iccs.svg_fill.g > 0.8f &&
              ic2cs.has_svg_fill && ic2cs.svg_fill.b > 0.7f && ic2cs.svg_fill.r < 0.1f,
              "CSS fill and fill:currentColor resolve for SVG elements");
    }

    // 22. <noscript> skipping, CSS inherit/inset/dialog, CSSOM insertRule, Intl, WebCrypto,
    //     User Timing, React 19 DOM APIs, readyState, cookies, and Web Locks
    {
        ft::DomDocument xdoc;
        xdoc.url = "https://x.com/";
        xdoc.parse_html(
            "<!doctype html><html><head>"
            "<noscript><style>body{display:none!important}</style><link rel='stylesheet' href='/no.css'></noscript>"
            "<template><style>body{color:red}</style><script>window.__bad=1</script></template>"
            "<style>"
            "a{color:inherit;text-decoration:inherit;}"
            ".wrap{color:#112233;}"
            ".backdrop{position:fixed;inset:0;z-index:50;}"
            "</style></head><body>"
            "<div class='wrap'><a id='lnk' href='/login'>Sign in</a></div>"
            "<div id='bd' class='backdrop'></div>"
            "<dialog id='dlg'>Modal</dialog>"
            "</body></html>");
        check(xdoc.collect_inline_styles().find("display:none") == std::string::npos &&
              xdoc.collect_stylesheet_urls().empty() &&
              xdoc.collect_scripts().empty(),
              "<noscript> and <template> styles, links, and scripts are skipped");

        ft::Stylesheet xsheet;
        ft::add_user_agent_styles(xsheet, false);
        ft::parse_stylesheet(xdoc.collect_inline_styles(), xsheet, 1280.f, false, 1);
        ft::ComputedStyle rcs;
        rcs.text.fontSize = ft::kBaseFontPx;
        ft::ComputedStyle bcs = ft::compute_style(xdoc.body(), rcs, xsheet, 1280.f, false, xdoc.url);
        ft::ComputedStyle wcs = ft::compute_style(xdoc.query_selector(".wrap"), bcs, xsheet, 1280.f, false, xdoc.url);
        ft::ComputedStyle lcs = ft::compute_style(xdoc.get_element_by_id("lnk"), wcs, xsheet, 1280.f, false, xdoc.url);
        ft::ComputedStyle bdcs = ft::compute_style(xdoc.get_element_by_id("bd"), bcs, xsheet, 1280.f, false, xdoc.url);
        ft::ComputedStyle dlgcs = ft::compute_style(xdoc.get_element_by_id("dlg"), bcs, xsheet, 1280.f, false, xdoc.url);
        check(lcs.text.fgColor.r < 0.1f && lcs.text.fgColor.b > 0.15f && !lcs.text.underline &&
              bdcs.has_top && bdcs.has_right && bdcs.has_bottom && bdcs.has_left &&
              bdcs.top_px == 0.f && bdcs.left_px == 0.f &&
              dlgcs.display == ft::Display::None,
              "CSS inherit on links, inset:0 shorthand, and closed <dialog> hidden");

        auto xjs = ft::create_quickjs_engine();
        xjs->reset(&xdoc);
        auto dom_api = xjs->eval(R"JS((() => {
            const st = document.createElement('style');
            document.head.appendChild(st);
            st.sheet.insertRule('.dyn { color: rgb(255, 0, 0); }', 0);
            st.sheet.insertRule('.dyn2 { display: flex; }', st.sheet.cssRules.length);
            const ruleCount1 = st.sheet.cssRules.length;
            const rule0 = st.sheet.cssRules[0].cssText;
            st.sheet.deleteRule(0);
            const ruleCount2 = st.sheet.cssRules.length;

            // Live NamedNodeMap + React HostSingleton removal loop + iterable classList
            const d = document.createElement('div');
            d.setAttribute('a', '1');
            d.setAttribute('b', '2');
            for (const attrs = d.attributes; attrs.length;) d.removeAttributeNode(attrs[0]);
            const clearedAttrs = d.attributes.length === 0;
            d.classList.add('alpha', 'beta');
            const cls = [...d.classList].join(',');

            // React 19 input tracker + GlobalEventHandlers + element prototypes + dialog
            const inp = document.createElement('input');
            const valDesc = Object.getOwnPropertyDescriptor(inp.constructor.prototype, 'value');
            const dlg = document.getElementById('dlg');
            dlg.showModal();
            const dlgOpen = dlg.hasAttribute('open');
            dlg.close('ok');
            const dlgClosed = !dlg.hasAttribute('open') && dlg.returnValue === 'ok';

            // User Timing + Intl
            performance.mark('m1');
            performance.measure('ms1', 'm1');
            const navs = performance.getEntriesByType('navigation').length;
            const segs = Array.from(new Intl.Segmenter('en', { granularity: 'word' }).segment('Hi there'))
                .filter(s => s.isWordLike).map(s => s.segment).join('+');
            const dtOk = typeof Intl.DateTimeFormat('en-US').format(new Date(0)) === 'string';
            const colOk = Intl.Collator('en').compare('a', 'b') < 0;

            // Cookie + secure context
            document.cookie = 'ft_test=hello; path=/';
            const hasCookie = document.cookie.includes('ft_test=hello');

            return [
                ruleCount1 === 2 && rule0.includes('.dyn') && ruleCount2 === 1,
                clearedAttrs && cls === 'alpha,beta',
                ('oninput' in document) && (inp instanceof HTMLInputElement) && !!(valDesc && valDesc.get && valDesc.set),
                dlgOpen && dlgClosed,
                navs === 1 && performance.getEntriesByName('ms1').length === 1,
                segs === 'Hi+there' && dtOk && colOk,
                hasCookie && isSecureContext === true
            ].join(',');
        })())JS", "<x-dom-test>");
        if (!dom_api.ok) fprintf(stderr, "x.com DOM API test error: %s\n", dom_api.error.c_str());
        else if (dom_api.value != "true,true,true,true,true,true,true")
            fprintf(stderr, "x.com DOM API test got: %s\n", dom_api.value.c_str());
        check(dom_api.ok && dom_api.value == "true,true,true,true,true,true,true" &&
              xdoc.collect_inline_styles().find(".dyn2 { display: flex; }") != std::string::npos,
              "CSSOM insertRule, React 19 input/attributes/classList, dialog, User Timing, Intl, cookies");

        // Async WebCrypto SHA-256 + navigator.locks + document.readyState transitions
        auto rs0 = xjs->eval("document.readyState", "<rs0>");
        xjs->dispatch_lifecycle("DOMContentLoaded");
        auto rs1 = xjs->eval("document.readyState", "<rs1>");
        xjs->dispatch_lifecycle("load");
        auto rs2 = xjs->eval("document.readyState", "<rs2>");
        xjs->eval(R"JS(
            globalThis.__asyncOut = '';
            Promise.all([
                crypto.subtle.digest('SHA-256', new TextEncoder().encode('abc')).then(buf =>
                    Array.from(new Uint8Array(buf)).map(b => b.toString(16).padStart(2, '0')).join('')),
                navigator.locks.request('l1', async lock => lock.name + ':' + lock.mode)
            ]).then(([hash, lk]) => { globalThis.__asyncOut = hash + '|' + lk; });
        )JS", "<crypto-locks-test>");
        xjs->pump_microtasks();
        auto async_res = xjs->eval("globalThis.__asyncOut", "<crypto-locks-check>");
        check(rs0.value == "loading" && rs1.value == "interactive" && rs2.value == "complete" &&
              async_res.ok &&
              async_res.value == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad|l1:exclusive",
              "readyState lifecycle, WebCrypto SHA-256 digest, and navigator.locks");

        // Import maps + import.meta.resolve + live URL/URLSearchParams + React 19 document APIs
        ft::DomDocument im_doc;
        im_doc.url = "https://x.com/atmoio/status/2138267028167467154";
        im_doc.parse_html(R"HTML(<!doctype html><html><head>
            <script type="importmap">{"imports":{
                "https://abs.twimg.com/x-web/x-web/assets/virtual.js":"https://abs.twimg.com/x-web/x-web/assets/mapped.js",
                "pkg/":"https://abs.twimg.com/pkg/"
            }}</script>
            <script>window.__s = 1;</script>
        </head><body><svg><path d="M0 0"/></svg></body></html>)HTML");
        auto imaps = im_doc.collect_import_maps();
        check(imaps.size() == 1, "DomDocument::collect_import_maps extracts <script type=importmap>");

        auto im_js = ft::create_quickjs_engine();
        std::string fetched_mod_url;
        ft::JsHostCallbacks im_cb;
        im_cb.on_fetch_module = [&](const std::string &mod_url, std::string &code_out) -> bool {
            fetched_mod_url = mod_url;
            if (mod_url == "https://abs.twimg.com/x-web/x-web/assets/mapped.js") {
                code_out = "export const answer = 42; export const resolvedPkg = import.meta.resolve('pkg/util.js');";
                return true;
            }
            return false;
        };
        im_js->set_callbacks(im_cb);
        im_js->reset(&im_doc);
        for (const auto &im : imaps) im_js->add_import_map(im, im_doc.base_url());

        auto mod_res = im_js->eval(
            "import { answer, resolvedPkg } from './assets/virtual.js';\n"
            "globalThis.__imOut = answer + '|' + resolvedPkg + '|' + import.meta.resolve('./assets/virtual.js');",
            "https://abs.twimg.com/x-web/x-web/entry.js",
            /*as_module=*/true);
        auto im_out = im_js->eval("globalThis.__imOut", "<im-check>");
        check(mod_res.ok &&
              fetched_mod_url == "https://abs.twimg.com/x-web/x-web/assets/mapped.js" &&
              im_out.ok &&
              im_out.value == "42|https://abs.twimg.com/pkg/util.js|https://abs.twimg.com/x-web/x-web/assets/mapped.js",
              "importmap module remapping, prefix mapping, and import.meta.resolve()");

        auto web_res = im_js->eval(R"JS((function(){
            const u = URL.parse('/path?a=1', 'https://x.com');
            u.searchParams.set('b', '2');
            const urlOk = u !== null && u.href === 'https://x.com/path?a=1&b=2' &&
                          u.toString() === 'https://x.com/path?a=1&b=2' &&
                          URL.canParse('https://x.com/ok') && !URL.canParse('not a url') &&
                          URL.parse('not a url') === null;
            const originOk = window.origin === 'https://x.com';
            const popEv = new PopStateEvent('popstate', { state: { p: 1 } });
            const popOk = popEv.type === 'popstate' && popEv.state.p === 1;
            const docOk = document.contains(document) && document.contains(document.body) &&
                          !document.contains(null) &&
                          document.documentElement.parentNode === document &&
                          document.documentElement.parentElement === null &&
                          (document.compareDocumentPosition(document.body) & Node.DOCUMENT_POSITION_CONTAINED_BY) !== 0 &&
                          (document.head.compareDocumentPosition(document.body) & Node.DOCUMENT_POSITION_FOLLOWING) !== 0 &&
                          document.scripts.length === 2 &&
                          document.fonts.status === 'loaded';
            const link = document.createElement('link');
            const relOk = link.relList.supports('modulepreload');
            const pathEl = document.querySelector('path');
            const nsOk = pathEl && pathEl.namespaceURI === 'http://www.w3.org/2000/svg' &&
                         document.body.namespaceURI === 'http://www.w3.org/1999/xhtml';
            globalThis.__idleFired = false;
            requestIdleCallback(d => { if (typeof d.timeRemaining === 'function') globalThis.__idleFired = true; }, { timeout: 10 });
            return [urlOk, originOk, popOk, docOk, relOk, nsOk].join(',');
        })())JS", "<x-web-compat-test>");
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        im_js->tick_timers();
        auto idle_res = im_js->eval("globalThis.__idleFired", "<idle-check>");
        check(web_res.ok && web_res.value == "true,true,true,true,true,true" &&
              idle_res.ok && idle_res.value == "true",
              "URL.parse/canParse/searchParams sync, window.origin, PopStateEvent, document/Node React 19 APIs, requestIdleCallback");

        // Streaming Response.clone() via ReadableStream.tee() (multiple clones + original)
        im_js->eval(R"JS(
            globalThis.__cloneOut = '';
            (async function(){
                const rs = new ReadableStream({
                    start(c) {
                        c.enqueue(new TextEncoder().encode('{"ok":'));
                        c.enqueue(new TextEncoder().encode('42}'));
                        c.close();
                    }
                });
                const r0 = new Response(rs, { status: 200, headers: { 'content-type': 'application/json' } });
                const r1 = r0.clone();
                const r2 = r0.clone();
                const [a, b, c] = await Promise.all([r1.json(), r2.json(), r0.json()]);
                globalThis.__cloneOut = a.ok + '|' + b.ok + '|' + c.ok;
            })();
        )JS", "<response-clone-test>");
        im_js->pump_microtasks();
        auto clone_res = im_js->eval("globalThis.__cloneOut", "<response-clone-check>");
        check(clone_res.ok && clone_res.value == "42|42|42",
              "ReadableStream.tee() and streaming Response.clone()");

        // HTMLMediaElement / HTMLVideoElement + KeyframeEffect / Animation shims
        im_js->eval(R"JS(
            globalThis.__mediaAnimOut = '';
            (async function(){
                const v = document.createElement('video');
                v.poster = 'https://pbs.twimg.com/thumb.jpg';
                v.load();
                v.pause();
                let playErr = '';
                try { await v.play(); } catch (e) { playErr = e && e.name || ''; }
                const mediaOk = v.paused === true && v.currentTime === 0 && v.ended === false &&
                                v.readyState === 0 && v.networkState === 0 &&
                                HTMLMediaElement.HAVE_FUTURE_DATA === 3 && v.HAVE_FUTURE_DATA === 3 &&
                                v.buffered.length === 0 && v.played.length === 0 &&
                                v.textTracks.length === 0 && v.canPlayType('video/mp4') === '' &&
                                v.poster === 'https://pbs.twimg.com/thumb.jpg' &&
                                playErr === 'NotSupportedError';
                const d = document.createElement('div');
                d.style.opacity = '0';
                let finishFired = false;
                const anim = d.animate({ opacity: [0, 1] }, { duration: 100 });
                anim.onfinish = () => { finishFired = true; anim.commitStyles(); };
                const pseudoAnim = d.animate({ opacity: [0, 0] }, { duration: 0, pseudoElement: '::view-transition' });
                await Promise.resolve();
                pseudoAnim.commitStyles();
                const animOk = (anim.effect instanceof KeyframeEffect) && finishFired && d.style.opacity === '1';
                globalThis.__mediaAnimOut = mediaOk + '|' + animOk;
            })();
        )JS", "<media-anim-test>");
        im_js->pump_microtasks();
        auto ma_res = im_js->eval("globalThis.__mediaAnimOut", "<media-anim-check>");
        check(ma_res.ok && ma_res.value == "true|true",
              "HTMLMediaElement/HTMLVideoElement defaults and KeyframeEffect/Animation finish + commitStyles");

        // Native media bridge & MediaPlayer::can_play_type()
        bool mp_ok = ft::MediaPlayer::is_supported()
            ? (ft::MediaPlayer::can_play_type("video/mp4") == "maybe" &&
               ft::MediaPlayer::can_play_type("video/mp4; codecs=\"avc1.42E01E\"") == "probably" &&
               ft::MediaPlayer::can_play_type("application/vnd.apple.mpegurl") == "maybe" &&
               ft::MediaPlayer::can_play_type("video/x-unknown").empty())
            : ft::MediaPlayer::can_play_type("video/mp4").empty();
        check(mp_ok, "MediaPlayer::can_play_type matches FFmpeg build capability");

        // HTML Constraint Validation (ValidityState) + text selection API on form controls
        auto val_res = im_js->eval(R"JS(
            (function() {
                const f = document.createElement('form');
                const inp = document.createElement('input');
                inp.type = 'email';
                inp.required = true;
                f.appendChild(inp);
                const emptyMissing = !inp.validity.valid && inp.validity.valueMissing && !f.checkValidity();
                inp.value = 'not-an-email';
                const badEmail = !inp.validity.valid && inp.validity.typeMismatch;
                inp.value = 'user@example.com';
                const goodEmail = inp.validity.valid && inp.validationMessage === '' && f.checkValidity();
                inp.setCustomValidity('Taken');
                const customErr = !inp.validity.valid && inp.validity.customError && inp.validationMessage === 'Taken';
                inp.setCustomValidity('');
                inp.setSelectionRange(1, 4);
                const selOk = inp.selectionStart === 1 && inp.selectionEnd === 4;
                const m1 = document.createElement('meta'); m1.setAttribute('name', 'a'); m1.setAttribute('content', '1');
                const m2 = document.createElement('meta'); m2.setAttribute('content', '1'); m2.setAttribute('name', 'a');
                const m3 = document.createElement('meta'); m3.setAttribute('name', 'a'); m3.setAttribute('content', '2');
                const eqOk = m1.isEqualNode(m2) && !m1.isEqualNode(m3) && m1.isSameNode(m1) && !m1.isSameNode(m2);
                inp.setAttribute('name', 'q');
                const formOk = f.elements.length === 1 && f.elements.namedItem('q') === inp &&
                               f.elements.q === inp && inp.form === f && typeof navigator.sendBeacon === 'function';
                return [emptyMissing, badEmail, goodEmail, customErr, selOk, eqOk, formOk].join('|');
            })()
        )JS", "<validity-test>");
        check(val_res.ok && val_res.value == "true|true|true|true|true|true|true",
              "HTMLInputElement ValidityState, form.elements/namedItem, sendBeacon, setSelectionRange, and isEqualNode");

        // QuickJS bytecode cache test: >4KB classic script + multi-file ES module graph across two fresh realms
        {
            std::string pad(4500, ' ');
            std::string big_classic = pad + "\nglobalThis.__bcClassic = (function(x){ return x * 6 + 7; })(6);";
            std::string mod_a = std::string(1200, ' ') +
                "\nimport { bVal } from './mod_b.js';\n"
                "export const aVal = 20;\n"
                "globalThis.__bcModOut = (aVal + bVal) + '|' + import.meta.url;\n";
            std::string mod_b = std::string(1200, ' ') +
                "\nimport { cVal } from './mod_c.js';\n"
                "export const bVal = cVal + 12;\n";
            std::string mod_c = std::string(1200, ' ') +
                "\nexport const cVal = 10;\n";

            ft::DomDocument bc_doc;
            bc_doc.url = "https://bc.example/index.html";
            bc_doc.parse_html("<!doctype html><html><body></body></html>");
            auto bc_js = ft::create_quickjs_engine();
            ft::JsHostCallbacks bcb;
            bcb.on_fetch_module = [&](const std::string &u, std::string &out) -> bool {
                if (u == "https://bc.example/mod_b.js") { out = mod_b; return true; }
                if (u == "https://bc.example/mod_c.js") { out = mod_c; return true; }
                return false;
            };
            bc_js->set_callbacks(bcb);

            bool pass1 = false, pass2 = false;
            int hits2 = 0;
            for (int run = 0; run < 2; ++run) {
                bc_js->reset(&bc_doc);
                bc_js->reset_perf_stats();
                auto r1 = bc_js->eval(big_classic, "https://bc.example/classic.js", false);
                auto r2 = bc_js->eval(mod_a, "https://bc.example/mod_a.js", true);
                bc_js->pump_microtasks();
                auto chk = bc_js->eval("globalThis.__bcClassic + '|' + globalThis.__bcModOut", "<bc-chk>");
                bool ok = r1.ok && r2.ok && chk.ok && chk.value == "43|42|https://bc.example/mod_a.js";
                if (run == 0) pass1 = ok;
                else { pass2 = ok; hits2 = bc_js->perf_stats().bc_hits; }
            }
            check(pass1 && pass2 && hits2 >= 4,
                  "QuickJS bytecode cache (classic script + ES module graph + import.meta.url)");

            // HTML spec: classic <script nomodule> must be skipped; HTMLScriptElement.prototype.noModule exists
            ft::DomDocument nm_doc;
            nm_doc.url = "https://example.com/";
            nm_doc.parse_html("<!doctype html><html><head>"
                              "<script nomodule>window.legacy = true;</script>"
                              "<script>window.modern = true;</script>"
                              "</head><body></body></html>");
            auto nm_scripts = nm_doc.collect_scripts();
            auto nm_prop = bc_js->eval("'noModule' in document.createElement('script')", "<nomodule-chk>");
            check(nm_scripts.size() == 1 && nm_scripts[0].code.find("modern") != std::string::npos &&
                  nm_prop.ok && nm_prop.value == "true",
                  "<script nomodule> skipped and HTMLScriptElement.noModule reflected");

            // window.name, HTMLElement.lang, HTMLAnchorElement URL decomposition, and RegExp.$1..$9
            auto std_res = bc_js->eval(R"JS(
                (function() {
                    const wn = window.name === '';
                    document.documentElement.setAttribute('lang', 'en_US');
                    const langOk = document.documentElement.lang === 'en_US';
                    const a = document.createElement('a');
                    a.href = 'https://www.paypal.com:443/sdk/js?a=1#top';
                    const aOk = a.hostname === 'www.paypal.com' && a.pathname === '/sdk/js' && a.search === '?a=1' && a.hash === '#top';
                    const rxOk = /foo-(K|G)(\d+)/.test('xx foo-G42 yy') && RegExp.$1 === 'G' && RegExp.$2 === '42' && RegExp.lastMatch === 'foo-G42';
                    return [wn, langOk, aOk, rxOk].join('|');
                })()
            )JS", "<web-std-chk>");
            check(std_res.ok && std_res.value == "true|true|true|true",
                  "window.name, HTMLElement.lang, HTMLAnchorElement URL parts, and RegExp.$1..$9");
        }
    }

    // 25. Inline SVG <use href="#id"> sprite expansion (<symbol>, fill=currentColor, gradients) & size-0
    {
        ft::DomDocument sdoc;
        sdoc.url = "https://x.com/";
        sdoc.parse_html(
            "<!doctype html><html><head><style>"
            ".size-0{width:0;height:0;overflow:hidden;}"
            ".btn{color:#71767b;}"
            "</style></head><body>"
            "<svg id='sprite' class='size-0'>"
            "  <symbol id='icon-heart' viewBox='0 0 24 24'><path d='M12 21L3 12L12 3L21 12Z'/></symbol>"
            "  <symbol id='icon-repost' viewBox='0 0 24 24'><path fill='currentColor' d='M4 4H20V20H4Z'/></symbol>"
            "  <symbol id='icon-badge' viewBox='0 0 24 24'>"
            "    <path fill='url(#badge_g)' fill-rule='evenodd' d='M2 2H22V22H2Z'/>"
            "    <defs><linearGradient id='badge_g' x1='0' x2='24' y1='0' y2='24' gradientUnits='userSpaceOnUse'>"
            "      <stop offset='0' stop-color='#f4e72a'/><stop offset='1' stop-color='#cd8105'/>"
            "    </linearGradient></defs>"
            "  </symbol>"
            "</svg>"
            "<div class='btn'>"
            "  <svg id='u_heart' fill='currentColor' viewBox='0 0 24 24' width='1em' height='1em'><use href='#icon-heart'/></svg>"
            "  <svg id='u_repost' fill='none' viewBox='0 0 24 24' width='1em' height='1em'><use href='#icon-repost'/></svg>"
            "  <svg id='u_badge' fill='none' viewBox='0 0 24 24' width='1em' height='1em'><use href='#icon-badge'/></svg>"
            "</div></body></html>");
        ft::Stylesheet ssheet;
        ft::add_user_agent_styles(ssheet, false);
        ft::parse_stylesheet(sdoc.collect_inline_styles(), ssheet, 1280.f, false, 1);
        ft::ComputedStyle rcs;
        rcs.text.fontSize = ft::kBaseFontPx;
        ft::ComputedStyle bcs = ft::compute_style(sdoc.body(), rcs, ssheet, 1280.f, false, sdoc.url);
        ft::ComputedStyle spcs = ft::compute_style(sdoc.get_element_by_id("sprite"), bcs, ssheet, 1280.f, false, sdoc.url);
        ft::ComputedStyle btncs = ft::compute_style(sdoc.query_selector(".btn"), bcs, ssheet, 1280.f, false, sdoc.url);
        auto decode_id = [&](const char *id, pagemade::VectorScene &sc) {
            ft::DomNode *el = sdoc.get_element_by_id(id);
            ft::ComputedStyle ecs = ft::compute_style(el, btncs, ssheet, 1280.f, false, sdoc.url);
            std::string xml = ft::serialize_inline_svg(sdoc, el, ecs, &ssheet, 1280.f, false);
            std::string err;
            return pagemade::decode_svg_paste((const uint8_t *)xml.data(), xml.size(), &sc, &err);
        };
        pagemade::VectorScene sc_heart, sc_repost, sc_badge;
        bool ok_h = decode_id("u_heart", sc_heart);
        bool ok_r = decode_id("u_repost", sc_repost);
        bool ok_b = decode_id("u_badge", sc_badge);
        check(spcs.width_zero && spcs.height_zero && spcs.overflow_hidden &&
              ok_h && sc_heart.shapes.size() == 1 && !sc_heart.shapes[0].fill.none() &&
              ok_r && sc_repost.shapes.size() == 1 && !sc_repost.shapes[0].fill.none() &&
              ok_b && sc_badge.shapes.size() == 1 &&
              sc_badge.shapes[0].fill.kind == pagemade::PaintKind::Linear &&
              sc_badge.shapes[0].fill.stops.size() == 2,
              "SVG <use href='#id'> expands <symbol> sprites, currentColor, and gradients");

        // HTMLImageElement complete/naturalWidth/srcset + non-bubbling load event (e.g. X.com fade-in avatars)
        auto img_js = ft::create_quickjs_engine();
        ft::DomDocument idoc;
        idoc.url = "https://x.com/";
        idoc.parse_html("<!doctype html><html><body><img id='av' src='https://pbs.twimg.com/a.jpg' data-loading=''></body></html>");
        img_js->reset(&idoc);
        img_js->eval(R"JS(
            window.__winLoad = 0;
            window.addEventListener('load', () => { window.__winLoad++; });
            const av = document.getElementById('av');
            window.__beforeComplete = av.complete;
            av.srcset = 'https://pbs.twimg.com/a.jpg 2x';
            av.sizes = '40px';
            av.addEventListener('load', (e) => { delete e.currentTarget.dataset.loading; });
        )JS", "<img-load-test>");
        ft::DomNode *av = idoc.get_element_by_id("av");
        av->img_complete = true;
        av->img_natural_w = 400;
        av->img_natural_h = 400;
        img_js->dispatch_event(av, "load");
        auto img_chk = img_js->eval(
            "[window.__beforeComplete, av.complete, av.naturalWidth, av.naturalHeight, "
            "av.getAttribute('srcset'), av.hasAttribute('data-loading'), window.__winLoad].join('|')",
            "<img-load-chk>");
        check(img_chk.ok && img_chk.value == "false|true|400|400|https://pbs.twimg.com/a.jpg 2x|false|0",
              "HTMLImageElement complete/naturalWidth/srcset and non-bubbling load event");
    }

    printf("\nHeadless self-test complete: %d failure(s).\n", fails);
    return fails == 0 ? 0 : 1;
}

// End-to-end headless multi-turn chat test against a live llama.cpp server URL.
int run_headless_chat_test(const std::string &url, int turns) {
    ft::NetClient net(6);
    ft::NetResponse doc_resp = net.get_sync(url);
    if (!doc_resp.ok || doc_resp.status < 200 || doc_resp.status >= 300) {
        fprintf(stderr, "[CHAT-TEST] Failed to fetch %s: status=%d err=%s\n",
                url.c_str(), doc_resp.status, doc_resp.error.c_str());
        return 1;
    }

    ft::DomDocument doc;
    doc.url = doc_resp.final_url.empty() ? url : doc_resp.final_url;
    doc.parse_html(doc_resp.body);

    auto js = ft::create_quickjs_engine();
    std::mutex q_mtx;
    std::deque<std::function<void()>> main_queue;
    auto post_main = [&](std::function<void()> fn) {
        std::lock_guard<std::mutex> lk(q_mtx);
        main_queue.push_back(std::move(fn));
    };

    std::unordered_map<uint64_t, std::shared_ptr<std::atomic<bool>>> aborts;
    std::unordered_map<std::string, std::string> mod_cache;
    int completions_started = 0;
    int completions_finished = 0;
    int error_count = 0;

    ft::JsHostCallbacks cb;
    cb.on_console = [&](ft::ConsoleLevel lvl, const std::string &msg) {
        const char *tag = lvl == ft::ConsoleLevel::Error ? "ERR"
                        : lvl == ft::ConsoleLevel::Warn  ? "WARN" : "LOG";
        fprintf(stderr, "[chat:%s] %s\n", tag, msg.c_str());
        if (lvl == ft::ConsoleLevel::Error) ++error_count;
    };
    cb.on_fetch = [&](uint64_t fid, ft::NetRequest req) {
        bool is_comp = req.url.find("/v1/chat/completions") != std::string::npos && req.method == "POST";
        if (is_comp) {
            ++completions_started;
            fprintf(stderr, "[chat:NET] POST %s (completion #%d, body=%zuB)\n",
                    req.url.c_str(), completions_started, req.body.size());
        }
        std::shared_ptr<std::atomic<bool>> flag(new std::atomic<bool>(false));
        std::shared_ptr<std::atomic<bool>> hdrs_sent(new std::atomic<bool>(false));
        aborts[fid] = flag;
        req.abort_flag = flag;
        req.on_headers = [&, fid, hdrs_sent](int status, const std::string &furl,
                                             const std::vector<std::pair<std::string, std::string>> &hdrs) {
            hdrs_sent->store(true);
            post_main([&, fid, status, furl, hdrs]() {
                js->deliver_fetch_headers(fid, status, furl, hdrs);
            });
        };
        req.on_chunk = [&, fid](const char *data, size_t len) {
            std::string chunk(data, len);
            post_main([&, fid, chunk = std::move(chunk)]() {
                js->deliver_fetch_chunk(fid, chunk.data(), chunk.size());
            });
        };
        net.fetch_async(std::move(req), [&, fid, is_comp, hdrs_sent](ft::NetResponse resp) mutable {
            post_main([&, fid, is_comp, hdrs_sent, resp = std::move(resp)]() mutable {
                aborts.erase(fid);
                if (is_comp) {
                    ++completions_finished;
                    fprintf(stderr, "[chat:NET] completion #%d done: ok=%d status=%d bytes=%zu ms=%.0f err=%s\n",
                            completions_finished, resp.ok ? 1 : 0, resp.status,
                            resp.received_bytes, resp.elapsed_ms, resp.error.c_str());
                }
                if (hdrs_sent->load()) js->deliver_fetch_end(fid, resp.ok, resp.error);
                else js->deliver_fetch(fid, resp);
            });
        });
    };
    cb.on_fetch_abort = [&](uint64_t fid) {
        auto it = aborts.find(fid);
        if (it != aborts.end()) {
            if (it->second) it->second->store(true);
            aborts.erase(it);
        }
    };
    cb.on_fetch_module = [&](const std::string &mod_url, std::string &code_out) -> bool {
        auto it = mod_cache.find(mod_url);
        if (it != mod_cache.end()) { code_out = it->second; return true; }
        ft::NetResponse r = net.get_sync(mod_url, doc.url);
        if (!r.ok || r.status < 200 || r.status >= 300) return false;
        mod_cache[mod_url] = r.body;
        code_out = std::move(r.body);
        return true;
    };
    std::string live_attach_path = "/tmp/ft_live_attach.txt";
    bool live_file_dialog_called = false;
    cb.viewport_width = []() { return 1200; };
    cb.viewport_height = []() { return 800; };
    cb.on_file_dialog = [&](bool, const std::string &) -> std::vector<std::string> {
        live_file_dialog_called = true;
        return { live_attach_path };
    };

    js->set_callbacks(cb);
    js->reset(&doc);

    auto pump = [&](int ms_budget) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms_budget);
        while (std::chrono::steady_clock::now() < deadline) {
            bool did_work = false;
            {
                std::deque<std::function<void()>> batch;
                {
                    std::lock_guard<std::mutex> lk(q_mtx);
                    batch.swap(main_queue);
                }
                for (auto &fn : batch) { fn(); did_work = true; }
            }
            if (js->tick_timers()) did_work = true;
            js->pump_microtasks();
            if (!did_work) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };

    // Execute inline/external scripts
    for (const auto &sc : doc.collect_scripts()) {
        std::string code = sc.code;
        if (!sc.src.empty()) {
            auto r = net.get_sync(sc.src, doc.url);
            if (r.ok) code = r.body;
        }
        if (!code.empty()) {
            js->set_current_script(sc.node);
            js->eval(code, sc.src.empty() ? doc.base_url() : sc.src, sc.is_module);
            js->set_current_script(nullptr);
        }
    }
    js->dispatch_lifecycle("DOMContentLoaded");
    js->dispatch_lifecycle("load");

    // Wait for composer to mount (up to 10s)
    ft::DomNode *composer = nullptr;
    for (int i = 0; i < 100 && !composer; ++i) {
        pump(100);
        composer = doc.query_selector("[contenteditable='true']");
    }
    if (!composer) {
        fprintf(stderr, "[CHAT-TEST] FAIL: composer [contenteditable='true'] did not mount\n");
        for (auto &kv : aborts) if (kv.second) kv.second->store(true);
        return 1;
    }
    printf("[CHAT-TEST] Composer mounted cleanly.\n");
    // Wait for initial /props and /models fetches to settle before submitting turn 1
    for (int i = 0; i < 50 && !aborts.empty(); ++i)
        pump(100);
    pump(250);

    const char *prompts[] = {
        "Reply with exactly one word: ALPHA",
        "Reply with exactly one word: BETA",
        "Reply with exactly one word: GAMMA"
    };
    const char *expected_words[] = { "ALPHA", "BETA", "GAMMA" };
    int total_turns = std::clamp(turns, 1, 3);
    for (int t = 0; t < total_turns; ++t) {
        int before_started = completions_started;
        int before_finished = completions_finished;
        composer = doc.query_selector("[contenteditable='true']");
        if (!composer) {
            fprintf(stderr, "[CHAT-TEST] FAIL: composer missing before turn %d\n", t + 1);
            for (auto &kv : aborts) if (kv.second) kv.second->store(true);
            return 1;
        }
        printf("[CHAT-TEST] Sending turn %d: %s\n", t + 1, prompts[t]);
        js->sync_contenteditable(composer, prompts[t]);
        if (t == 1) {
            // Exercise Send button click -> form submit path on Turn 2 (matching PageView)
            ft::DomNode *send_btn = doc.query_selector("button[type='submit']");
            if (send_btn) {
                if (send_btn->has_attr("disabled")) {
                    fprintf(stderr, "[CHAT-TEST] FAIL: Send button still has disabled='%s' after sync_contenteditable\n",
                            send_btn->get_attr("disabled").c_str());
                    for (auto &kv : aborts) if (kv.second) kv.second->store(true);
                    return 1;
                }
                printf("[CHAT-TEST]   (via submit button click, disabled=false)\n");
                bool prevented = js->dispatch_event(send_btn, "click");
                if (!prevented) {
                    if (ft::DomNode *form = send_btn->closest_tag("form"))
                        js->dispatch_event(form, "submit");
                }
            } else {
                js->dispatch_key_event(composer, "keydown", "Enter");
            }
        } else {
            // Exercise Enter key path on Turn 1 and Turn 3
            js->dispatch_key_event(composer, "keydown", "Enter");
        }

        // Wait up to 60s for completion to start and finish
        bool started = false, finished = false;
        for (int i = 0; i < 600; ++i) {
            pump(100);
            if (completions_started > before_started) started = true;
            if (completions_finished > before_finished) {
                finished = true;
                pump(400); // allow post-stream DB save + UI update
                break;
            }
        }
        if (!started || !finished) {
            fprintf(stderr, "[CHAT-TEST] FAIL on turn %d: started=%d finished=%d\n",
                    t + 1, started ? 1 : 0, finished ? 1 : 0);
            for (auto &kv : aborts) if (kv.second) kv.second->store(true);
            return 1;
        }
        std::string body_txt = doc.body() ? doc.body()->text_content() : "";
        bool has_prompt = body_txt.find(prompts[t]) != std::string::npos;
        size_t word_hits = 0;
        size_t pos = 0;
        while ((pos = body_txt.find(expected_words[t], pos)) != std::string::npos) {
            ++word_hits;
            pos += std::strlen(expected_words[t]);
        }
        composer = doc.query_selector("[contenteditable='true']");
        std::string ce_txt = composer ? composer->text_content() : "";
        bool cleared = ce_txt.empty() || ce_txt.find("Type a message") != std::string::npos;
        printf("[CHAT-TEST] Turn %d completed! prompt_in_dom=%d word_hits=%zu composer_cleared=%d body_len=%zu errors=%d\n",
               t + 1, has_prompt ? 1 : 0, word_hits, cleared ? 1 : 0, body_txt.size(), error_count);
        if (!has_prompt || word_hits < 2 || !cleared) {
            fprintf(stderr, "[CHAT-TEST] FAIL on turn %d verification (has_prompt=%d word_hits=%zu cleared=%d ce='%s')\n",
                    t + 1, has_prompt ? 1 : 0, word_hits, cleared ? 1 : 0, ce_txt.c_str());
            for (auto &kv : aborts) if (kv.second) kv.second->store(true);
            return 1;
        }
    }

    // Exercise the "+" dropdown menu (open, positioning, Escape/outside close, Add files, System message)
    {
        auto open_plus_menu = [&]() -> bool {
            ft::DomNode *plus_btn = doc.query_selector(".file-upload-button");
            if (!plus_btn) {
                fprintf(stderr, "[CHAT-TEST] FAIL: .file-upload-button not found\n");
                return false;
            }
            plus_btn->layout_x = 180.f; plus_btn->layout_y = 680.f;
            plus_btn->layout_w = 32.f;  plus_btn->layout_h = 32.f;
            plus_btn->has_layout_rect = true;
            js->dispatch_pointer_event(plus_btn, "pointerdown", 196.f, 696.f, 0, 1, 1);
            js->dispatch_pointer_event(plus_btn, "mousedown",   196.f, 696.f, 0, 1, 1);
            js->dispatch_pointer_event(plus_btn, "pointerup",   196.f, 696.f, 0, 0, 1);
            js->dispatch_pointer_event(plus_btn, "mouseup",     196.f, 696.f, 0, 0, 1);
            js->dispatch_pointer_event(plus_btn, "click",       196.f, 696.f, 0, 0, 1);
            pump(300);
            return true;
        };

        if (!open_plus_menu()) {
            for (auto &kv : aborts) if (kv.second) kv.second->store(true);
            return 1;
        }
        ft::DomNode *wrapper = doc.query_selector("[data-bits-floating-content-wrapper]");
        ft::DomNode *content = doc.query_selector("[data-slot='dropdown-menu-content']");
        if (!wrapper || !content) {
            fprintf(stderr, "[CHAT-TEST] FAIL: + menu did not mount (wrapper=%d content=%d)\n",
                    wrapper ? 1 : 0, content ? 1 : 0);
            for (auto &kv : aborts) if (kv.second) kv.second->store(true);
            return 1;
        }
        std::string wstyle = wrapper->get_attr("style");
        std::string mtext = content->text_content();
        bool vis_hidden = wstyle.find("visibility: hidden") != std::string::npos ||
                          wstyle.find("visibility:hidden") != std::string::npos;
        bool offscreen = wstyle.find("-200%") != std::string::npos;
        bool has_translate = wstyle.find("translate(") != std::string::npos;
        printf("[CHAT-TEST] + menu opened! style='%s' text='%s'\n", wstyle.c_str(), mtext.c_str());
        if (vis_hidden || offscreen || !has_translate || mtext.empty()) {
            fprintf(stderr, "[CHAT-TEST] FAIL: + menu hidden or unpositioned (vis_hidden=%d offscreen=%d translate=%d)\n",
                    vis_hidden ? 1 : 0, offscreen ? 1 : 0, has_translate ? 1 : 0);
            for (auto &kv : aborts) if (kv.second) kv.second->store(true);
            return 1;
        }

        // Escape should close the menu
        js->dispatch_key_event(nullptr, "keydown", "Escape");
        pump(250);
        if (doc.query_selector("[data-slot='dropdown-menu-content']") != nullptr) {
            fprintf(stderr, "[CHAT-TEST] FAIL: Escape did not close + menu\n");
            for (auto &kv : aborts) if (kv.second) kv.second->store(true);
            return 1;
        }
        printf("[CHAT-TEST] + menu closed cleanly on Escape.\n");

        // Re-open and test outside pointerdown dismissal
        if (!open_plus_menu()) {
            for (auto &kv : aborts) if (kv.second) kv.second->store(true);
            return 1;
        }
        if (ft::DomNode *mc = doc.query_selector("[data-slot='dropdown-menu-content']")) {
            mc->layout_x = 180.f; mc->layout_y = 560.f; mc->layout_w = 200.f; mc->layout_h = 100.f;
            mc->has_layout_rect = true;
        }
        js->dispatch_pointer_event(doc.body(), "pointerdown", 10.f, 10.f, 0, 1, 1);
        js->dispatch_pointer_event(doc.body(), "mousedown",   10.f, 10.f, 0, 1, 1);
        js->dispatch_pointer_event(doc.body(), "pointerup",   10.f, 10.f, 0, 0, 1);
        js->dispatch_pointer_event(doc.body(), "mouseup",     10.f, 10.f, 0, 0, 1);
        pump(250);
        if (doc.query_selector("[data-slot='dropdown-menu-content']") != nullptr) {
            fprintf(stderr, "[CHAT-TEST] FAIL: outside click did not close + menu\n");
            for (auto &kv : aborts) if (kv.second) kv.second->store(true);
            return 1;
        }
        printf("[CHAT-TEST] + menu closed cleanly on outside pointerdown.\n");

        // Re-open and test "Add files" item -> native file picker -> FileReader -> attachment chip
        {
            std::ofstream ofs(live_attach_path, std::ios::binary | std::ios::trunc);
            ofs << "Attached test content for Fourty-Two.\n";
        }
        if (!open_plus_menu()) {
            std::remove(live_attach_path.c_str());
            for (auto &kv : aborts) if (kv.second) kv.second->store(true);
            return 1;
        }
        auto items = doc.query_selector_all("[role='menuitem']");
        ft::DomNode *attach_item = nullptr;
        for (ft::DomNode *it : items) {
            std::string t = it->text_content();
            if (t.find("file") != std::string::npos || t.find("File") != std::string::npos ||
                t.find("Attach") != std::string::npos || t.find("Upload") != std::string::npos) {
                attach_item = it;
                break;
            }
        }
        if (!attach_item && !items.empty()) attach_item = items[0];
        if (!attach_item) {
            std::remove(live_attach_path.c_str());
            fprintf(stderr, "[CHAT-TEST] FAIL: no menuitem found in + menu\n");
            for (auto &kv : aborts) if (kv.second) kv.second->store(true);
            return 1;
        }
        if (ft::DomNode *mc = doc.query_selector("[data-slot='dropdown-menu-content']")) {
            mc->layout_x = 180.f; mc->layout_y = 560.f; mc->layout_w = 200.f; mc->layout_h = 100.f;
            mc->has_layout_rect = true;
        }
        js->dispatch_pointer_event(attach_item, "pointerdown", 220.f, 580.f, 0, 1, 1);
        js->dispatch_pointer_event(attach_item, "mousedown",   220.f, 580.f, 0, 1, 1);
        js->dispatch_pointer_event(attach_item, "pointerup",   220.f, 580.f, 0, 0, 1);
        js->dispatch_pointer_event(attach_item, "mouseup",     220.f, 580.f, 0, 0, 1);
        js->dispatch_pointer_event(attach_item, "click",       220.f, 580.f, 0, 0, 1);
        pump(500);
        std::remove(live_attach_path.c_str());
        std::string body_after_attach = doc.body() ? doc.body()->text_content() : "";
        bool attached_in_dom = body_after_attach.find("ft_live_attach.txt") != std::string::npos;
        printf("[CHAT-TEST] Add files item clicked: dialog_called=%d attached_in_dom=%d errors=%d\n",
               live_file_dialog_called ? 1 : 0, attached_in_dom ? 1 : 0, error_count);
        if (!live_file_dialog_called || !attached_in_dom) {
            fprintf(stderr, "[CHAT-TEST] FAIL: file attachment did not complete\n");
            for (auto &kv : aborts) if (kv.second) kv.second->store(true);
            return 1;
        }

        // Re-open and test "System message" item
        if (!open_plus_menu()) {
            for (auto &kv : aborts) if (kv.second) kv.second->store(true);
            return 1;
        }
        ft::DomNode *sys_item = nullptr;
        for (ft::DomNode *it : doc.query_selector_all("[role='menuitem']")) {
            if (it->text_content().find("System") != std::string::npos) {
                sys_item = it;
                break;
            }
        }
        if (sys_item) {
            if (ft::DomNode *mc = doc.query_selector("[data-slot='dropdown-menu-content']")) {
                mc->layout_x = 180.f; mc->layout_y = 560.f; mc->layout_w = 200.f; mc->layout_h = 100.f;
                mc->has_layout_rect = true;
            }
            js->dispatch_pointer_event(sys_item, "pointerdown", 220.f, 610.f, 0, 1, 1);
            js->dispatch_pointer_event(sys_item, "mousedown",   220.f, 610.f, 0, 1, 1);
            js->dispatch_pointer_event(sys_item, "pointerup",   220.f, 610.f, 0, 0, 1);
            js->dispatch_pointer_event(sys_item, "mouseup",     220.f, 610.f, 0, 0, 1);
            js->dispatch_pointer_event(sys_item, "click",       220.f, 610.f, 0, 0, 1);
            pump(400);
            bool menu_closed = (doc.query_selector("[data-slot='dropdown-menu-content']") == nullptr);
            std::string body_after_sys = doc.body() ? doc.body()->text_content() : "";
            bool sys_ui_present = body_after_sys.find("System") != std::string::npos ||
                                  body_after_sys.find("system") != std::string::npos;
            printf("[CHAT-TEST] System message clicked: menu_closed=%d sys_ui_present=%d errors=%d\n",
                   menu_closed ? 1 : 0, sys_ui_present ? 1 : 0, error_count);
            if (!menu_closed || !sys_ui_present) {
                fprintf(stderr, "[CHAT-TEST] FAIL: System message action did not activate\n");
                for (auto &kv : aborts) if (kv.second) kv.second->store(true);
                return 1;
            }
        }
    }

    if (error_count > 0) {
        fprintf(stderr, "[CHAT-TEST] FAIL: %d console error(s) occurred\n", error_count);
        for (auto &kv : aborts) if (kv.second) kv.second->store(true);
        return 1;
    }

    // Abort any lingering background SSE streams before NetClient destructor
    for (auto &kv : aborts) if (kv.second) kv.second->store(true);
    printf("[CHAT-TEST] PASS: %d/%d turns succeeded (completions=%d, console_errors=%d)\n",
           total_turns, total_turns, completions_finished, error_count);
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    std::string initial_url = "about:home";
    std::string screenshot_path;
    std::string screenshot_click;
    std::string perf_prompt;
    int init_w = 1240, init_h = 860;
    bool fixed_size = false;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--headless-test") == 0) {
            return run_headless_self_test();
        } else if (std::strcmp(argv[i], "--headless-chat-test") == 0 && i + 1 < argc) {
            std::string chat_url = argv[++i];
            int turns = 3;
            if (i + 1 < argc && argv[i + 1][0] >= '1' && argv[i + 1][0] <= '9')
                turns = std::atoi(argv[++i]);
            return run_headless_chat_test(chat_url, turns);
        } else if (std::strcmp(argv[i], "--screenshot") == 0 && i + 1 < argc) {
            screenshot_path = argv[++i];
        } else if (std::strcmp(argv[i], "--screenshot-click") == 0 && i + 1 < argc) {
            screenshot_click = argv[++i];
        } else if (std::strcmp(argv[i], "--size") == 0 && i + 1 < argc) {
            int w = 0, h = 0;
            if (std::sscanf(argv[++i], "%dx%d", &w, &h) == 2 && w >= 320 && h >= 240) {
                init_w = w;
                init_h = h;
                fixed_size = true;
            }
        } else if (std::strcmp(argv[i], "--perf-prompt") == 0 && i + 1 < argc) {
            perf_prompt = argv[++i];
        } else if (argv[i][0] != '-') {
            initial_url = argv[i];
        }
    }

    try {
        nanogui::init();
        {
            nanogui::ref<ft::BrowserApp> app = new ft::BrowserApp(initial_url, init_w, init_h, !fixed_size);
            if (!screenshot_path.empty())
                app->set_screenshot_path(screenshot_path);
            if (!screenshot_click.empty())
                app->set_screenshot_click(screenshot_click);
            if (!perf_prompt.empty())
                app->set_perf_prompt(perf_prompt);
            app->set_visible(true);
            app->perform_layout();
            app->redraw();
            nanogui::mainloop(-1);
        }
        nanogui::shutdown();
    } catch (const std::exception &e) {
        fprintf(stderr, "fourty-two fatal error: %s\n", e.what());
        return 1;
    }
    return 0;
}
