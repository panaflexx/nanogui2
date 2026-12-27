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
#include "net.h"
#include "url.h"

#include <nanogui/nanogui.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>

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
    check(html_cs.vars["--accent"] == "#2563eb", "CSS :root custom property");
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
        var idbOpen = indexedDB.open('fourty-two-selftest', 1);
        idbOpen.onupgradeneeded = function(e) {
            e.target.result.createObjectStore('items', { keyPath: 'id' });
        };
        idbOpen.onsuccess = function(e) {
            var db = e.target.result;
            var tx = db.transaction('items', 'readwrite');
            var store = tx.objectStore('items');
            store.put({ id: 1, value: 'first' });
            store.get(1).onsuccess = function(ev) {
                store.put({ id: ev.target.result.id, value: 'second' });
            };
            tx.oncomplete = function() {
                idbOutcome = 'complete';
                var read = db.transaction('items', 'readonly');
                read.objectStore('items').get(1).onsuccess = function(ev) {
                    idbValue = ev.target.result.value;
                };
            };
            tx.commit();
        };
    )JS", "<indexeddb-test>");
    if (!idb_init.ok) fprintf(stderr, "IndexedDB test error: %s\n", idb_init.error.c_str());
    check(idb_init.ok, "IndexedDB transaction test setup");
    for (int i = 0; i < 40; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        js->tick_timers();
    }
    auto idb_outcome = js->eval("idbOutcome", "<indexeddb-test>");
    auto idb_value = js->eval("idbValue", "<indexeddb-test>");
    check(idb_outcome.ok && idb_outcome.value == "complete", "IndexedDB sequential transaction completion");
    check(idb_value.ok && idb_value.value == "second", "IndexedDB sequential writes");

    printf("\nHeadless self-test complete: %d failure(s).\n", fails);
    return fails == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char **argv) {
    std::string initial_url = "about:home";
    std::string screenshot_path;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--headless-test") == 0) {
            return run_headless_self_test();
        } else if (std::strcmp(argv[i], "--screenshot") == 0 && i + 1 < argc) {
            screenshot_path = argv[++i];
        } else if (argv[i][0] != '-') {
            initial_url = argv[i];
        }
    }

    try {
        nanogui::init();
        {
            nanogui::ref<ft::BrowserApp> app = new ft::BrowserApp(initial_url);
            if (!screenshot_path.empty())
                app->set_screenshot_path(screenshot_path);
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
