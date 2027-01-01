/*
 * fourty-two/net.cpp — libcurl HTTP/2 + TLS + compression + cookie client.
 */
#include "net.h"
#include "url.h"

#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>
#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace ft {

static std::string to_lower_copy(std::string s) {
    for (char &c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

static std::string trim_copy(const std::string &s) {
    size_t a = 0;
    while (a < s.size() && std::isspace((unsigned char)s[a])) ++a;
    size_t b = s.size();
    while (b > a && std::isspace((unsigned char)s[b - 1])) --b;
    return s.substr(a, b - a);
}

std::string NetResponse::header(const std::string &name_lower) const {
    for (const auto &kv : headers) {
        if (kv.first == name_lower)
            return kv.second;
    }
    return {};
}

// ---------------------------------------------------------------------------
// Global libcurl initialization (once per process)
// ---------------------------------------------------------------------------
static void ensure_curl_global() {
    static struct CurlGlobalInit {
        CurlGlobalInit()  { curl_global_init(CURL_GLOBAL_DEFAULT); }
        ~CurlGlobalInit() { curl_global_cleanup(); }
    } g_init;
    (void)g_init;
}

static void share_lock_cb(CURL *, curl_lock_data, curl_lock_access, void *userptr) {
    auto *mtx = static_cast<std::mutex *>(userptr);
    mtx->lock();
}

static void share_unlock_cb(CURL *, curl_lock_data, void *userptr) {
    auto *mtx = static_cast<std::mutex *>(userptr);
    mtx->unlock();
}

std::string NetClient::default_cookie_path() {
    const char *xdg = std::getenv("XDG_CONFIG_HOME");
    std::string base;
    if (xdg && xdg[0]) {
        base = std::string(xdg) + "/fourty-two";
    } else if (const char *home = std::getenv("HOME"); home && home[0]) {
        base = std::string(home) + "/.config/fourty-two";
    } else {
        return {};
    }
#ifndef _WIN32
    ::mkdir(base.c_str(), 0700);
#endif
    return base + "/cookies.txt";
}

static std::string default_http_cache_dir() {
    const char *xdg = std::getenv("XDG_CACHE_HOME");
    std::string root;
    if (xdg && xdg[0]) {
        root = std::string(xdg) + "/fourty-two";
    } else if (const char *home = std::getenv("HOME"); home && home[0]) {
        std::string cache_parent = std::string(home) + "/.cache";
#ifndef _WIN32
        ::mkdir(cache_parent.c_str(), 0700);
#endif
        root = cache_parent + "/fourty-two";
    } else {
        return {};
    }
#ifndef _WIN32
    ::mkdir(root.c_str(), 0700);
    std::string dir = root + "/http";
    ::mkdir(dir.c_str(), 0700);
    return dir;
#else
    return {};
#endif
}

static std::string hash_url_128(const std::string &url) {
    uint64_t h1 = 14695981039346656037ULL;
    uint64_t h2 = 0xcbf29ce484222325ULL ^ 0x9e3779b97f4a7c15ULL;
    for (unsigned char c : url) {
        h1 ^= c; h1 *= 1099511628211ULL;
        h2 ^= (uint64_t)(c + 0x55); h2 *= 1099511628211ULL;
        h2 = (h2 << 13) | (h2 >> 51);
    }
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%016llx%016llx.ftc",
                  (unsigned long long)h1, (unsigned long long)h2);
    return std::string(buf);
}

NetClient::NetClient(int worker_threads, std::string cookie_path)
    : m_cookie_path(std::move(cookie_path)) {
    if (!m_cookie_path.empty())
        m_cache_dir = default_http_cache_dir();
    ensure_curl_global();
    CURLSH *sh = curl_share_init();
    if (sh) {
        curl_share_setopt(sh, CURLSHOPT_SHARE, CURL_LOCK_DATA_COOKIE);
        curl_share_setopt(sh, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
        curl_share_setopt(sh, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
        curl_share_setopt(sh, CURLSHOPT_LOCKFUNC, share_lock_cb);
        curl_share_setopt(sh, CURLSHOPT_UNLOCKFUNC, share_unlock_cb);
        curl_share_setopt(sh, CURLSHOPT_USERDATA, &m_share_mtx);
        m_share = sh;
    }
    // Preload persisted cookies into the shared cookie store once
    if (!m_cookie_path.empty() && m_share) {
        CURL *loader = curl_easy_init();
        if (loader) {
            curl_easy_setopt(loader, CURLOPT_SHARE, static_cast<CURLSH *>(m_share));
            curl_easy_setopt(loader, CURLOPT_COOKIEFILE, m_cookie_path.c_str());
            // Trigger cookiefile read without a network request via COOKIELIST flush
            struct curl_slist *cookies = nullptr;
            curl_easy_getinfo(loader, CURLINFO_COOKIELIST, &cookies);
            if (cookies) curl_slist_free_all(cookies);
            curl_easy_cleanup(loader);
            m_cookies_loaded = true;
        }
    }
    worker_threads = std::clamp(worker_threads, 1, 16);
    m_workers.reserve((size_t)worker_threads);
    for (int i = 0; i < worker_threads; ++i)
        m_workers.emplace_back([this]() { worker_loop(); });
}

NetClient::~NetClient() {
    m_stop.store(true);
    m_q_cv.notify_all();
    {
        std::lock_guard<std::mutex> lk(m_stream_mtx);
        for (auto &flag : m_stream_aborts)
            if (flag) flag->store(true);
    }
    for (auto &t : m_workers)
        if (t.joinable()) t.join();
    {
        std::unique_lock<std::mutex> lk(m_stream_mtx);
        m_stream_cv.wait(lk, [this]() { return m_active_streams == 0; });
    }
    {
        std::lock_guard<std::mutex> lk(m_pool_mtx);
        for (void *h : m_curl_pool)
            curl_easy_cleanup(static_cast<CURL *>(h));
        m_curl_pool.clear();
    }
    // Flush shared cookies to disk on clean shutdown
    if (!m_cookie_path.empty() && m_share) {
        CURL *flusher = curl_easy_init();
        if (flusher) {
            curl_easy_setopt(flusher, CURLOPT_SHARE, static_cast<CURLSH *>(m_share));
            curl_easy_setopt(flusher, CURLOPT_COOKIEJAR, m_cookie_path.c_str());
            curl_easy_cleanup(flusher); // cleanup writes COOKIEJAR
        }
    }
    if (m_share) {
        curl_share_cleanup(static_cast<CURLSH *>(m_share));
        m_share = nullptr;
    }
}

void *NetClient::acquire_curl() {
    {
        std::lock_guard<std::mutex> lk(m_pool_mtx);
        if (!m_curl_pool.empty()) {
            void *h = m_curl_pool.back();
            m_curl_pool.pop_back();
            return h;
        }
    }
    return curl_easy_init();
}

void NetClient::release_curl(void *curl) {
    if (!curl) return;
    curl_easy_reset(static_cast<CURL *>(curl));
    std::lock_guard<std::mutex> lk(m_pool_mtx);
    if (m_curl_pool.size() < 16)
        m_curl_pool.push_back(curl);
    else
        curl_easy_cleanup(static_cast<CURL *>(curl));
}

bool NetClient::disk_cache_read(const std::string &url, NetResponse &out) const {
    if (m_cache_dir.empty()) return false;
    std::string path = m_cache_dir + "/" + hash_url_128(url);
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    char magic[8];
    int64_t expires_unix = 0;
    int32_t status = 0;
    uint32_t lens[4] = {0, 0, 0, 0}; // url, final_url, content_type, body
    if (!in.read(magic, 8) || std::memcmp(magic, "FTCACHE1", 8) != 0) return false;
    if (!in.read(reinterpret_cast<char *>(&expires_unix), sizeof(expires_unix))) return false;
    if (std::time(nullptr) >= expires_unix) return false;
    if (!in.read(reinterpret_cast<char *>(&status), sizeof(status))) return false;
    if (!in.read(reinterpret_cast<char *>(lens), sizeof(lens))) return false;
    if (lens[0] != url.size() || lens[1] > 4096 || lens[2] > 512 || lens[3] > 8u * 1024u * 1024u)
        return false;
    std::string stored_url(lens[0], '\0');
    if (lens[0] && !in.read(stored_url.data(), lens[0])) return false;
    if (stored_url != url) return false;
    std::string final_url(lens[1], '\0');
    if (lens[1] && !in.read(final_url.data(), lens[1])) return false;
    std::string ct(lens[2], '\0');
    if (lens[2] && !in.read(ct.data(), lens[2])) return false;
    std::string body(lens[3], '\0');
    if (lens[3] && !in.read(body.data(), lens[3])) return false;
    out = NetResponse{};
    out.ok = true;
    out.status = status;
    out.final_url = std::move(final_url);
    out.content_type = std::move(ct);
    out.received_bytes = body.size();
    out.body = std::move(body);
    return true;
}

void NetClient::disk_cache_write(const std::string &url, const NetResponse &resp, long ttl_s) const {
    if (m_cache_dir.empty() || url.size() > 4096 || resp.final_url.size() > 4096 ||
        resp.content_type.size() > 512 || resp.body.size() > 8u * 1024u * 1024u)
        return;
    std::string path = m_cache_dir + "/" + hash_url_128(url);
    static std::atomic<uint64_t> s_tmp_seq{0};
    std::string tmp = path + "." + std::to_string(++s_tmp_seq) + ".tmp";
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) return;
    const char magic[8] = {'F','T','C','A','C','H','E','1'};
    int64_t expires_unix = (int64_t)std::time(nullptr) + std::min(ttl_s, 86400L * 7);
    int32_t status = resp.status;
    uint32_t lens[4] = {
        (uint32_t)url.size(),
        (uint32_t)resp.final_url.size(),
        (uint32_t)resp.content_type.size(),
        (uint32_t)resp.body.size()
    };
    out.write(magic, 8);
    out.write(reinterpret_cast<const char *>(&expires_unix), sizeof(expires_unix));
    out.write(reinterpret_cast<const char *>(&status), sizeof(status));
    out.write(reinterpret_cast<const char *>(lens), sizeof(lens));
    if (lens[0]) out.write(url.data(), lens[0]);
    if (lens[1]) out.write(resp.final_url.data(), lens[1]);
    if (lens[2]) out.write(resp.content_type.data(), lens[2]);
    if (lens[3]) out.write(resp.body.data(), lens[3]);
    out.flush();
    bool ok = (bool)out;
    out.close();
    if (ok) {
        if (std::rename(tmp.c_str(), path.c_str()) != 0)
            std::remove(tmp.c_str());
    } else {
        std::remove(tmp.c_str());
    }
}

void NetClient::worker_loop() {
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lk(m_q_mtx);
            m_q_cv.wait(lk, [this]() { return m_stop.load() || !m_queue.empty(); });
            if (m_stop.load() && m_queue.empty())
                return;
            job = std::move(m_queue.front());
            m_queue.pop_front();
        }
        NetResponse resp = fetch_sync(job.req);
        if (job.cb) job.cb(std::move(resp));
    }
}

