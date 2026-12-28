/*
 * fourty-two/url.cpp — RFC 3986 URL parsing, resolution, and encoding.
 */
#include "url.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <vector>

namespace ft {

static std::string to_lower_ascii(std::string s) {
    for (char &c : s)
        c = (char)std::tolower((unsigned char)c);
    return s;
}

static std::string trim_ws(const std::string &s) {
    size_t a = 0;
    while (a < s.size() && std::isspace((unsigned char)s[a])) ++a;
    size_t b = s.size();
    while (b > a && std::isspace((unsigned char)s[b - 1])) --b;
    return s.substr(a, b - a);
}

static std::string normalize_dot_segments(const std::string &path) {
    if (path.empty()) return "/";
    std::vector<std::string> segs;
    bool leading_slash = (path[0] == '/');
    bool trailing_slash = (path.size() > 1 && path.back() == '/');
    size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/') ++i;
        if (i >= path.size()) break;
        size_t j = path.find('/', i);
        std::string seg = (j == std::string::npos) ? path.substr(i) : path.substr(i, j - i);
        i = (j == std::string::npos) ? path.size() : j + 1;
        if (seg == ".") {
            if (j == std::string::npos) trailing_slash = true;
            continue;
        }
        if (seg == "..") {
            if (!segs.empty()) segs.pop_back();
            if (j == std::string::npos) trailing_slash = true;
            continue;
        }
        if (j == std::string::npos) trailing_slash = false;
        segs.push_back(std::move(seg));
    }
    std::string out = leading_slash ? "/" : "";
    for (size_t k = 0; k < segs.size(); ++k) {
        if (k > 0) out += '/';
        out += segs[k];
    }
    if (trailing_slash && (out.empty() || out.back() != '/'))
        out += '/';
    return out.empty() ? "/" : out;
}

static bool is_special_scheme(const std::string &scheme) {
    return scheme == "http" || scheme == "https" ||
           scheme == "ws" || scheme == "wss" || scheme == "ftp";
}

static std::string percent_encode_url_part(const std::string &s, bool is_query, bool is_fragment) {
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        bool esc = (c <= 0x20 || c >= 0x7F || c == '"' || c == '<' || c == '>');
        if (!is_query && !is_fragment)
            esc = esc || c == '#' || c == '?' || c == '`' || c == '{' || c == '}';
        else if (is_query)
            esc = esc || c == '#' || c == '\\';
        else
            esc = esc || c == '`';
        if (esc) {
            out += '%';
            out += hex[(c >> 4) & 0xF];
            out += hex[c & 0xF];
        } else {
            out += (char)c;
        }
    }
    return out;
}

int Url::effective_port() const {
    if (port > 0) return port;
    if (scheme == "https") return 443;
    if (scheme == "http") return 80;
    return 0;
}

std::string Url::hostport() const {
    if (host.empty()) return "";
    bool is_default = (scheme == "https" && (port == 0 || port == 443)) ||
                      (scheme == "http" && (port == 0 || port == 80)) ||
                      port == 0;
    if (is_default) return host;
    return host + ":" + std::to_string(port);
}

std::string Url::origin() const {
    if (scheme == "http" || scheme == "https")
        return scheme + "://" + hostport();
    if (scheme == "file")
        return "file://";
    return "null";
}

std::string Url::href() const {
    if (scheme.empty()) return "";
    if (scheme == "about" || scheme == "data" || scheme == "javascript" || scheme == "mailto") {
        std::string out = scheme + ":" + path;
        if (!query.empty()) out += "?" + query;
        if (!fragment.empty()) out += "#" + fragment;
        return out;
    }
    if (scheme == "file") {
        std::string out = "file://" + path;
        if (!query.empty()) out += "?" + query;
        if (!fragment.empty()) out += "#" + fragment;
        return out;
    }
    bool special = (scheme == "http" || scheme == "https" ||
                    scheme == "ws" || scheme == "wss" || scheme == "ftp");
    std::string out = scheme + "://" + hostport() + (special ? pathname() : path);
    if (!query.empty()) out += "?" + query;
    if (!fragment.empty()) out += "#" + fragment;
    return out;
}

