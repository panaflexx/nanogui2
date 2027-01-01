/*
 * fourty-two/net.h — libcurl-backed HTTP/HTTPS/file/about networking layer
 * with shared cookies/DNS/TLS sessions and an async worker thread pool.
 */
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ft {

struct NetRequest {
    std::string url;
    std::string method = "GET";
    std::string body;
    std::string referer;
    std::string content_type;
    std::vector<std::pair<std::string, std::string>> headers;
    int         timeout_sec = 20;
    size_t      max_bytes   = 32u * 1024u * 1024u;

    // Optional streaming hooks (invoked on worker thread during fetch_sync/fetch_async)
    std::shared_ptr<std::atomic<bool>> abort_flag;
    std::function<void(int status, const std::string &final_url,
                       const std::vector<std::pair<std::string, std::string>> &headers)> on_headers;
    std::function<void(const char *data, size_t len)> on_chunk;
};

struct NetResponse {
    bool        ok = false;
    int         status = 0;
    std::string final_url;
    std::string content_type;
    std::string body;
    size_t      received_bytes = 0;
    std::string error;
    double      elapsed_ms = 0.0;
    std::vector<std::pair<std::string, std::string>> headers;

    std::string header(const std::string &name_lower) const;
};

/* Global curl init/cleanup + shared cookie/DNS/SSL session store. */
class NetClient {
public:
    explicit NetClient(int worker_threads = 6, std::string cookie_path = default_cookie_path());
    ~NetClient();

    static std::string default_cookie_path();

    NetClient(const NetClient &) = delete;
    NetClient &operator=(const NetClient &) = delete;

    /* Blocking fetch (safe from any thread). Supports http/https/file/data/about. */
    NetResponse fetch_sync(const NetRequest &req);
    NetResponse get_sync(const std::string &url, const std::string &referer = "");

    /* Async fetch on worker pool. Callback runs on worker thread — caller
     * marshals to GUI thread via nanogui::async() + glfwPostEmptyEvent(). */
    void fetch_async(NetRequest req, std::function<void(NetResponse)> cb);

    /* Built-in about:* page HTML generator. */
    static bool builtin_page(const std::string &url, NetResponse &resp);

    /* Non-HttpOnly cookies matching `url` formatted as "k1=v1; k2=v2" for document.cookie. */
    std::string get_document_cookies(const std::string &url);

    /* Parse a document.cookie assignment ("name=value; Path=/; ...") into the shared jar. */
    void set_document_cookie(const std::string &url, const std::string &raw_cookie);

private:
    struct Job {
        NetRequest req;
        std::function<void(NetResponse)> cb;
    };

    void worker_loop();
    void *acquire_curl();
    void  release_curl(void *curl);
    bool  disk_cache_read(const std::string &url, NetResponse &out) const;
    void  disk_cache_write(const std::string &url, const NetResponse &resp, long ttl_s) const;

    void *m_share = nullptr; // CURLSH*
    std::mutex m_share_mtx;  // serializes CURLSH lock callbacks
    std::string m_cookie_path;
    std::string m_cache_dir;
    bool        m_cookies_loaded = false;

    // Reusable CURL* easy handles (preserves warm TCP/TLS/HTTP2 connections across requests)
    std::mutex          m_pool_mtx;
    std::vector<void *> m_curl_pool;

    // In-memory HTTP cache for immutable / long-lived GET assets (JS/CSS/images)
    struct CacheEntry {
        NetResponse resp;
        std::chrono::steady_clock::time_point expires_at;
    };
    std::mutex m_cache_mtx;
    std::unordered_map<std::string, CacheEntry> m_http_cache;
    std::deque<std::string>                     m_cache_order;
    size_t                                      m_cache_bytes = 0;

    std::mutex m_q_mtx;
    std::condition_variable m_q_cv;
    std::deque<Job> m_queue;
    std::atomic<bool> m_stop{false};
    std::vector<std::thread> m_workers;

    // Dedicated tracking for streaming (e.g. SSE) requests so long-lived
    // streams never starve the finite worker pool and shut down cleanly.
    std::mutex m_stream_mtx;
    std::condition_variable m_stream_cv;
    int m_active_streams = 0;
    std::vector<std::shared_ptr<std::atomic<bool>>> m_stream_aborts;
};

} // namespace ft