void NetClient::fetch_async(NetRequest req, std::function<void(NetResponse)> cb) {
    if (req.on_chunk) {
        if (!req.abort_flag)
            req.abort_flag = std::make_shared<std::atomic<bool>>(false);
        auto flag = req.abort_flag;
        {
            std::lock_guard<std::mutex> lk(m_stream_mtx);
            if (m_stop.load()) {
                flag->store(true);
                NetResponse aborted;
                aborted.ok = false;
                aborted.error = "AbortError";
                if (cb) cb(std::move(aborted));
                return;
            }
            ++m_active_streams;
            m_stream_aborts.push_back(flag);
        }
        std::thread([this, flag, req = std::move(req), cb = std::move(cb)]() mutable {
            NetResponse resp = fetch_sync(req);
            if (cb) cb(std::move(resp));
            {
                std::lock_guard<std::mutex> lk(m_stream_mtx);
                auto it = std::find(m_stream_aborts.begin(), m_stream_aborts.end(), flag);
                if (it != m_stream_aborts.end()) m_stream_aborts.erase(it);
                --m_active_streams;
            }
            m_stream_cv.notify_all();
        }).detach();
        return;
    }
    {
        std::lock_guard<std::mutex> lk(m_q_mtx);
        m_queue.push_back(Job{ std::move(req), std::move(cb) });
    }
    m_q_cv.notify_one();
}