bool parse_url(const std::string &raw0, Url &out) {
    out = Url{};
    std::string raw = trim_ws(raw0);
    if (raw.empty()) return false;
    for (unsigned char c : raw)
        if (c < 0x20 || c == 0x7f) return false;

    size_t colon = raw.find(':');
    if (colon == std::string::npos || colon == 0)
        return false;
    // Validate scheme chars: alpha *( alpha / digit / "+" / "-" / "." )
    if (!std::isalpha((unsigned char)raw[0]))
        return false;
    for (size_t i = 1; i < colon; ++i) {
        unsigned char c = (unsigned char)raw[i];
        if (!std::isalnum(c) && c != '+' && c != '-' && c != '.')
            return false;
    }
    out.scheme = to_lower_ascii(raw.substr(0, colon));
    std::string rest = raw.substr(colon + 1);

    // Opaque schemes
    if (out.scheme == "about" || out.scheme == "data" ||
        out.scheme == "javascript" || out.scheme == "mailto") {
        if (out.scheme != "data") {
            size_t hash = rest.find('#');
            if (hash != std::string::npos) {
                out.fragment = rest.substr(hash + 1);
                rest.resize(hash);
            }
            size_t q = rest.find('?');
            if (q != std::string::npos) {
                out.query = rest.substr(q + 1);
                rest.resize(q);
            }
        }
        out.path = rest;
        return true;
    }

    if (rest.rfind("//", 0) != 0) {
        out.path = rest;
        return true;
    }
    rest.erase(0, 2);

    // Split fragment
    size_t hash = rest.find('#');
    if (hash != std::string::npos) {
        out.fragment = rest.substr(hash + 1);
        rest.resize(hash);
    }

    // Split query
    size_t q = rest.find('?');
    if (q != std::string::npos) {
        out.query = rest.substr(q + 1);
        rest.resize(q);
    }

    if (out.scheme == "file") {
        // file:///path/to/file or file://localhost/path
        if (rest.rfind("localhost/", 0) == 0)
            rest.erase(0, 9);
        out.path = rest;
        return !out.path.empty();
    }

    size_t slash = rest.find('/');
    std::string authority = (slash == std::string::npos) ? rest : rest.substr(0, slash);
    std::string path = (slash == std::string::npos) ? "/" : rest.substr(slash);

    // Strip optional userinfo@
    size_t at = authority.rfind('@');
    if (at != std::string::npos)
        authority = authority.substr(at + 1);

    bool special = (out.scheme == "http" || out.scheme == "https" ||
                    out.scheme == "ws" || out.scheme == "wss" || out.scheme == "ftp");
    if (authority.empty()) {
        if (special) return false;
        out.path = (slash == std::string::npos) ? "" : normalize_dot_segments(path);
        return true;
    }

    // Handle [IPv6]:port vs host:port
    if (authority[0] == '[') {
        size_t rb = authority.find(']');
        if (rb == std::string::npos) return false;
        out.host = to_lower_ascii(authority.substr(0, rb + 1));
        if (rb + 1 < authority.size() && authority[rb + 1] == ':') {
            out.port = std::atoi(authority.c_str() + rb + 2);
            if (out.port <= 0 || out.port > 65535) return false;
        }
    } else {
        size_t pcol = authority.rfind(':');
        if (pcol != std::string::npos) {
            out.host = to_lower_ascii(authority.substr(0, pcol));
            out.port = std::atoi(authority.c_str() + pcol + 1);
            if (out.port <= 0 || out.port > 65535) return false;
        } else {
            out.host = to_lower_ascii(authority);
        }
    }
    if (out.host.empty()) return false;

    out.path = normalize_dot_segments(path);
    if (special) {
        out.path = percent_encode_url_part(out.path, false, false);
        out.query = percent_encode_url_part(out.query, true, false);
        out.fragment = percent_encode_url_part(out.fragment, false, true);
    }
    return true;
}

