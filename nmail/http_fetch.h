/*
 * nmail/http_fetch.h — blocking HTTP(S) GET for image (and similar) fetches.
 *
 * Worker-thread only.  Follows a handful of redirects, asks for identity
 * encoding so the body is a raw image, and uses SNI on HTTPS.
 */
#pragma once

#include "nmail_socket.h"

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <string>

/* Largest body we will buffer for one fetch. */
#ifndef NMAIL_HTTP_MAX_BODY
#define NMAIL_HTTP_MAX_BODY (16u * 1024 * 1024)
#endif

inline bool nmail_parse_url(const std::string &url, bool &https,
                            std::string &host, int &port,
                            std::string &path, std::string &hostport) {
    /* A CR/LF reaching the request line would smuggle extra headers or a
     * second request; sender-controlled <img src> can carry them. */
    for (unsigned char c : url)
        if (c < 0x20 || c == 0x7f)
            return false;
    https = url.rfind("https://", 0) == 0;
    bool http = url.rfind("http://", 0) == 0;
    if (!https && !http)
        return false;
    size_t host_b = url.find("://");
    if (host_b == std::string::npos)
        return false;
    host_b += 3;
    size_t slash = url.find('/', host_b);
    hostport = url.substr(host_b, slash == std::string::npos
                                      ? std::string::npos
                                      : slash - host_b);
    path = (slash == std::string::npos) ? "/" : url.substr(slash);
    host = hostport;
    port = https ? 443 : 80;
    size_t colon = hostport.rfind(':');
    if (colon != std::string::npos) {
        host = hostport.substr(0, colon);
        port = std::atoi(hostport.substr(colon + 1).c_str());
        if (port <= 0)
            return false;
    }
    return !host.empty();
}

inline std::string nmail_resolve_url(const std::string &base,
                                     const std::string &loc) {
    if (loc.rfind("http://", 0) == 0 || loc.rfind("https://", 0) == 0)
        return loc;
    if (loc.rfind("//", 0) == 0) {
        bool https = base.rfind("https://", 0) == 0;
        return std::string(https ? "https:" : "http:") + loc;
    }
    bool https = false;
    std::string host, path, hostport;
    int port = 0;
    if (!nmail_parse_url(base, https, host, port, path, hostport))
        return loc;
    std::string origin = std::string(https ? "https://" : "http://") + hostport;
    if (!loc.empty() && loc[0] == '/')
        return origin + loc;
    size_t slash = path.rfind('/');
    std::string dir = (slash == std::string::npos) ? "/"
                                                   : path.substr(0, slash + 1);
    return origin + dir + loc;
}