NetResponse NetClient::get_sync(const std::string &url, const std::string &referer) {
    NetRequest req;
    req.url = url;
    req.referer = referer;
    return fetch_sync(req);
}

// ---------------------------------------------------------------------------
// Built-in about: pages
// ---------------------------------------------------------------------------
bool NetClient::builtin_page(const std::string &url, NetResponse &resp) {
    if (url.rfind("about:", 0) != 0)
        return false;
    resp.ok = true;
    resp.status = 200;
    resp.final_url = url;
    resp.content_type = "text/html; charset=utf-8";

    if (url == "about:blank") {
        resp.body = "<!doctype html><html><head><title>Blank</title></head><body></body></html>";
        return true;
    }

    if (url == "about:test") {
        resp.body = R"HTML(<!doctype html>
<html>
<head>
  <title>Fourty-Two — Engine Test</title>
  <style>
    :root {
      --bg: #f6f8fb;
      --card: #ffffff;
      --accent: #2563eb;
      --ink: #1e293b;
      --muted: #64748b;
    }
    body { background: var(--bg); color: var(--ink); font-size: 15px; margin: 0; padding: 18px 24px; }
    .wrap { max-width: 820px; margin: 0 auto; }
    .card { background: var(--card); border: 1px solid #e2e8f0; border-radius: 10px; padding: 14px 18px; margin-bottom: 12px; }
    .row { display: flex; flex-direction: row; gap: 12px; align-items: center; }
    .pill { background: var(--accent); color: #ffffff; padding: 6px 12px; border-radius: 6px; font-weight: bold; }
    .muted { color: var(--muted); font-size: 14px; }
    .done { color: #16a34a; font-weight: bold; }
  </style>
</head>
<body>
  <div class="wrap">
    <h1>Fourty-Two Self-Test</h1>
    <p class="muted">Testing mutable DOM, CSS variables, Flexbox, HTML forms, and QuickJS-NG.</p>

    <div class="card">
      <h2>1. Live DOM &amp; Events (QuickJS-NG)</h2>
      <div class="row">
        <button id="inc-btn">Increment</button>
        <button id="add-btn">Add Item</button>
        <button id="style-btn">Toggle Highlight</button>
        <span id="counter" class="pill">Count: 0</span>
      </div>
      <ul id="items">
        <li>Initial item from HTML</li>
      </ul>
    </div>

    <div class="card">
      <h2>2. Forms &amp; Input Sync</h2>
      <form id="demo-form">
        <div class="row">
          <input id="name-input" type="text" placeholder="Type your name..." value="Arthur Dent">
          <input id="agree-cb" type="checkbox" checked>
          <button type="submit">Greet</button>
        </div>
      </form>
      <p id="greet-out" class="muted">Submit the form to test JS preventDefault() + input values.</p>
    </div>

    <div class="card">
      <h2>3. Timers &amp; Promises</h2>
      <p id="timer-out">Waiting for setTimeout...</p>
      <p id="promise-out">Waiting for Promise microtask...</p>
    </div>

    <div class="card">
      <h2>4. Embedded &lt;iframe&gt; (srcdoc + independent QuickJS-NG realm)</h2>
      <iframe id="demo-frame" width="100%" height="96"
        srcdoc="<!doctype html><html><body style='margin:10px;background:#eff6ff;color:#1e3a8a;font-size:15px'><p style='margin:0 0 8px 0'><b>Hello from inside an &amp;lt;iframe&amp;gt;!</b></p><div style='display:flex;gap:10px;align-items:center'><button id='fbtn'>Click inside iframe</button><span id='fout'>Clicks: 0</span></div><script>let n=0;document.getElementById('fbtn').addEventListener('click',()=>{n++;document.getElementById('fout').textContent='Clicks: '+n;console.log('iframe clicked:',n);});</script></body></html>">
      </iframe>
    </div>

    <p><a href="about:home">&larr; Back to Home</a></p>
  </div>

  <script>
    let count = 0;
    const counter = document.getElementById('counter');
    const items = document.getElementById('items');
    let highlighted = false;

    document.getElementById('inc-btn').addEventListener('click', () => {
      count += 1;
      counter.textContent = 'Count: ' + count;
      console.log('Counter clicked:', count);
    });

    document.getElementById('add-btn').addEventListener('click', () => {
      const li = document.createElement('li');
      li.textContent = 'Dynamic DOM item #' + (items.children.length + 1);
      items.appendChild(li);
    });

    document.getElementById('style-btn').addEventListener('click', () => {
      highlighted = !highlighted;
      counter.style.backgroundColor = highlighted ? '#dc2626' : '#2563eb';
    });

    document.getElementById('demo-form').addEventListener('submit', (ev) => {
      ev.preventDefault();
      const name = document.getElementById('name-input').value || 'Traveler';
      const checked = document.getElementById('agree-cb').checked;
      const out = document.getElementById('greet-out');
      out.textContent = 'Hello, ' + name + '! Checkbox is ' + (checked ? 'checked' : 'unchecked') + '.';
      out.className = 'done';
    });

    Promise.resolve(42).then((v) => {
      const el = document.getElementById('promise-out');
      el.textContent = 'Promise resolved cleanly: ' + v;
      el.className = 'done';
    });

    setTimeout(() => {
      const el = document.getElementById('timer-out');
      el.textContent = 'setTimeout(250ms) fired!';
      el.className = 'done';
    }, 250);
  </script>
</body>
</html>)HTML";
        return true;
    }

    // Default: about:home / about:42
    resp.body = R"HTML(<!doctype html>
<html>
<head>
  <title>Fourty-Two</title>
  <style>
    :root {
      --bg: #f8fafc;
      --card: #ffffff;
      --border: #e2e8f0;
      --ink: #0f172a;
      --muted: #64748b;
      --accent: #2563eb;
    }
    body { background: var(--bg); color: var(--ink); margin: 0; padding: 36px 24px; }
    .hero { max-width: 760px; margin: 0 auto; }
    .badge { display: inline-block; background: #dbeafe; color: #1d4ed8; padding: 4px 10px; border-radius: 12px; font-size: 13px; font-weight: bold; }
    .card { background: var(--card); border: 1px solid var(--border); border-radius: 10px; padding: 18px 20px; margin-top: 16px; }
    .links { display: flex; flex-direction: row; gap: 16px; }
    .search-row { display: flex; flex-direction: row; gap: 8px; align-items: center; }
    .muted { color: var(--muted); font-size: 14px; }
  </style>
</head>
<body>
  <div class="hero">
    <p><span class="badge">FOURTY-TWO v0.1</span></p>
    <h1>Don't Panic.</h1>
    <p class="muted">From-scratch C++ browser on NanoGUI + Gumbo + Mutable DOM + CSS + libcurl + QuickJS-NG.</p>

    <div class="card">
      <form action="https://html.duckduckgo.com/html/" method="GET">
        <div class="search-row">
          <input type="search" name="q" placeholder="Search DuckDuckGo or type a URL in the address bar...">
          <button type="submit">Search</button>
        </div>
      </form>
    </div>

    <div class="card">
      <h3>Quick Links</h3>
      <ul>
        <li><a href="about:test">Engine Self-Test (DOM, CSS vars, Flexbox, Forms, QuickJS-NG)</a></li>
        <li><a href="https://news.ycombinator.com/">Hacker News</a></li>
        <li><a href="https://en.wikipedia.org/wiki/The_Hitchhiker%27s_Guide_to_the_Galaxy">Wikipedia — The Hitchhiker's Guide to the Galaxy</a></li>
        <li><a href="https://example.com/">Example.com</a></li>
        <li><a href="https://lite.cnn.com/">CNN Lite</a></li>
        <li><a href="https://text.npr.org/">NPR Text</a></li>
        <li><a href="https://lobste.rs/">Lobsters</a></li>
      </ul>
    </div>

    <div class="card">
      <h3>Shortcuts</h3>
      <p class="muted">
        <b>Ctrl+L</b> focus URL &middot;
        <b>Ctrl+T</b> new tab &middot;
        <b>Ctrl+W</b> close tab &middot;
        <b>Alt+&larr;/&rarr;</b> back/forward &middot;
        <b>Ctrl+R</b> reload &middot;
        <b>F12</b> DevTools console &middot;
        <b>Ctrl +/-/0</b> zoom
      </p>
    </div>
  </div>
</body>
</html>)HTML";
    return true;
}

// ---------------------------------------------------------------------------
// libcurl callbacks
// ---------------------------------------------------------------------------
struct WriteCtx {
    CURL        *curl = nullptr;
    std::string *body = nullptr;
    std::vector<std::pair<std::string, std::string>> *headers = nullptr;
    size_t       max_bytes = 32u * 1024u * 1024u;
    size_t       received_bytes = 0;
    bool         overflow = false;
    bool         aborted = false;
    bool         headers_emitted = false;
    int          cur_status = 0;
    std::shared_ptr<std::atomic<bool>> abort_flag;
    std::function<void(int, const std::string &, const std::vector<std::pair<std::string, std::string>> &)> on_headers;
    std::function<void(const char *, size_t)> on_chunk;

    void emit_headers_if_needed() {
        if (headers_emitted || !on_headers) return;
        headers_emitted = true;
        long code = cur_status;
        if (curl) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
        char *eff = nullptr;
        if (curl) curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &eff);
        on_headers((int)code, eff ? std::string(eff) : std::string{},
                   headers ? *headers : std::vector<std::pair<std::string, std::string>>{});
    }
};

static int curl_xfer_cb(void *clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto *w = static_cast<WriteCtx *>(clientp);
    if (w && w->abort_flag && w->abort_flag->load()) {
        w->aborted = true;
        return 1; // abort transfer
    }
    return 0;
}

static size_t curl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    size_t total = size * nmemb;
    auto *w = static_cast<WriteCtx *>(userdata);
    if (w->abort_flag && w->abort_flag->load()) {
        w->aborted = true;
        return 0;
    }
    if (w->on_chunk) {
        w->emit_headers_if_needed();
        if (total > 0) {
            w->received_bytes += total;
            w->on_chunk(ptr, total);
        }
        return total;
    }
    if (w->body->size() + total > w->max_bytes) {
        w->overflow = true;
        return 0; // abort transfer
    }
    w->body->append(ptr, total);
    return total;
}

