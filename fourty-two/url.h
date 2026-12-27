/*
 * fourty-two/url.h — URL parsing, resolution, and address-bar normalization.
 */
#pragma once

#include <string>

namespace ft {

struct Url {
    std::string scheme;   // lowercase: "http", "https", "file", "about", "data", ...
    std::string host;     // lowercase hostname (no brackets for IPv6 stripped if needed)
    int         port = 0; // explicit port, or 0 for scheme default
    std::string path;     // starts with '/' for http(s)/file, opaque for about:/data:
    std::string query;    // without leading '?'
    std::string fragment; // without leading '#'

    bool valid() const { return !scheme.empty(); }
    int  effective_port() const;
    std::string hostport() const;
    std::string origin() const;
    std::string href() const;
    std::string pathname() const { return path.empty() ? "/" : path; }
    std::string search() const { return query.empty() ? "" : "?" + query; }
    std::string hash() const { return fragment.empty() ? "" : "#" + fragment; }
};

bool parse_url(const std::string &raw, Url &out);

/* Resolve `ref` against `base` (RFC 3986). Handles absolute URLs,
 * protocol-relative //host/path, root-relative /path, relative paths,
 * ?query, #fragment, and dot-segment normalization. */
std::string resolve_url(const std::string &base, const std::string &ref);

/* Turn user address-bar input into a navigable URL:
 *   - explicit schemes (http:, https:, file:, about:, data:) stay as-is
 *   - existing local file paths become file://...
 *   - host-like tokens (example.com, localhost:8080) get https:// (or http:// for localhost/IP)
 *   - anything else becomes a DuckDuckGo HTML search query */
std::string normalize_user_url(const std::string &input);

std::string url_encode_component(const std::string &s);
std::string url_decode(const std::string &s);

/* Decode a data: URL into raw bytes and optional MIME type. */
bool decode_data_url(const std::string &url, std::string &bytes_out,
                     std::string *mime_out = nullptr);

} // namespace ft