std::string resolve_url(const std::string &base_raw, const std::string &ref_raw) {
    std::string ref = trim_ws(ref_raw);
    if (ref.empty()) return base_raw;

    // Already absolute?
    Url test;
    if (parse_url(ref, test))
        return is_special_scheme(test.scheme) ? test.href() : ref;

    Url base;
    if (!parse_url(base_raw, base))
        return ref;

    // Fragment-only
    if (ref[0] == '#') {
        base.fragment = is_special_scheme(base.scheme)
            ? percent_encode_url_part(ref.substr(1), false, true)
            : ref.substr(1);
        return base.href();
    }

    // Protocol-relative //host/path
    if (ref.rfind("//", 0) == 0) {
        std::string scheme = (base.scheme == "http" || base.scheme == "https")
                                 ? base.scheme : "https";
        std::string combined = scheme + ":" + ref;
        Url pr;
        return parse_url(combined, pr) ? pr.href() : combined;
    }

    // Query-only
    if (ref[0] == '?') {
        size_t hash = ref.find('#');
        if (hash != std::string::npos) {
            base.query = ref.substr(1, hash - 1);
            base.fragment = ref.substr(hash + 1);
        } else {
            base.query = ref.substr(1);
            base.fragment.clear();
        }
        if (is_special_scheme(base.scheme)) {
            base.query = percent_encode_url_part(base.query, true, false);
            base.fragment = percent_encode_url_part(base.fragment, false, true);
        }
        return base.href();
    }

    // Split ref into path / query / fragment
    std::string rpath = ref, rquery, rfrag;
    size_t hash = rpath.find('#');
    if (hash != std::string::npos) {
        rfrag = rpath.substr(hash + 1);
        rpath.resize(hash);
    }
    size_t q = rpath.find('?');
    if (q != std::string::npos) {
        rquery = rpath.substr(q + 1);
        rpath.resize(q);
    }

    if (!rpath.empty() && rpath[0] == '/') {
        base.path = normalize_dot_segments(rpath);
    } else {
        size_t slash = base.path.rfind('/');
        std::string dir = (slash == std::string::npos) ? "/" : base.path.substr(0, slash + 1);
        base.path = normalize_dot_segments(dir + rpath);
    }
    base.query = rquery;
    base.fragment = rfrag;
    if (is_special_scheme(base.scheme)) {
        base.path = percent_encode_url_part(base.path, false, false);
        base.query = percent_encode_url_part(base.query, true, false);
        base.fragment = percent_encode_url_part(base.fragment, false, true);
    }
    return base.href();
}

std::string url_encode_component(const std::string &s) {
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3 / 2);
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += (char)c;
        } else if (c == ' ') {
            out += '+';
        } else {
            out += '%';
            out += hex[(c >> 4) & 0xF];
            out += hex[c & 0xF];
        }
    }
    return out;
}

std::string url_decode(const std::string &s) {
    auto hv = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int a = hv(s[i + 1]), b = hv(s[i + 2]);
            if (a >= 0 && b >= 0) {
                out += (char)((a << 4) | b);
                i += 2;
                continue;
            }
        }
        out += s[i];
    }
    return out;
}

std::string normalize_user_url(const std::string &raw) {
    std::string s = trim_ws(raw);
    if (s.empty()) return "about:home";

    // Explicit scheme?
    Url u;
    if (parse_url(s, u))
        return u.href();

    // Local absolute file path?
    if (s[0] == '/') {
        std::ifstream f(s);
        if (f.good())
            return "file://" + s;
    }

    // Spaces -> search query
    if (s.find(' ') != std::string::npos)
        return "https://html.duckduckgo.com/html/?q=" + url_encode_component(s);

    // Localhost / IPv4 / domain with dot
    std::string lower = to_lower_ascii(s);
    bool is_local = (lower == "localhost" ||
                     lower.rfind("localhost:", 0) == 0 ||
                     lower.rfind("localhost/", 0) == 0 ||
                     lower.rfind("127.", 0) == 0 ||
                     lower.rfind("192.168.", 0) == 0 ||
                     lower.rfind("10.", 0) == 0);
    if (is_local)
        return "http://" + s;

    if (s.find('.') != std::string::npos)
        return "https://" + s;

    // Fallback: search query
    return "https://html.duckduckgo.com/html/?q=" + url_encode_component(s);
}

static int b64_val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static bool decode_base64(const std::string &in, std::string &out) {
    out.clear();
    out.reserve(in.size() * 3 / 4);
    unsigned val = 0;
    int valb = -8;
    for (unsigned char c : in) {
        if (c == '=' || std::isspace(c)) continue;
        int d = b64_val((char)c);
        if (d < 0) return false;
        val = ((val << 6) | (unsigned)d) & 0xFFFFFFu;
        valb += 6;
        if (valb >= 0) {
            out.push_back(char((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return !out.empty();
}

bool decode_data_url(const std::string &url, std::string &bytes_out,
                     std::string *mime_out) {
    if (url.rfind("data:", 0) != 0) return false;
    size_t comma = url.find(',');
    if (comma == std::string::npos) return false;
    std::string meta = url.substr(5, comma - 5);
    std::string data = url.substr(comma + 1);
    if (mime_out) {
        size_t semi = meta.find(';');
        *mime_out = (semi == std::string::npos) ? meta : meta.substr(0, semi);
        if (mime_out->empty()) *mime_out = "text/plain";
    }
    bool b64 = meta.find("base64") != std::string::npos;
    if (b64) return decode_base64(data, bytes_out);
    bytes_out = url_decode(data);
    return !bytes_out.empty();
}

} // namespace ft