static size_t curl_header_cb(char *buffer, size_t size, size_t nitems, void *userdata) {
    size_t total = size * nitems;
    auto *w = static_cast<WriteCtx *>(userdata);
    std::string line(buffer, total);
    if (line.rfind("HTTP/", 0) == 0) {
        // Redirect chain: keep only the final response's headers
        w->headers->clear();
        w->cur_status = 0;
        size_t sp = line.find(' ');
        if (sp != std::string::npos)
            w->cur_status = std::atoi(line.c_str() + sp + 1);
        return total;
    }
    if (line == "\r\n" || line == "\n") {
        // End of one response's headers: emit immediately for non-redirect final responses
        if (w->on_headers && w->cur_status > 0 && (w->cur_status < 300 || w->cur_status >= 400))
            w->emit_headers_if_needed();
        return total;
    }
    size_t colon = line.find(':');
    if (colon != std::string::npos) {
        std::string k = to_lower_copy(trim_copy(line.substr(0, colon)));
        std::string v = trim_copy(line.substr(colon + 1));
        if (!k.empty())
            w->headers->emplace_back(std::move(k), std::move(v));
    }
    return total;
}

NetResponse NetClient::fetch_sync(const NetRequest &req) {
    auto t0 = std::chrono::steady_clock::now();
    NetResponse resp;
    resp.final_url = req.url;

    // 1. about:
    if (builtin_page(req.url, resp)) {
        resp.elapsed_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
        return resp;
    }

    // 2. data:
    if (req.url.rfind("data:", 0) == 0) {
        std::string mime;
        if (decode_data_url(req.url, resp.body, &mime)) {
            resp.ok = true;
            resp.status = 200;
            resp.content_type = mime;
        } else {
            resp.error = "Invalid data: URL";
        }
        return resp;
    }

    // 3. file://
    if (req.url.rfind("file://", 0) == 0) {
        Url u;
        if (!parse_url(req.url, u)) {
            resp.error = "Malformed file URL";
            return resp;
        }
        std::string path = url_decode(u.path);
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            resp.error = "Could not open file: " + path;
            return resp;
        }
        resp.body.assign((std::istreambuf_iterator<char>(in)),
                         std::istreambuf_iterator<char>());
        resp.ok = true;
        resp.status = 200;
        std::string low = to_lower_copy(path);
        if (low.size() >= 4 && low.substr(low.size() - 4) == ".css")
            resp.content_type = "text/css";
        else if (low.size() >= 3 && low.substr(low.size() - 3) == ".js")
            resp.content_type = "application/javascript";
        else if (low.size() >= 4 && low.substr(low.size() - 4) == ".png")
            resp.content_type = "image/png";
        else if (low.size() >= 4 && (low.substr(low.size() - 4) == ".jpg" || low.substr(low.size() - 4) == ".jpeg"))
            resp.content_type = "image/jpeg";
        else if (low.size() >= 5 && low.substr(low.size() - 5) == ".webp")
            resp.content_type = "image/webp";
        else if (low.size() >= 4 && low.substr(low.size() - 4) == ".txt")
            resp.content_type = "text/plain";
        else
            resp.content_type = "text/html";
        resp.elapsed_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
        return resp;
    }

    // 4. HTTP / HTTPS via libcurl
    if (req.url.rfind("http://", 0) != 0 && req.url.rfind("https://", 0) != 0) {
        resp.error = "Unsupported URL scheme: " + req.url;
        return resp;
    }

    std::string req_url = req.url;
    Url parsed_url;
    if (parse_url(req_url, parsed_url))
        req_url = parsed_url.href();

    std::string meth = req.method;
    for (char &c : meth) c = (char)std::toupper((unsigned char)c);
    bool cacheable_req = (!req.on_chunk && (meth.empty() || meth == "GET") && req.headers.empty());
    if (cacheable_req) {
        {
            std::lock_guard<std::mutex> lk(m_cache_mtx);
            auto it = m_http_cache.find(req_url);
            if (it != m_http_cache.end() && std::chrono::steady_clock::now() < it->second.expires_at) {
                resp = it->second.resp;
                resp.elapsed_ms = 0.05;
                return resp;
            }
        }
        if (disk_cache_read(req_url, resp)) {
            resp.elapsed_ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - t0).count();
            std::lock_guard<std::mutex> lk(m_cache_mtx);
            constexpr size_t kMaxCacheBytes = 64u * 1024u * 1024u;
            if (m_cache_bytes + resp.body.size() <= kMaxCacheBytes) {
                m_cache_bytes += resp.body.size();
                m_http_cache.emplace(req_url, CacheEntry{ resp, std::chrono::steady_clock::now() + std::chrono::seconds(3600) });
                m_cache_order.push_back(req_url);
            }
            return resp;
        }
    }

    CURL *curl = static_cast<CURL *>(acquire_curl());
    if (!curl) {
        resp.error = "curl_easy_init failed";
        return resp;
    }

    WriteCtx wctx;
    wctx.curl = curl;
    wctx.body = &resp.body;
    wctx.headers = &resp.headers;
    wctx.max_bytes = req.max_bytes;
    wctx.abort_flag = req.abort_flag;
    wctx.on_headers = req.on_headers;
    wctx.on_chunk = req.on_chunk;
    char errbuf[CURL_ERROR_SIZE] = {0};

    curl_easy_setopt(curl, CURLOPT_URL, req_url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    // Streaming requests (e.g. LLM SSE) must not time out after 20s
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, req.on_chunk ? 0L : (long)req.timeout_sec);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    if (req.on_chunk)
        curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, ""); // gzip, deflate, br, zstd
    curl_easy_setopt(curl, CURLOPT_USERAGENT,
        "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) FourtyTwo/0.1 Chrome/128.0.0.0 Safari/537.36");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &wctx);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, curl_header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &wctx);
    if (req.abort_flag) {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curl_xfer_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &wctx);
    }
    curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(curl, CURLOPT_COOKIEFILE, ""); // enable in-memory cookie engine (flushed on shutdown)
    if (m_share)
        curl_easy_setopt(curl, CURLOPT_SHARE, static_cast<CURLSH *>(m_share));
    if (!req.referer.empty())
        curl_easy_setopt(curl, CURLOPT_REFERER, req.referer.c_str());

    struct curl_slist *hdr_list = nullptr;
    if (!req.content_type.empty())
        hdr_list = curl_slist_append(hdr_list, ("Content-Type: " + req.content_type).c_str());
    for (const auto &kv : req.headers)
        hdr_list = curl_slist_append(hdr_list, (kv.first + ": " + kv.second).c_str());
    if (hdr_list)
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdr_list);

    if (meth == "POST") {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, req.body.data());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)req.body.size());
    } else if (meth != "GET" && !meth.empty()) {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, meth.c_str());
        if (!req.body.empty()) {
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, req.body.data());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)req.body.size());
        }
    }

    CURLcode rc = curl_easy_perform(curl);
    if (rc == CURLE_OK)
        wctx.emit_headers_if_needed();
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    char *eff = nullptr;
    curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &eff);
    char *ct = nullptr;
    curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &ct);

    resp.status = (int)code;
    if (eff) resp.final_url = eff;
    if (ct)  resp.content_type = ct;
    resp.received_bytes = req.on_chunk ? wctx.received_bytes : resp.body.size();

    if (hdr_list) curl_slist_free_all(hdr_list);
    // Return healthy non-aborted easy handles to pool to keep TCP/TLS/HTTP2 connections warm
    if (rc == CURLE_OK && !wctx.aborted)
        release_curl(curl);
    else
        curl_easy_cleanup(curl);

    resp.elapsed_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();

    if (wctx.aborted) {
        resp.ok = false;
        resp.error = "AbortError";
        return resp;
    }
    if (wctx.overflow) {
        resp.ok = false;
        resp.error = "Response exceeded size limit";
        return resp;
    }
    if (rc != CURLE_OK) {
        resp.ok = false;
        resp.error = errbuf[0] ? std::string(errbuf) : std::string(curl_easy_strerror(rc));
        return resp;
    }
    resp.ok = true;

    if (cacheable_req && resp.status == 200 && !resp.body.empty() && resp.body.size() <= 8u * 1024u * 1024u) {
        std::string cc = to_lower_copy(resp.header("cache-control"));
        if (cc.find("no-store") == std::string::npos && cc.find("no-cache") == std::string::npos &&
            cc.find("private") == std::string::npos) {
            long ttl_s = 0;
            bool is_immutable = (cc.find("immutable") != std::string::npos);
            size_t mp = cc.find("max-age=");
            if (mp != std::string::npos)
                ttl_s = std::strtol(cc.c_str() + mp + 8, nullptr, 10);
            if (is_immutable && ttl_s < 86400)
                ttl_s = 86400L * 7;
            if (ttl_s >= 300) {
                long mem_ttl_s = std::min(ttl_s, 3600L);
                {
                    std::lock_guard<std::mutex> lk(m_cache_mtx);
                    constexpr size_t kMaxCacheBytes = 64u * 1024u * 1024u;
                    auto old = m_http_cache.find(req_url);
                    if (old != m_http_cache.end()) {
                        m_cache_bytes -= old->second.resp.body.size();
                        m_http_cache.erase(old);
                    }
                    while (m_cache_bytes + resp.body.size() > kMaxCacheBytes && !m_cache_order.empty()) {
                        auto ev = m_http_cache.find(m_cache_order.front());
                        m_cache_order.pop_front();
                        if (ev != m_http_cache.end()) {
                            m_cache_bytes -= ev->second.resp.body.size();
                            m_http_cache.erase(ev);
                        }
                    }
                    m_cache_bytes += resp.body.size();
                    m_http_cache.emplace(req_url, CacheEntry{ resp, std::chrono::steady_clock::now() + std::chrono::seconds(mem_ttl_s) });
                    m_cache_order.push_back(req_url);
                }
                if (is_immutable || ttl_s >= 86400L)
                    disk_cache_write(req_url, resp, ttl_s);
            }
        }
    }
    return resp;
}