inline bool nmail_http_get_once(const std::string &url, std::string &out,
                                int &status, std::string &location) {
    status = 0;
    location.clear();
    out.clear();

    bool https = false;
    std::string host, path, hostport;
    int port = 0;
    if (!nmail_parse_url(url, https, host, port, path, hostport))
        return false;

    char ebuf[256];
    int fd = nmail_sock_connect(host.c_str(), port, ebuf, sizeof(ebuf));
    if (fd < 0)
        return false;
    if (https &&
        nmail_sock_starttls_host(fd, host.c_str(), ebuf, sizeof(ebuf)) < 0) {
        nmail_sock_close(fd);
        return false;
    }

    std::string req =
        "GET " + path + " HTTP/1.1\r\n"
        "Host: " + hostport + "\r\n"
        "User-Agent: nmail_view\r\n"
        "Accept: image/*,*/*;q=0.8\r\n"
        "Accept-Encoding: identity\r\n"
        "Connection: close\r\n\r\n";
    if (nmail_sock_send(fd, req.c_str(), (int)req.size()) < 0) {
        nmail_sock_close(fd);
        return false;
    }

    std::string raw;
    char buf[16384];
    bool overflow = false;
    for (;;) {
        int r = nmail_sock_recv(fd, buf, sizeof(buf));
        if (r <= 0)
            break;
        /* A server that never closes would otherwise grow this unbounded. */
        if (raw.size() + (size_t)r > NMAIL_HTTP_MAX_BODY) {
            overflow = true;
            break;
        }
        raw.append(buf, (size_t)r);
    }
    nmail_sock_close(fd);
    if (overflow)
        return false;

    size_t he = raw.find("\r\n\r\n");
    if (he == std::string::npos)
        return false;
    std::string head = raw.substr(0, he);
    size_t sp = head.find(' ');
    if (sp == std::string::npos || sp + 1 >= head.size())
        return false;
    status = std::atoi(head.c_str() + sp + 1);
    if (status <= 0)
        return false;

    // Case-insensitive header search without copying/lowercasing the whole block.
    auto ci_find = [&](const char *needle, size_t from = 0) -> size_t {
        size_t nl = std::strlen(needle);
        if (nl == 0 || nl > head.size() || from > head.size()) return std::string::npos;
        for (size_t i = from; i + nl <= head.size(); ++i) {
            bool ok = true;
            for (size_t k = 0; k < nl; ++k)
                if (std::tolower((unsigned char)head[i+k]) != (unsigned char)needle[k]) { ok=false; break; }
            if (ok) return i;
        }
        return std::string::npos;
    };
    auto loc_at = ci_find("\nlocation:");
    if (loc_at != std::string::npos) {
        size_t vs = loc_at + 10;
        while (vs < head.size() && (head[vs] == ' ' || head[vs] == '\t'))
            ++vs;
        size_t ve = head.find('\r', vs);
        if (ve == std::string::npos)
            ve = head.find('\n', vs);
        if (ve == std::string::npos)
            ve = head.size();
        location = head.substr(vs, ve - vs);
        while (!location.empty() &&
               (location.back() == ' ' || location.back() == '\t'))
            location.pop_back();
    }

    std::string body = raw.substr(he + 4);
    /* Only the Transfer-Encoding header line's own value counts — not a
     * "chunked" somewhere later in the head. */
    bool chunked = false;
    size_t te = ci_find("\ntransfer-encoding:");
    if (te != std::string::npos) {
        size_t vs = te + 19;
        size_t ve = head.find('\n', vs);
        std::string v = head.substr(vs, ve == std::string::npos ? std::string::npos : ve - vs);
        for (char &c : v) c = (char)std::tolower((unsigned char)c);
        chunked = v.find("chunked") != std::string::npos;
    }
    if (chunked) {
        std::string dec;
        size_t pos = 0;
        for (;;) {
            size_t eol = body.find("\r\n", pos);
            if (eol == std::string::npos)
                return false;                       /* truncated */
            /* chunk-size [; ext] — hex digits must be present. */
            size_t hx = pos;
            while (hx < eol && std::isxdigit((unsigned char)body[hx])) ++hx;
            if (hx == pos || hx - pos > 8)
                return false;                       /* malformed / absurd */
            if (hx < eol && body[hx] != ';' && body[hx] != ' ' && body[hx] != '\t')
                return false;
            size_t n = (size_t)std::strtoul(body.substr(pos, hx - pos).c_str(),
                                            nullptr, 16);
            pos = eol + 2;
            if (n == 0)
                break;                              /* last-chunk */
            if (n > body.size() - pos || body.size() - pos - n < 2)
                return false;                       /* truncated */
            dec.append(body, pos, n);
            pos += n;
            if (body.compare(pos, 2, "\r\n") != 0)
                return false;                       /* chunk not CRLF-terminated */
            pos += 2;
        }
        out = std::move(dec);
    } else {
        out = std::move(body);
    }
    return true;
}

inline bool nmail_http_get(const std::string &url, std::string &out) {
    std::string cur = url;
    for (int hop = 0; hop < 5; ++hop) {
        int status = 0;
        std::string loc;
        if (!nmail_http_get_once(cur, out, status, loc))
            return false;
        if (status >= 200 && status < 300)
            return !out.empty();
        if (status >= 300 && status < 400 && !loc.empty()) {
            cur = nmail_resolve_url(cur, loc);
            continue;
        }
        return false;
    }
    return false;
}