std::string NetClient::get_document_cookies(const std::string &url) {
    if (!m_share) return {};
    Url u;
    if (!parse_url(url, u) || u.host.empty()) return {};
    std::string host = u.host;
    for (char &c : host) c = (char)std::tolower((unsigned char)c);
    bool is_https = (u.scheme == "https");
    std::string upath = u.path.empty() ? "/" : u.path;
    int64_t now_s = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    CURL *curl = curl_easy_init();
    if (!curl) return {};
    curl_easy_setopt(curl, CURLOPT_SHARE, static_cast<CURLSH *>(m_share));
    curl_easy_setopt(curl, CURLOPT_COOKIEFILE, "");
    struct curl_slist *list = nullptr;
    curl_easy_getinfo(curl, CURLINFO_COOKIELIST, &list);

    std::string out;
    for (struct curl_slist *it = list; it; it = it->next) {
        if (!it->data) continue;
        std::string line(it->data);
        // Netscape format: domain\tflag\tpath\tsecure\texpires\tname\tvalue
        if (line.rfind("#HttpOnly_", 0) == 0 || (!line.empty() && line[0] == '#'))
            continue;
        std::vector<std::string> fields;
        size_t pos = 0;
        for (int k = 0; k < 6; ++k) {
            size_t tab = line.find('\t', pos);
            if (tab == std::string::npos) break;
            fields.push_back(line.substr(pos, tab - pos));
            pos = tab + 1;
        }
        fields.push_back(line.substr(pos));
        if (fields.size() < 7) continue;

        std::string dom = fields[0];
        for (char &c : dom) c = (char)std::tolower((unsigned char)c);
        bool include_sub = (fields[1] == "TRUE");
        const std::string &cpath = fields[2];
        bool csec = (fields[3] == "TRUE");
        int64_t exp = std::strtoll(fields[4].c_str(), nullptr, 10);
        const std::string &cname = fields[5];
        const std::string &cval  = fields[6];

        if (cname.empty()) continue;
        if (csec && !is_https) continue;
        if (exp > 0 && exp < now_s) continue;

        // Domain match
        bool dom_ok = false;
        std::string bare = (!dom.empty() && dom[0] == '.') ? dom.substr(1) : dom;
        if (host == bare) {
            dom_ok = true;
        } else if ((include_sub || (!dom.empty() && dom[0] == '.')) &&
                   host.size() > bare.size() &&
                   host.compare(host.size() - bare.size(), bare.size(), bare) == 0 &&
                   host[host.size() - bare.size() - 1] == '.') {
            dom_ok = true;
        }
        if (!dom_ok) continue;

        // Path match
        if (!cpath.empty() && cpath != "/") {
            if (upath.rfind(cpath, 0) != 0) continue;
            if (upath.size() > cpath.size() && cpath.back() != '/' && upath[cpath.size()] != '/')
                continue;
        }

        if (!out.empty()) out += "; ";
        out += cname;
        out += '=';
        out += cval;
    }
    if (list) curl_slist_free_all(list);
    curl_easy_cleanup(curl);
    return out;
}

void NetClient::set_document_cookie(const std::string &url, const std::string &raw_cookie) {
    if (!m_share || raw_cookie.empty()) return;
    Url u;
    if (!parse_url(url, u) || u.host.empty()) return;
    std::string host = u.host;
    for (char &c : host) c = (char)std::tolower((unsigned char)c);

    auto trim_s = [](const std::string &s) {
        size_t a = 0; while (a < s.size() && std::isspace((unsigned char)s[a])) ++a;
        size_t b = s.size(); while (b > a && std::isspace((unsigned char)s[b - 1])) --b;
        return s.substr(a, b - a);
    };

    // Split on ';'
    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos <= raw_cookie.size()) {
        size_t sc = raw_cookie.find(';', pos);
        std::string seg = (sc == std::string::npos) ? raw_cookie.substr(pos) : raw_cookie.substr(pos, sc - pos);
        seg = trim_s(seg);
        if (!seg.empty()) parts.push_back(std::move(seg));
        if (sc == std::string::npos) break;
        pos = sc + 1;
    }
    if (parts.empty()) return;
    size_t eq = parts[0].find('=');
    if (eq == std::string::npos) return;
    std::string cname = trim_s(parts[0].substr(0, eq));
    std::string cval  = trim_s(parts[0].substr(eq + 1));
    if (cname.empty()) return;

    std::string dom = host;
    bool include_sub = false;
    std::string cpath = "/";
    bool csec = false;
    int64_t exp = 0;
    int64_t now_s = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    for (size_t i = 1; i < parts.size(); ++i) {
        size_t e = parts[i].find('=');
        std::string k = trim_s(e == std::string::npos ? parts[i] : parts[i].substr(0, e));
        std::string v = (e == std::string::npos) ? "" : trim_s(parts[i].substr(e + 1));
        for (char &c : k) c = (char)std::tolower((unsigned char)c);
        if (k == "domain" && !v.empty()) {
            for (char &c : v) c = (char)std::tolower((unsigned char)c);
            std::string bare = (v[0] == '.') ? v.substr(1) : v;
            // Only accept matching host or parent domain
            if (host == bare || (host.size() > bare.size() &&
                host.compare(host.size() - bare.size(), bare.size(), bare) == 0 &&
                host[host.size() - bare.size() - 1] == '.')) {
                dom = "." + bare;
                include_sub = true;
            }
        } else if (k == "path" && !v.empty()) {
            cpath = v;
        } else if (k == "secure") {
            csec = true;
        } else if (k == "max-age" && !v.empty()) {
            int64_t ma = std::strtoll(v.c_str(), nullptr, 10);
            exp = (ma <= 0) ? 1 : (now_s + ma);
        } else if (k == "expires" && !v.empty() && exp == 0) {
            time_t t = curl_getdate(v.c_str(), nullptr);
            if (t >= 0) exp = (t <= now_s) ? 1 : (int64_t)t;
        }
    }

    std::string line = dom + "\t" + (include_sub ? "TRUE" : "FALSE") + "\t" +
                       cpath + "\t" + (csec ? "TRUE" : "FALSE") + "\t" +
                       std::to_string(exp) + "\t" + cname + "\t" + cval;

    CURL *curl = curl_easy_init();
    if (!curl) return;
    curl_easy_setopt(curl, CURLOPT_SHARE, static_cast<CURLSH *>(m_share));
    curl_easy_setopt(curl, CURLOPT_COOKIEFILE, "");
    curl_easy_setopt(curl, CURLOPT_COOKIELIST, line.c_str());
    curl_easy_cleanup(curl);
}

} // namespace ft
