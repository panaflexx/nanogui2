/*
 * fourty-two/css.cpp — CSS stylesheet parser, selector matcher, var() resolver,
 * and cascade engine for DomNode trees.
 */
#include "css.h"
#include "url.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ft {

static inline char ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static bool ascii_ieq(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (ascii_lower(a[i]) != ascii_lower(b[i])) return false;
    return true;
}

static bool class_list_contains_ci(std::string_view list, std::string_view target_lower) {
    const size_t n = list.size();
    const size_t tn = target_lower.size();
    size_t i = 0;
    while (i < n) {
        while (i < n && std::isspace((unsigned char)list[i])) ++i;
        size_t j = i;
        while (j < n && !std::isspace((unsigned char)list[j])) ++j;
        if (j - i == tn) {
            bool eq = true;
            for (size_t k = 0; k < tn; ++k) {
                if (ascii_lower(list[i + k]) != target_lower[k]) { eq = false; break; }
            }
            if (eq) return true;
        }
        i = j;
    }
    return false;
}

static std::string to_lower(std::string_view sv) {
    std::string out(sv);
    for (char &c : out) c = (char)std::tolower((unsigned char)c);
    return out;
}

static std::string trim(std::string_view sv) {
    size_t a = 0;
    while (a < sv.size() && std::isspace((unsigned char)sv[a])) ++a;
    size_t b = sv.size();
    while (b > a && std::isspace((unsigned char)sv[b - 1])) --b;
    return std::string(sv.substr(a, b - a));
}

static bool finite_css(float v) { return std::isfinite(v) && std::fabs(v) < 1e6f; }

// ---------------------------------------------------------------------------
// Color parsing
// ---------------------------------------------------------------------------
static float hue2rgb(float p, float q, float t) {
    if (t < 0.f) t += 1.f;
    if (t > 1.f) t -= 1.f;
    if (t < 1.f / 6.f) return p + (q - p) * 6.f * t;
    if (t < 1.f / 2.f) return q;
    if (t < 2.f / 3.f) return p + (q - p) * (2.f / 3.f - t) * 6.f;
    return p;
}

static float srgb_gamma(float x) {
    x = std::clamp(x, 0.0f, 1.0f);
    return x <= 0.0031308f ? 12.92f * x : 1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f;
}

static NVGcolor oklab_to_srgb(float L, float a, float b, float alpha) {
    float l_ = L + 0.3963377774f * a + 0.2158037573f * b;
    float m_ = L - 0.1055613458f * a - 0.0638541728f * b;
    float s_ = L - 0.0894841775f * a - 1.2914855480f * b;
    float l = l_ * l_ * l_;
    float m = m_ * m_ * m_;
    float s = s_ * s_ * s_;
    float r = +4.0767416621f * l - 3.3077115913f * m + 0.2309699292f * s;
    float g = -1.2684380046f * l + 2.6097574011f * m - 0.3413193965f * s;
    float bl = -0.0041960863f * l - 0.7034186147f * m + 1.7076147010f * s;
    return nvgRGBAf(srgb_gamma(r), srgb_gamma(g), srgb_gamma(bl), std::clamp(alpha, 0.f, 1.f));
}

static std::vector<std::string> split_top_commas(const std::string &s) {
    std::vector<std::string> out;
    size_t start = 0;
    int pd = 0, bd = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) { ++i; continue; }
        if (s[i] == '(') ++pd;
        else if (s[i] == ')' && pd > 0) --pd;
        else if (s[i] == '[') ++bd;
        else if (s[i] == ']' && bd > 0) --bd;
        else if (s[i] == ',' && pd == 0 && bd == 0) {
            out.push_back(trim(std::string_view(s).substr(start, i - start)));
            start = i + 1;
        }
    }
    out.push_back(trim(std::string_view(s).substr(start)));
    return out;
}

static NVGcolor hsl_to_rgb(float h, float s, float l) {
    h = std::fmod(h, 360.f);
    if (h < 0) h += 360.f;
    h /= 360.f;
    s = std::clamp(s, 0.f, 1.f);
    l = std::clamp(l, 0.f, 1.f);
    if (s == 0.f) {
        unsigned v = (unsigned)std::lround(l * 255.f);
        return nvgRGB((unsigned char)v, (unsigned char)v, (unsigned char)v);
    }
    float q = l < 0.5f ? l * (1.f + s) : l + s - l * s;
    float p = 2.f * l - q;
    float r = hue2rgb(p, q, h + 1.f / 3.f);
    float g = hue2rgb(p, q, h);
    float b = hue2rgb(p, q, h - 1.f / 3.f);
    return nvgRGB((unsigned char)std::lround(r * 255.f),
                  (unsigned char)std::lround(g * 255.f),
                  (unsigned char)std::lround(b * 255.f));
}

static bool eval_calc_expr(const std::string &expr, float em_px, float viewport_w,
                           float &px_out, float &pct_out);

NVGcolor parse_css_color(const std::string &raw, bool &ok) {
    std::string l = to_lower(trim(raw));
    ok = false;
    if (l.empty()) return nvgRGBA(0, 0, 0, 0);

    if (l[0] == '#') {
        unsigned r = 0, g = 0, b = 0, a = 255;
        size_t len = l.size() - 1;
        if (len == 8 && std::sscanf(l.c_str() + 1, "%02x%02x%02x%02x", &r, &g, &b, &a) == 4) {
            ok = true; return nvgRGBA(r, g, b, a);
        }
        if (len == 6 && std::sscanf(l.c_str() + 1, "%02x%02x%02x", &r, &g, &b) == 3) {
            ok = true; return nvgRGB(r, g, b);
        }
        if (len == 4 && std::sscanf(l.c_str() + 1, "%01x%01x%01x%01x", &r, &g, &b, &a) == 4) {
            ok = true; return nvgRGBA(r * 17, g * 17, b * 17, a * 17);
        }
        if (len == 3 && std::sscanf(l.c_str() + 1, "%01x%01x%01x", &r, &g, &b) == 3) {
            ok = true; return nvgRGB(r * 17, g * 17, b * 17);
        }
        return nvgRGBA(0, 0, 0, 0);
    }

    if (l.rfind("rgb", 0) == 0) {
        size_t lp = l.find('(');
        if (lp != std::string::npos) {
            float comp[4] = {0, 0, 0, 1};
            bool pct[4] = {false, false, false, false};
            int n = 0;
            size_t i = lp + 1;
            while (i < l.size() && n < 4) {
                while (i < l.size() && (l[i] == ' ' || l[i] == ',' || l[i] == '/')) ++i;
                if (i >= l.size() || l[i] == ')') break;
                char *end = nullptr;
                float v = std::strtof(l.c_str() + i, &end);
                if (end == l.c_str() + i) break;
                i = (size_t)(end - l.c_str());
                if (i < l.size() && l[i] == '%') { pct[n] = true; ++i; }
                comp[n++] = v;
            }
            if (n >= 3) {
                auto c255 = [](float v, bool is_pct) -> unsigned char {
                    if (!(v >= 0.0f)) return 0;
                    if (is_pct) v = v * 2.55f;
                    return (unsigned char)std::clamp(std::lround(v), 0L, 255L);
                };
                float af = (n >= 4) ? (pct[3] ? comp[3] / 100.f : comp[3]) : 1.0f;
                if (!(af >= 0.0f)) af = 0.0f;
                ok = true;
                return nvgRGBA(c255(comp[0], pct[0]), c255(comp[1], pct[1]),
                               c255(comp[2], pct[2]),
                               (unsigned char)std::clamp(std::lround(af * 255.f), 0L, 255L));
            }
        }
    }

    if (l.rfind("hsl", 0) == 0) {
        size_t lp = l.find('(');
        if (lp != std::string::npos) {
            float comp[4] = {0, 0, 0, 1};
            int n = 0;
            size_t i = lp + 1;
            while (i < l.size() && n < 4) {
                while (i < l.size() && (l[i] == ' ' || l[i] == ',' || l[i] == '/')) ++i;
                if (i >= l.size() || l[i] == ')') break;
                char *end = nullptr;
                float v = std::strtof(l.c_str() + i, &end);
                if (end == l.c_str() + i) break;
                i = (size_t)(end - l.c_str());
                if (i < l.size() && l[i] == '%') ++i;
                comp[n++] = v;
            }
            if (n >= 3) {
                NVGcolor c = hsl_to_rgb(comp[0], comp[1] / 100.f, comp[2] / 100.f);
                if (n >= 4) c.a = std::clamp(comp[3], 0.f, 1.f);
                ok = true;
                return c;
            }
        }
    }

    if (l.rfind("oklch(", 0) == 0 || l.rfind("oklab(", 0) == 0) {
        bool is_lch = (l[2] == 'l' && l[3] == 'c');
        size_t lp = l.find('(');
        size_t rp = l.rfind(')');
        if (lp != std::string::npos && rp != std::string::npos && rp > lp) {
            std::string body = l.substr(lp + 1, rp - lp - 1);
            float comp[4] = {0, 0, 0, 1};
            bool pct[4] = {false, false, false, false};
            float unit_scale[4] = {1, 1, 1, 1};
            int n = 0;
            size_t i = 0;
            while (i < body.size() && n < 4) {
                while (i < body.size() && (std::isspace((unsigned char)body[i]) || body[i] == ',' || body[i] == '/')) ++i;
                if (i >= body.size()) break;
                if (body.compare(i, 4, "none") == 0) { comp[n++] = 0.f; i += 4; continue; }
                char *end = nullptr;
                float v = std::strtof(body.c_str() + i, &end);
                if (end == body.c_str() + i) break;
                i = (size_t)(end - body.c_str());
                if (i < body.size() && body[i] == '%') { pct[n] = true; ++i; }
                else if (body.compare(i, 3, "deg") == 0) { i += 3; }
                else if (body.compare(i, 3, "rad") == 0) { unit_scale[n] = 180.f / 3.14159265f; i += 3; }
                else if (body.compare(i, 4, "turn") == 0) { unit_scale[n] = 360.f; i += 4; }
                comp[n++] = v;
            }
            if (n >= 3) {
                float L = pct[0] ? comp[0] * 0.01f : comp[0];
                float af = (n >= 4) ? (pct[3] ? comp[3] * 0.01f : comp[3]) : 1.0f;
                ok = true;
                if (is_lch) {
                    float C = pct[1] ? comp[1] * 0.004f : comp[1];
                    float H = comp[2] * unit_scale[2] * (3.14159265f / 180.f);
                    return oklab_to_srgb(L, C * std::cos(H), C * std::sin(H), af);
                } else {
                    float a = pct[1] ? comp[1] * 0.004f : comp[1];
                    float b = pct[2] ? comp[2] * 0.004f : comp[2];
                    return oklab_to_srgb(L, a, b, af);
                }
            }
        }
    }

    if (l.rfind("color-mix(", 0) == 0 && l.back() == ')') {
        auto parts = split_top_commas(l.substr(10, l.size() - 11));
        if (parts.size() == 3) {
            auto parse_stop = [](const std::string &tok, NVGcolor &col, float &pct, bool &has_pct) -> bool {
                has_pct = false;
                pct = -1.f;
                // Extract trailing or leading percentage (outside parens)
                std::string s = trim(tok);
                // Find top-level space splitting color and percent
                std::vector<std::string> pieces;
                size_t i = 0;
                while (i < s.size()) {
                    while (i < s.size() && std::isspace((unsigned char)s[i])) ++i;
                    if (i >= s.size()) break;
                    size_t st = i;
                    int pd = 0;
                    while (i < s.size()) {
                        if (s[i] == '(') ++pd;
                        else if (s[i] == ')' && pd > 0) --pd;
                        else if (pd == 0 && std::isspace((unsigned char)s[i])) break;
                        ++i;
                    }
                    pieces.push_back(s.substr(st, i - st));
                }
                std::string cstr;
                for (const auto &pc : pieces) {
                    if (!pc.empty() && pc.back() == '%') {
                        char *e = nullptr;
                        float v = std::strtof(pc.c_str(), &e);
                        if (e != pc.c_str()) { pct = v; has_pct = true; continue; }
                    }
                    if (pc.rfind("calc(", 0) == 0 && pc.back() == ')') {
                        float px = 0.f, cpct = 0.f;
                        if (eval_calc_expr(pc.substr(5, pc.size() - 6), kCssRootPx, 1000.f, px, cpct)) {
                            pct = (cpct != 0.f || pc.find('%') != std::string::npos) ? cpct : px;
                            has_pct = true;
                            continue;
                        }
                    }
                    if (!cstr.empty()) cstr += ' ';
                    cstr += pc;
                }
                bool cok = false;
                col = parse_css_color(cstr, cok);
                return cok;
            };
            NVGcolor c1{}, c2{};
            float p1 = -1.f, p2 = -1.f;
            bool hp1 = false, hp2 = false;
            if (parse_stop(parts[1], c1, p1, hp1) && parse_stop(parts[2], c2, p2, hp2)) {
                if (!hp1 && !hp2) { p1 = 50.f; p2 = 50.f; }
                else if (hp1 && !hp2) { p2 = 100.f - p1; }
                else if (!hp1 && hp2) { p1 = 100.f - p2; }
                float sum = p1 + p2;
                float mult = 1.f;
                if (sum <= 0.f) { ok = true; return nvgRGBA(0, 0, 0, 0); }
                if (sum < 100.f) mult = sum / 100.f;
                float w1 = p1 / sum, w2 = p2 / sum;
                float a = (c1.a * w1 + c2.a * w2);
                if (a <= 1e-5f) { ok = true; return nvgRGBA(0, 0, 0, 0); }
                float r = (c1.r * c1.a * w1 + c2.r * c2.a * w2) / a;
                float g = (c1.g * c1.a * w1 + c2.g * c2.a * w2) / a;
                float b = (c1.b * c1.a * w1 + c2.b * c2.a * w2) / a;
                ok = true;
                return nvgRGBAf(std::clamp(r, 0.f, 1.f), std::clamp(g, 0.f, 1.f),
                                std::clamp(b, 0.f, 1.f), std::clamp(a * mult, 0.f, 1.f));
            }
        }
    }

    if (l == "transparent") { ok = true; return nvgRGBA(0, 0, 0, 0); }

    static const std::unordered_map<std::string, uint32_t> kNamed = {
        {"black", 0x000000}, {"white", 0xffffff}, {"red", 0xff0000}, {"green", 0x008000},
        {"blue", 0x0000ff}, {"yellow", 0xffff00}, {"cyan", 0x00ffff}, {"magenta", 0xff00ff},
        {"gray", 0x808080}, {"grey", 0x808080}, {"silver", 0xc0c0c0}, {"maroon", 0x800000},
        {"olive", 0x808000}, {"lime", 0x00ff00}, {"aqua", 0x00ffff}, {"teal", 0x008080},
        {"navy", 0x000080}, {"fuchsia", 0xff00ff}, {"purple", 0x800080}, {"orange", 0xffa500},
        {"orangered", 0xff4500}, {"pink", 0xffc0cb}, {"brown", 0xa52a2a}, {"gold", 0xffd700},
        {"beige", 0xf5f5dc}, {"ivory", 0xfffff0}, {"linen", 0xfaf0e6}, {"snow", 0xfffafa},
        {"whitesmoke", 0xf5f5f5}, {"gainsboro", 0xdcdcdc}, {"lightgray", 0xd3d3d3},
        {"lightgrey", 0xd3d3d3}, {"darkgray", 0xa9a9a9}, {"darkgrey", 0xa9a9a9},
        {"dimgray", 0x696969}, {"dimgrey", 0x696969}, {"slategray", 0x708090},
        {"slategrey", 0x708090}, {"darkslategray", 0x2f4f4f}, {"lightslategray", 0x778899},
        {"aliceblue", 0xf0f8ff}, {"antiquewhite", 0xfaebd7}, {"azure", 0xf0ffff},
        {"cornflowerblue", 0x6495ed}, {"crimson", 0xdc143c}, {"darkblue", 0x00008b},
        {"darkcyan", 0x008b8b}, {"darkgreen", 0x006400}, {"darkorange", 0xff8c00},
        {"darkred", 0x8b0000}, {"deepskyblue", 0x00bfff}, {"dodgerblue", 0x1e90ff},
        {"firebrick", 0xb22222}, {"forestgreen", 0x228b22}, {"ghostwhite", 0xf8f8ff},
        {"honeydew", 0xf0fff0}, {"hotpink", 0xff69b4}, {"indianred", 0xcd5c5c},
        {"indigo", 0x4b0082}, {"khaki", 0xf0e68c}, {"lavender", 0xe6e6fa},
        {"lightblue", 0xadd8e6}, {"lightcoral", 0xf08080}, {"lightcyan", 0xe0ffff},
        {"lightgreen", 0x90ee90}, {"lightpink", 0xffb6c1}, {"lightsalmon", 0xffa07a},
        {"lightseagreen", 0x20b2aa}, {"lightskyblue", 0x87cefa}, {"lightyellow", 0xffffe0},
        {"limegreen", 0x32cd32}, {"mediumblue", 0x0000cd}, {"mediumseagreen", 0x3cb371},
        {"midnightblue", 0x191970}, {"mintcream", 0xf5fffa}, {"mistyrose", 0xffe4e1},
        {"moccasin", 0xffe4b5}, {"oldlace", 0xfdf5e6}, {"olivedrab", 0x6b8e23},
        {"orchid", 0xda70d6}, {"palegreen", 0x98fb98}, {"paleturquoise", 0xafeeee},
        {"papayawhip", 0xffefd5}, {"peachpuff", 0xffdab9}, {"peru", 0xcd853f},
        {"plum", 0xdda0dd}, {"powderblue", 0xb0e0e6}, {"rebeccapurple", 0x663399},
        {"rosybrown", 0xbc8f8f}, {"royalblue", 0x4169e1}, {"saddlebrown", 0x8b4513},
        {"salmon", 0xfa8072}, {"sandybrown", 0xf4a460}, {"seagreen", 0x2e8b57},
        {"seashell", 0xfff5ee}, {"sienna", 0xa0522d}, {"skyblue", 0x87ceeb},
        {"slateblue", 0x6a5acd}, {"springgreen", 0x00ff7f}, {"steelblue", 0x4682b4},
        {"tan", 0xd2b48c}, {"thistle", 0xd8bfd8}, {"tomato", 0xff6347},
        {"turquoise", 0x40e0d0}, {"violet", 0xee82ee}, {"wheat", 0xf5deb3},
        {"yellowgreen", 0x9acd32}
    };
    auto it = kNamed.find(l);
    if (it != kNamed.end()) {
        uint32_t c = it->second;
        ok = true;
        return nvgRGB((unsigned char)((c >> 16) & 0xFF),
                      (unsigned char)((c >> 8) & 0xFF),
                      (unsigned char)(c & 0xFF));
    }
    return nvgRGBA(0, 0, 0, 0);
}

// ---------------------------------------------------------------------------
// Length parsing (including calc(a + b - c))
// ---------------------------------------------------------------------------
static bool eval_calc_expr(const std::string &expr, float em_px, float viewport_w,
                           float &px_out, float &pct_out) {
    // Split top-level '+' and '-' (with surrounding spaces per CSS calc spec)
    std::string s = trim(expr);
    if (s.empty()) return false;
    if (s.front() == '(' && s.back() == ')') {
        int d = 0;
        bool wraps = true;
        for (size_t i = 0; i + 1 < s.size(); ++i) {
            if (s[i] == '(') ++d;
            else if (s[i] == ')') { --d; if (d == 0) { wraps = false; break; } }
        }
        if (wraps) return eval_calc_expr(s.substr(1, s.size() - 2), em_px, viewport_w, px_out, pct_out);
    }
    int depth = 0;
    for (size_t i = s.size(); i > 0; --i) {
        size_t k = i - 1;
        if (s[k] == ')') ++depth;
        else if (s[k] == '(') --depth;
        else if (depth == 0 && (s[k] == '+' || s[k] == '-') &&
                 k > 0 && k + 1 < s.size() &&
                 std::isspace((unsigned char)s[k - 1]) && std::isspace((unsigned char)s[k + 1])) {
            float lp = 0, lpct = 0, rp = 0, rpct = 0;
            if (!eval_calc_expr(s.substr(0, k), em_px, viewport_w, lp, lpct)) return false;
            if (!eval_calc_expr(s.substr(k + 1), em_px, viewport_w, rp, rpct)) return false;
            float sign = (s[k] == '+') ? 1.f : -1.f;
            px_out = lp + sign * rp;
            pct_out = lpct + sign * rpct;
            return true;
        }
    }
    for (size_t i = s.size(); i > 0; --i) {
        size_t k = i - 1;
        if (s[k] == ')') ++depth;
        else if (s[k] == '(') --depth;
        else if (depth == 0 && (s[k] == '*' || s[k] == '/') && k > 0 && k + 1 < s.size()) {
            float lp = 0, lpct = 0, rp = 0, rpct = 0;
            if (!eval_calc_expr(s.substr(0, k), em_px, viewport_w, lp, lpct)) return false;
            if (!eval_calc_expr(s.substr(k + 1), em_px, viewport_w, rp, rpct)) return false;
            if (s[k] == '*') {
                if (lpct != 0.f && rp != 0.f) { pct_out = lpct * rp; px_out = lp * rp; return true; }
                if (rpct != 0.f && lp != 0.f) { pct_out = rpct * lp; px_out = rp * lp; return true; }
                px_out = lp * rp; pct_out = 0.f; return true;
            } else {
                if (std::fabs(rp) < 1e-6f) return false;
                px_out = lp / rp; pct_out = lpct / rp; return true;
            }
        }
    }
    return parse_css_length(s, em_px, viewport_w, px_out, pct_out);
}

bool parse_css_length(const std::string &raw, float em_px, float viewport_w,
                      float &px_out, float &pct_out) {
    px_out = 0.0f;
    pct_out = 0.0f;
    std::string v = to_lower(trim(raw));
    if (v.empty() || v == "auto" || v == "none" || v == "initial" || v == "inherit")
        return false;
    if (v == "infinity" || v == "+infinity") {
        px_out = 9999.f;
        return true;
    }
    if (v.rfind("calc(", 0) == 0 && v.back() == ')') {
        return eval_calc_expr(v.substr(5, v.size() - 6), em_px, viewport_w, px_out, pct_out);
    }
    if (v.rfind("env(", 0) == 0 && v.back() == ')') {
        auto args = split_top_commas(v.substr(4, v.size() - 5));
        if (args.size() >= 2 && eval_calc_expr(args[1], em_px, viewport_w, px_out, pct_out))
            return true;
        px_out = 0.0f;
        pct_out = 0.0f;
        return true;
    }
    if ((v.rfind("min(", 0) == 0 || v.rfind("max(", 0) == 0 || v.rfind("clamp(", 0) == 0) && v.back() == ')') {
        bool is_min = v[0] == 'm' && v[1] == 'i';
        bool is_max = v[0] == 'm' && v[1] == 'a';
        size_t lp = v.find('(');
        auto args = split_top_commas(v.substr(lp + 1, v.size() - lp - 2));
        std::vector<float> vals;
        for (const auto &a : args) {
            float ap = 0.f, apct = 0.f;
            if (eval_calc_expr(a, em_px, viewport_w, ap, apct)) {
                vals.push_back(apct != 0.f ? ap + viewport_w * (apct * 0.01f) : ap);
            }
        }
        if (!vals.empty()) {
            if (is_min) px_out = *std::min_element(vals.begin(), vals.end());
            else if (is_max) px_out = *std::max_element(vals.begin(), vals.end());
            else if (vals.size() >= 3) px_out = std::clamp(vals[1], vals[0], vals[2]);
            else px_out = vals[0];
            return true;
        }
        return false;
    }
    char *end = nullptr;
    float n = std::strtof(v.c_str(), &end);
    if (end == v.c_str() || !std::isfinite(n))
        return false;
    n = std::clamp(n, -1e5f, 1e5f);
    std::string unit = trim(end);
    if (unit == "%") {
        pct_out = n;
        return true;
    }
    if (unit == "px" || unit.empty()) {
        px_out = n;
        return true;
    }
    if (unit == "pt") {
        px_out = n * (4.0f / 3.0f);
        return true;
    }
    if (unit == "em") {
        px_out = n * (em_px > 0.f ? em_px : kCssRootPx);
        return true;
    }
    if (unit == "rem") {
        px_out = n * kCssRootPx;
        return true;
    }
    if (unit == "ch") {
        px_out = n * (em_px > 0.f ? em_px * 0.55f : 8.5f);
        return true;
    }
    if (unit == "vw" || unit == "dvw" || unit == "svw" || unit == "lvw") {
        px_out = n * viewport_w * 0.01f;
        return true;
    }
    if (unit == "vh" || unit == "dvh" || unit == "svh" || unit == "lvh") {
        px_out = n * 800.0f * 0.01f;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Selector parsing & matching
// ---------------------------------------------------------------------------
static bool parse_selector_depth(const std::string &raw, Selector &out, int depth);

static bool parse_simple_part(const std::string &tok, SimpleSelector &out, int &spec, int depth = 0) {
    if (depth > 8) return false;
    out = SimpleSelector{};
    spec = 0;
    size_t i = 0;
    bool has_effective_neg = false;
    if (tok.empty()) return false;

    if (tok[0] == '*') {
        out.universal = true;
        i = 1;
    } else if (tok[0] != '.' && tok[0] != '#' && tok[0] != '[' && tok[0] != ':') {
        size_t j = i;
        while (j < tok.size() && (std::isalnum((unsigned char)tok[j]) ||
                                  tok[j] == '-' || tok[j] == '_'))
            ++j;
        if (j == i) return false;
        out.tag = tok.substr(i, j - i);
        spec += 1;
        i = j;
    }

    while (i < tok.size()) {
        char c = tok[i];
        if (c == '.' || c == '#') {
            ++i;
            std::string ident;
            while (i < tok.size()) {
                char ch = tok[i];
                if (ch == '\\' && i + 1 < tok.size()) {
                    ++i;
                    // Hex escape or single escaped character (e.g. \:, \., \/, \(, \), \[, \], \!)
                    if (std::isxdigit((unsigned char)tok[i])) {
                        unsigned code = 0;
                        int digits = 0;
                        while (i < tok.size() && digits < 6 && std::isxdigit((unsigned char)tok[i])) {
                            char h = tok[i++];
                            code = code * 16 + (h <= '9' ? (unsigned)(h - '0') : (unsigned)(std::tolower((unsigned char)h) - 'a' + 10));
                            ++digits;
                        }
                        if (i < tok.size() && std::isspace((unsigned char)tok[i])) ++i;
                        if (code >= 0x20 && code < 0x7f) ident.push_back((char)std::tolower((int)code));
                    } else {
                        ident.push_back(tok[i++]);
                    }
                    continue;
                }
                if (std::isalnum((unsigned char)ch) || ch == '-' || ch == '_') {
                    ident.push_back(ch);
                    ++i;
                } else {
                    break;
                }
            }
            if (ident.empty()) return false;
            if (c == '.') { out.classes.push_back(std::move(ident)); spec += 10; }
            else          { out.id = std::move(ident); spec += 100; }
        } else if (c == '[') {
            size_t rb = tok.find(']', i + 1);
            if (rb == std::string::npos) return false;
            std::string body = trim(std::string_view(tok).substr(i + 1, rb - i - 1));
            AttrCheck ac;
            size_t eq = body.find('=');
            if (eq == std::string::npos) {
                ac.name = to_lower(body);
                ac.op = AttrOp::Exists;
            } else {
                size_t op_pos = eq;
                if (eq > 0 && (body[eq - 1] == '~' || body[eq - 1] == '^' ||
                               body[eq - 1] == '$' || body[eq - 1] == '*')) {
                    op_pos = eq - 1;
                    char m = body[eq - 1];
                    ac.op = (m == '~') ? AttrOp::Word
                          : (m == '^') ? AttrOp::Prefix
                          : (m == '$') ? AttrOp::Suffix : AttrOp::Substr;
                } else {
                    ac.op = AttrOp::Equals;
                }
                ac.name = to_lower(trim(std::string_view(body).substr(0, op_pos)));
                std::string val = trim(std::string_view(body).substr(eq + 1));
                if (val.size() >= 2 && ((val.front() == '"' && val.back() == '"') ||
                                        (val.front() == '\'' && val.back() == '\'')))
                    val = val.substr(1, val.size() - 2);
                ac.val = std::move(val);
            }
            if (ac.name.empty()) return false;
            out.attrs.push_back(std::move(ac));
            spec += 10;
            i = rb + 1;
        } else if (c == ':') {
            if (i + 1 < tok.size() && tok[i + 1] == ':')
                return false; // pseudo-elements (::before, ::after) not rendered yet
            ++i;
            size_t j = i;
            while (j < tok.size() && (std::isalnum((unsigned char)tok[j]) || tok[j] == '-'))
                ++j;
            std::string p = tok.substr(i, j - i);
            i = j;
            std::string arg;
            if (i < tok.size() && tok[i] == '(') {
                int pdepth = 1;
                size_t j2 = i + 1;
                while (j2 < tok.size() && pdepth > 0) {
                    if (tok[j2] == '(') ++pdepth;
                    else if (tok[j2] == ')') --pdepth;
                    ++j2;
                }
                if (pdepth != 0) return false;
                arg = trim(std::string_view(tok).substr(i + 1, (j2 - 1) - (i + 1)));
                i = j2;
            }
            if (p == "first-child") { out.pseudo = PseudoKind::FirstChild; spec += 10; }
            else if (p == "last-child") { out.pseudo = PseudoKind::LastChild; spec += 10; }
            else if (p == "root") { out.pseudo = PseudoKind::Root; spec += 10; }
            else if (p == "checked") { out.pseudo = PseudoKind::Checked; spec += 10; }
            else if (p == "link" || p == "any-link") {
                out.pseudo = PseudoKind::Link;
                spec += 10;
            } else if (p == "not") {
                if (arg.empty()) return false;
                for (const std::string &neg_raw : split_top_commas(arg)) {
                    if (neg_raw.empty()) continue;
                    // :not(:focus), :not(:hover), :not(:active), :not(:focus-visible), :not(:focus-within), :not(:target)
                    // always match in static rendering — pre-evaluate at parse time!
                    if (neg_raw == ":focus" || neg_raw == ":hover" || neg_raw == ":active" ||
                        neg_raw == ":focus-visible" || neg_raw == ":focus-within" || neg_raw == ":target") {
                        has_effective_neg = true;
                        continue;
                    }
                    if (neg_raw == ":checked") {
                        out.neg_checked = true;
                        has_effective_neg = true;
                        continue;
                    }
                    SimpleSelector inner;
                    int dummy_spec = 0;
                    if (parse_simple_part(neg_raw, inner, dummy_spec, depth + 1)) {
                        out.negations.push_back(std::move(inner));
                        has_effective_neg = true;
                    } else {
                        has_effective_neg = true;
                    }
                }
                spec += 10;
            } else if (p == "where" || p == "is") {
                if (arg.empty()) return false;
                auto alts = split_top_commas(arg);
                std::vector<std::shared_ptr<Selector>> grp;
                for (const auto &a : alts) {
                    if (a.empty()) continue;
                    auto sub = std::make_shared<Selector>();
                    if (parse_selector_depth(a, *sub, depth + 1))
                        grp.push_back(std::move(sub));
                }
                if (grp.empty()) return false;
                out.any_of_groups.push_back(std::move(grp));
                if (p == "is") spec += 10;
            } else if (p == "visited") {
                // Visited history not tracked yet: never match :visited so a:link wins
                return false;
            } else if (p == "nth-child") {
                out.pseudo = PseudoKind::NthChild;
                if (arg == "odd")       { out.nth_a = 2; out.nth_b = 1; }
                else if (arg == "even") { out.nth_a = 2; out.nth_b = 0; }
                else {
                    size_t npos = arg.find('n');
                    if (npos == std::string::npos) {
                        out.nth_a = 0;
                        out.nth_b = std::atoi(arg.c_str());
                    } else {
                        std::string a_s = trim(std::string_view(arg).substr(0, npos));
                        if (a_s.empty() || a_s == "+") out.nth_a = 1;
                        else if (a_s == "-") out.nth_a = -1;
                        else out.nth_a = std::atoi(a_s.c_str());
                        std::string b_s = trim(std::string_view(arg).substr(npos + 1));
                        out.nth_b = b_s.empty() ? 0 : std::atoi(b_s.c_str());
                    }
                }
                spec += 10;
            } else {
                // Unknown dynamic pseudo-class (:hover, :focus, :active, :checked, ...)
                return false;
            }
        } else {
            return false;
        }
    }

    return out.universal || !out.tag.empty() || !out.id.empty() ||
           !out.classes.empty() || !out.attrs.empty() || out.pseudo != PseudoKind::None ||
           out.neg_checked || has_effective_neg || !out.negations.empty() || !out.any_of_groups.empty();
}

static uint64_t compute_selector_ancestor_bloom(const Selector &sel);

static bool parse_selector_depth(const std::string &raw, Selector &out, int depth) {
    if (depth > 8) return false;
    std::string s = to_lower(trim(raw));
    if (s.empty()) return false;

    std::vector<std::string> parts;
    std::vector<char> combs;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && std::isspace((unsigned char)s[i])) ++i;
        if (i >= s.size()) break;
        if (s[i] == '>' || s[i] == '+' || s[i] == '~') {
            if (parts.empty() || combs.size() >= parts.size()) return false;
            combs.push_back(s[i]);
            ++i;
            continue;
        }
        if (!parts.empty() && combs.size() < parts.size())
            combs.push_back(' ');
        size_t start = i;
        int bracket = 0, paren = 0;
        while (i < s.size()) {
            char c = s[i];
            if (c == '\\' && i + 1 < s.size()) { i += 2; continue; }
            if (c == '[') ++bracket;
            else if (c == ']' && bracket > 0) --bracket;
            else if (c == '(') ++paren;
            else if (c == ')' && paren > 0) --paren;
            else if (bracket == 0 && paren == 0 &&
                     (std::isspace((unsigned char)c) || c == '>' || c == '+' || c == '~'))
                break;
            ++i;
        }
        if (bracket != 0 || paren != 0) return false;
        parts.push_back(s.substr(start, i - start));
    }
    if (parts.empty() || combs.size() + 1 != parts.size())
        return false;

    out = Selector{};
    int total_spec = 0, ts = 0;
    if (!parse_simple_part(parts.back(), out.target, ts, depth))
        return false;
    total_spec += ts;

    out.chain.reserve(parts.size() - 1);
    for (int k = (int)parts.size() - 2; k >= 0; --k) {
        SimpleSelector sp;
        int ps = 0;
        if (!parse_simple_part(parts[k], sp, ps, depth))
            return false;
        sp.combinator = combs[k];
        total_spec += ps;
        out.chain.push_back(std::move(sp));
    }
    out.spec = total_spec;
    out.required_ancestor_bloom = compute_selector_ancestor_bloom(out);
    return true;
}

bool parse_selector(const std::string &raw, Selector &out) {
    return parse_selector_depth(raw, out, 0);
}

static inline uint64_t class_bloom_bits(std::string_view lower_cls) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : lower_cls) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return (1ULL << (h & 63u)) | (1ULL << ((h >> 6) & 63u));
}

static inline uint64_t simple_class_bloom(const SimpleSelector &s) {
    uint64_t bits = 0;
    for (const auto &cl : s.classes)
        bits |= class_bloom_bits(cl);
    for (const auto &ac : s.attrs) {
        if (ac.name == "class" && (ac.op == AttrOp::Word || ac.op == AttrOp::Equals) && !ac.val.empty()) {
            // Note: ac.val may have mixed case; lowercase before hashing
            std::string low = to_lower(ac.val);
            bits |= class_bloom_bits(low);
        }
    }
    return bits;
}

static uint64_t compute_selector_ancestor_bloom(const Selector &sel) {
    uint64_t bits = 0;
    for (const auto &part : sel.chain) {
        if (part.combinator == ' ' || part.combinator == '>')
            bits |= simple_class_bloom(part);
    }
    return bits;
}

static bool match_simple(const DomNode *el, const SimpleSelector &s, uint64_t parent_bloom = ~0ULL);
static bool match_selector_bloom(const DomNode *el, const Selector &sel, uint64_t parent_bloom);

static bool match_simple(const DomNode *el, const SimpleSelector &s, uint64_t parent_bloom) {
    if (!el || !el->is_element()) return false;
    if (!s.tag.empty() && el->tag != s.tag) return false;
    if (!s.id.empty()) {
        const std::string *id = el->find_attr("id");
        if (!id || !ascii_ieq(*id, s.id)) return false;
    }
    if (!s.classes.empty()) {
        const std::string *c = el->find_attr("class");
        if (!c || c->empty()) return false;
        for (const auto &cl : s.classes) {
            if (!class_list_contains_ci(*c, cl)) return false;
        }
    }
    for (const auto &ac : s.attrs) {
        const std::string *av = el->find_attr(ac.name);
        if (!av) return false;
        if (ac.op == AttrOp::Exists) continue;
        if (ac.op == AttrOp::Equals) {
            if (!ascii_ieq(*av, ac.val)) return false;
            continue;
        }
        if (ac.op == AttrOp::Word) {
            if (!class_list_contains_ci(*av, ac.val)) return false;
            continue;
        }
        std::string low = to_lower(*av);
        switch (ac.op) {
            case AttrOp::Prefix: if (low.rfind(ac.val, 0) != 0) return false; break;
            case AttrOp::Suffix:
                if (ac.val.size() > low.size() ||
                    low.compare(low.size() - ac.val.size(), ac.val.size(), ac.val) != 0)
                    return false;
                break;
            case AttrOp::Substr:
                if (low.find(ac.val) == std::string::npos) return false;
                break;
            default: break;
        }
    }
    switch (s.pseudo) {
        case PseudoKind::FirstChild:
            if (el->prev_element_sibling() != nullptr) return false;
            break;
        case PseudoKind::LastChild:
            if (el->next_element_sibling() != nullptr) return false;
            break;
        case PseudoKind::Root:
            if (el->tag != "html") return false;
            break;
        case PseudoKind::Link:
            if (!((el->tag == "a" || el->tag == "area") && el->has_attr("href"))) return false;
            break;
        case PseudoKind::Checked:
            if (!el->current_checked()) return false;
            break;
        case PseudoKind::NthChild: {
            int idx = el->element_index();
            if (s.nth_a == 0) {
                if (idx != s.nth_b) return false;
            } else {
                int diff = idx - s.nth_b;
                if (diff % s.nth_a != 0 || diff / s.nth_a < 0) return false;
            }
            break;
        }
        default: break;
    }
    if (s.neg_checked && el->current_checked())
        return false;
    // Check positive :where()/:is() filters BEFORE :not() filters (e.g. `.prose :where(h1,p):not(:where(.not-prose,.not-prose *))`)
    for (const auto &grp : s.any_of_groups) {
        bool any_hit = false;
        for (const auto &sub : grp) {
            if (sub && match_selector_bloom(el, *sub, parent_bloom)) {
                any_hit = true;
                break;
            }
        }
        if (!any_hit) return false;
    }
    for (const SimpleSelector &inner : s.negations) {
        if (match_simple(el, inner, parent_bloom)) return false;
    }
    return true;
}

static bool match_chain(const DomNode *el, const std::vector<SimpleSelector> &chain, size_t idx) {
    if (idx >= chain.size()) return true;
    const SimpleSelector &part = chain[idx];
    if (part.combinator == '>') {
        const DomNode *p = el->parent;
        if (!p || !p->is_element()) return false;
        return match_simple(p, part) && match_chain(p, chain, idx + 1);
    }
    if (part.combinator == '+') {
        // Check ancestor suffix once before inspecting sibling
        if (idx + 1 < chain.size() && (chain[idx + 1].combinator == '>' || chain[idx + 1].combinator == ' ')) {
            if (!match_chain(el, chain, idx + 1)) return false;
            const DomNode *prev = el->prev_element_sibling();
            return prev && match_simple(prev, part);
        }
        const DomNode *prev = el->prev_element_sibling();
        if (!prev) return false;
        return match_simple(prev, part) && match_chain(prev, chain, idx + 1);
    }
    if (part.combinator == '~') {
        // All siblings share the exact same parent/ancestors — check ancestor suffix ONCE
        // before walking preceding siblings (eliminates O(N^2) on `.space-y-* > * ~ *`).
        if (idx + 1 < chain.size() && (chain[idx + 1].combinator == '>' || chain[idx + 1].combinator == ' ')) {
            if (!match_chain(el, chain, idx + 1)) return false;
            for (const DomNode *prev = el->prev_element_sibling(); prev; prev = prev->prev_element_sibling()) {
                if (match_simple(prev, part))
                    return true;
            }
            return false;
        }
        for (const DomNode *prev = el->prev_element_sibling(); prev; prev = prev->prev_element_sibling()) {
            if (match_simple(prev, part) && match_chain(prev, chain, idx + 1))
                return true;
        }
        return false;
    }
    // Descendant ' '
    for (const DomNode *p = el->parent; p && p->is_element(); p = p->parent) {
        if (match_simple(p, part) && match_chain(p, chain, idx + 1))
            return true;
    }
    return false;
}

static bool match_selector_bloom(const DomNode *el, const Selector &sel, uint64_t parent_bloom) {
    if ((parent_bloom & sel.required_ancestor_bloom) != sel.required_ancestor_bloom)
        return false;
    if (!match_simple(el, sel.target, parent_bloom)) return false;
    return match_chain(el, sel.chain, 0);
}

bool match_selector(const DomNode *el, const Selector &sel) {
    if (!match_simple(el, sel.target, ~0ULL)) return false;
    return match_chain(el, sel.chain, 0);
}

// ---------------------------------------------------------------------------
// Stylesheet parsing
// ---------------------------------------------------------------------------
static std::string strip_comments(const std::string &css) {
    std::string out;
    out.reserve(css.size());
    size_t i = 0;
    while (i < css.size()) {
        if (i + 1 < css.size() && css[i] == '/' && css[i + 1] == '*') {
            size_t end = css.find("*/", i + 2);
            if (end == std::string::npos) break;
            i = end + 2;
        } else {
            out += css[i++];
        }
    }
    return out;
}

static size_t match_brace(const std::string &s, size_t open_pos) {
    int depth = 0;
    bool in_sq = false, in_dq = false;
    for (size_t i = open_pos; i < s.size(); ++i) {
        char c = s[i];
        if (c == '\\') { ++i; continue; }
        if (c == '\'' && !in_dq) in_sq = !in_sq;
        else if (c == '"' && !in_sq) in_dq = !in_dq;
        else if (!in_sq && !in_dq) {
            if (c == '{') ++depth;
            else if (c == '}') { if (--depth == 0) return i; }
        }
    }
    return std::string::npos;
}

static CssPropId classify_css_prop(const std::string &p) {
    static const std::unordered_map<std::string, CssPropId> kMap = {
        {"color", CssPropId::Color},
        {"background-color", CssPropId::BackgroundColor},
        {"background-image", CssPropId::BackgroundImage},
        {"background-size", CssPropId::BackgroundSize},
        {"background-position", CssPropId::BackgroundPosition},
        {"mask-image", CssPropId::MaskImage},
        {"-webkit-mask-image", CssPropId::MaskImage},
        {"background", CssPropId::Background},
        {"fill", CssPropId::Fill},
        {"position", CssPropId::Position},
        {"z-index", CssPropId::ZIndex},
        {"left", CssPropId::Left},
        {"top", CssPropId::Top},
        {"right", CssPropId::Right},
        {"bottom", CssPropId::Bottom},
        {"inset", CssPropId::Inset},
        {"inset-inline", CssPropId::InsetInline},
        {"inset-inline-start", CssPropId::InsetInlineStart},
        {"inset-inline-end", CssPropId::InsetInlineEnd},
        {"inset-block", CssPropId::InsetBlock},
        {"inset-block-start", CssPropId::InsetBlockStart},
        {"inset-block-end", CssPropId::InsetBlockEnd},
        {"cursor", CssPropId::Cursor},
        {"pointer-events", CssPropId::PointerEvents},
        {"float", CssPropId::Float},
        {"clear", CssPropId::Clear},
        {"clip", CssPropId::Clip},
        {"clip-path", CssPropId::ClipPath},
        {"transform", CssPropId::Transform},
        {"translate", CssPropId::Transform},
        {"box-shadow", CssPropId::BoxShadow},
        {"display", CssPropId::Display},
        {"visibility", CssPropId::Visibility},
        {"opacity", CssPropId::Opacity},
        {"font-size", CssPropId::FontSize},
        {"font-weight", CssPropId::FontWeight},
        {"font-style", CssPropId::FontStyle},
        {"font-family", CssPropId::FontFamily},
        {"text-decoration", CssPropId::TextDecoration},
        {"text-decoration-line", CssPropId::TextDecoration},
        {"text-transform", CssPropId::TextTransform},
        {"text-align", CssPropId::TextAlign},
        {"white-space", CssPropId::WhiteSpace},
        {"line-height", CssPropId::LineHeight},
        {"letter-spacing", CssPropId::LetterSpacing},
        {"width", CssPropId::Width},
        {"min-width", CssPropId::MinWidth},
        {"max-width", CssPropId::MaxWidth},
        {"height", CssPropId::Height},
        {"min-height", CssPropId::MinHeight},
        {"max-height", CssPropId::MaxHeight},
        {"padding", CssPropId::Padding},
        {"padding-top", CssPropId::PaddingTop},
        {"padding-right", CssPropId::PaddingRight},
        {"padding-bottom", CssPropId::PaddingBottom},
        {"padding-left", CssPropId::PaddingLeft},
        {"padding-inline", CssPropId::PaddingInline},
        {"padding-inline-start", CssPropId::PaddingInlineStart},
        {"padding-inline-end", CssPropId::PaddingInlineEnd},
        {"padding-block", CssPropId::PaddingBlock},
        {"padding-block-start", CssPropId::PaddingBlockStart},
        {"padding-block-end", CssPropId::PaddingBlockEnd},
        {"margin", CssPropId::Margin},
        {"margin-top", CssPropId::MarginTop},
        {"margin-right", CssPropId::MarginRight},
        {"margin-bottom", CssPropId::MarginBottom},
        {"margin-left", CssPropId::MarginLeft},
        {"margin-inline", CssPropId::MarginInline},
        {"margin-inline-start", CssPropId::MarginInlineStart},
        {"margin-inline-end", CssPropId::MarginInlineEnd},
        {"margin-block", CssPropId::MarginBlock},
        {"margin-block-start", CssPropId::MarginBlockStart},
        {"margin-block-end", CssPropId::MarginBlockEnd},
        {"grid-template-columns", CssPropId::GridTemplateColumns},
        {"border", CssPropId::Border},
        {"border-top", CssPropId::BorderTop},
        {"border-right", CssPropId::BorderRight},
        {"border-bottom", CssPropId::BorderBottom},
        {"border-left", CssPropId::BorderLeft},
        {"border-top-width", CssPropId::BorderTopWidth},
        {"border-right-width", CssPropId::BorderRightWidth},
        {"border-bottom-width", CssPropId::BorderBottomWidth},
        {"border-left-width", CssPropId::BorderLeftWidth},
        {"border-width", CssPropId::BorderWidth},
        {"border-color", CssPropId::BorderColor},
        {"border-radius", CssPropId::BorderRadius},
        {"box-sizing", CssPropId::BoxSizing},
        {"overflow", CssPropId::Overflow},
        {"overflow-x", CssPropId::Overflow},
        {"overflow-y", CssPropId::Overflow},
        {"flex-direction", CssPropId::FlexDirection},
        {"flex-flow", CssPropId::FlexFlow},
        {"justify-content", CssPropId::JustifyContent},
        {"align-items", CssPropId::AlignItems},
        {"gap", CssPropId::Gap},
        {"column-gap", CssPropId::Gap},
        {"row-gap", CssPropId::Gap},
        {"flex-grow", CssPropId::FlexGrow},
        {"flex-basis", CssPropId::FlexBasis},
        {"flex", CssPropId::Flex},
        {"flex-wrap", CssPropId::FlexWrap},
        {"order", CssPropId::Order},
        {"list-style", CssPropId::ListStyle},
        {"list-style-type", CssPropId::ListStyle}
    };
    auto it = kMap.find(p);
    return it != kMap.end() ? it->second : CssPropId::Unknown;
}

static void parse_decls(const std::string &body, std::vector<CssDecl> &out) {
    size_t i = 0;
    while (i < body.size()) {
        // Split on ';' outside parens/quotes
        size_t start = i;
        int paren = 0;
        bool sq = false, dq = false;
        while (i < body.size()) {
            char c = body[i];
            if (c == '\\') { i += 2; continue; }
            if (c == '\'' && !dq) sq = !sq;
            else if (c == '"' && !sq) dq = !dq;
            else if (!sq && !dq) {
                if (c == '(') ++paren;
                else if (c == ')' && paren > 0) --paren;
                else if (c == ';' && paren == 0) break;
            }
            ++i;
        }
        std::string item = trim(std::string_view(body).substr(start, i - start));
        if (i < body.size() && body[i] == ';') ++i;
        if (item.empty()) continue;

        size_t colon = item.find(':');
        if (colon == std::string::npos) continue;
        std::string prop = trim(std::string_view(item).substr(0, colon));
        std::string val  = trim(std::string_view(item).substr(colon + 1));
        if (prop.empty() || val.empty()) continue;
        if (prop.rfind("--", 0) != 0)
            prop = to_lower(prop);

        bool imp = false;
        std::string vlow = to_lower(val);
        size_t ip = vlow.rfind("!important");
        if (ip != std::string::npos) {
            imp = true;
            val = trim(std::string_view(val).substr(0, ip));
        }
        if (!val.empty()) {
            bool is_cp = (prop.size() >= 2 && prop[0] == '-' && prop[1] == '-');
            bool has_v = (val.find("var(") != std::string::npos);
            CssPropId pid = is_cp ? CssPropId::Unknown : classify_css_prop(prop);
            std::string vl = (!is_cp && !has_v && pid != CssPropId::Unknown) ? to_lower(val) : std::string{};
            out.push_back(CssDecl{ std::move(prop), std::move(val), std::move(vl), pid, imp, is_cp, has_v });
        }
    }
}

static bool eval_media_query(const std::string &head, float viewport_w, bool dark_mode) {
    std::string l = to_lower(head);
    if (l.find("print") != std::string::npos && l.find("screen") == std::string::npos)
        return false;
    if (l.find("prefers-reduced-motion") != std::string::npos &&
        l.find("reduce") != std::string::npos)
        return false;
    if (l.find("prefers-color-scheme") != std::string::npos) {
        if (l.find("dark") != std::string::npos && !dark_mode) return false;
        if (l.find("light") != std::string::npos && dark_mode) return false;
    }
    if (l.find("hover:none") != std::string::npos || l.find("hover: none") != std::string::npos)
        return false;
    if (l.find("pointer:coarse") != std::string::npos || l.find("pointer: coarse") != std::string::npos)
        return false;
    if (l.find("display-mode:standalone") != std::string::npos || l.find("display-mode: standalone") != std::string::npos)
        return false;
    if (l.find("forced-colors:active") != std::string::npos || l.find("forced-colors: active") != std::string::npos)
        return false;

    bool negated = (l.find("@media not ") != std::string::npos);

    auto find_px = [&](const char *key) -> float {
        size_t p = l.find(key);
        if (p == std::string::npos) return -1.f;
        p += std::strlen(key);
        while (p < l.size() && (l[p] == ':' || std::isspace((unsigned char)l[p]))) ++p;
        if (p >= l.size()) return -1.f;
        size_t start = p;
        int pd = 0;
        while (p < l.size()) {
            if (l[p] == '(') ++pd;
            else if (l[p] == ')') { if (pd == 0) break; --pd; }
            ++p;
        }
        std::string vstr = trim(std::string_view(l).substr(start, p - start));
        float px = 0.f, pct = 0.f;
        if (parse_css_length(vstr, kCssRootPx, viewport_w, px, pct))
            return px;
        return -1.f;
    };

    bool match = true;
    float maxw = find_px("max-width");
    if (maxw > 0.f && viewport_w > maxw) match = false;
    float minw = find_px("min-width");
    if (minw > 0.f && viewport_w < minw) match = false;

    // CSS Media Queries Level 4 range syntax: (width >= 48rem), (width <= 600px), (width < ...), (width > ...)
    size_t pos = 0;
    while ((pos = l.find("(width", pos)) != std::string::npos) {
        size_t p = pos + 6;
        while (p < l.size() && std::isspace((unsigned char)l[p])) ++p;
        std::string op;
        if (p < l.size() && (l[p] == '>' || l[p] == '<')) {
            op.push_back(l[p++]);
            if (p < l.size() && l[p] == '=') op.push_back(l[p++]);
        }
        if (!op.empty()) {
            while (p < l.size() && std::isspace((unsigned char)l[p])) ++p;
            size_t start = p;
            int pd = 0;
            while (p < l.size()) {
                if (l[p] == '(') ++pd;
                else if (l[p] == ')') { if (pd == 0) break; --pd; }
                ++p;
            }
            float px = 0.f, pct = 0.f;
            std::string vstr = trim(std::string_view(l).substr(start, p - start));
            if (parse_css_length(vstr, kCssRootPx, viewport_w, px, pct)) {
                if (op == ">=" && !(viewport_w >= px)) match = false;
                else if (op == ">"  && !(viewport_w >  px)) match = false;
                else if (op == "<=" && !(viewport_w <= px)) match = false;
                else if (op == "<"  && !(viewport_w <  px)) match = false;
            }
        }
        pos += 6;
    }
    return negated ? !match : match;
}

static void parse_rules_rec(const std::string &s, size_t &i, size_t end,
                            Stylesheet &ss, int &order, int origin,
                            float viewport_w, bool dark_mode) {
    while (i < end) {
        while (i < end && std::isspace((unsigned char)s[i])) ++i;
        if (i >= end) break;
        if (s[i] == '}') { ++i; break; }
        if (s[i] == '@') {
            size_t start = i;
            while (i < end && s[i] != '{' && s[i] != ';') ++i;
            std::string head = s.substr(start, i - start);
            if (i >= end) break;
            if (s[i] == ';') { ++i; continue; }
            size_t close = match_brace(s, i);
            if (close == std::string::npos) { i = end; break; }
            std::string hl = to_lower(trim(head));
            if (hl.rfind("@media", 0) == 0) {
                if (eval_media_query(head, viewport_w, dark_mode)) {
                    size_t j = i + 1;
                    parse_rules_rec(s, j, close, ss, order, origin, viewport_w, dark_mode);
                }
            } else if (hl.rfind("@supports", 0) == 0) {
                // Skip `@supports not (...)` fallbacks for legacy browsers
                if (hl.find("not ") == std::string::npos && hl.find("not(") == std::string::npos) {
                    size_t j = i + 1;
                    parse_rules_rec(s, j, close, ss, order, origin, viewport_w, dark_mode);
                }
            } else if (hl.rfind("@layer", 0) == 0) {
                size_t j = i + 1;
                parse_rules_rec(s, j, close, ss, order, origin, viewport_w, dark_mode);
            }
            i = close + 1;
            continue;
        }
        size_t sel_b = i;
        while (i < end && s[i] != '{' && s[i] != '}') {
            if (s[i] == '\\' && i + 1 < end) { i += 2; continue; }
            ++i;
        }
        if (i >= end) break;
        if (s[i] == '}') { ++i; continue; }
        std::string sels = s.substr(sel_b, i - sel_b);
        size_t close = match_brace(s, i);
        if (close == std::string::npos) { i = end; break; }
        std::string body = s.substr(i + 1, close - (i + 1));
        i = close + 1;

        std::vector<CssDecl> decls;
        parse_decls(body, decls);
        if (decls.empty()) continue;

        bool rule_cp = false, rule_imp = false;
        for (const auto &d : decls) {
            if (d.is_custom_prop) rule_cp = true;
            if (d.important) rule_imp = true;
        }

        // Split comma-separated selectors (respecting (), [], and \ escapes)
        for (const std::string &one : split_top_commas(sels)) {
            if (one.empty()) continue;
            Selector sel;
            if (!parse_selector(one, sel)) continue;
            CssRule r;
            r.sel = std::move(sel);
            r.decls = decls;
            r.order = order++;
            r.origin = origin;
            r.has_custom_prop = rule_cp;
            r.has_important = rule_imp;
            ss.rules.push_back(std::move(r));
        }
    }
}

void Stylesheet::clear() {
    rules.clear();
    by_id.clear();
    by_class.clear();
    by_tag.clear();
    by_attr.clear();
    universal_rules.clear();
    has_mask_image_rules = false;
    has_unclassed_mask_rules = false;
    mask_classes.clear();
    has_float_rules = false;
    has_contents_or_order_rules = false;
    has_fill_rules = false;
    indexed = false;
}

void Stylesheet::build_index() const {
    if (indexed) return;
    indexed = true;
    by_id.clear();
    by_class.clear();
    by_tag.clear();
    by_attr.clear();
    universal_rules.clear();
    has_mask_image_rules = false;
    has_unclassed_mask_rules = false;
    mask_classes.clear();
    has_float_rules = false;
    has_contents_or_order_rules = false;
    has_fill_rules = false;

    auto index_by_simple = [&](const SimpleSelector &t, const CssRule *r) -> bool {
        if (!t.id.empty()) {
            by_id[t.id].push_back(r);
            return true;
        }
        if (!t.classes.empty()) {
            by_class[t.classes[0]].push_back(r);
            return true;
        }
        if (!t.tag.empty()) {
            by_tag[t.tag].push_back(r);
            return true;
        }
        if (t.pseudo == PseudoKind::Root) {
            by_tag["html"].push_back(r);
            return true;
        }
        if (!t.attrs.empty()) {
            by_attr[t.attrs[0].name].push_back(r);
            return true;
        }
        return false;
    };

    auto inspect_positional = [](const auto &self, const SimpleSelector &ss,
                                 bool &first_last, bool &nth_sib) -> void {
        if (ss.pseudo == PseudoKind::FirstChild || ss.pseudo == PseudoKind::LastChild)
            first_last = true;
        else if (ss.pseudo == PseudoKind::NthChild)
            nth_sib = true;
        for (const auto &neg : ss.negations)
            self(self, neg, first_last, nth_sib);
        for (const auto &grp : ss.any_of_groups) {
            for (const auto &alt : grp) {
                if (!alt) continue;
                self(self, alt->target, first_last, nth_sib);
                if (!alt->chain.empty() && (alt->chain[0].combinator == '+' || alt->chain[0].combinator == '~'))
                    nth_sib = true;
            }
        }
    };

    int next_const_var_bit = 0;

    for (const auto &r : rules) {
        bool fl = false, ns = false;
        inspect_positional(inspect_positional, r.sel.target, fl, ns);
        if (!r.sel.chain.empty() &&
            (r.sel.chain[0].combinator == '+' || r.sel.chain[0].combinator == '~'))
            ns = true;
        r.has_first_or_last_child = fl;
        r.has_nth_or_sibling = ns;
        r.has_known_prop = false;
        r.const_var_rule_bit = 0;

        bool any_var_in_custom = false;
        for (const auto &d : r.decls) {
            if (d.is_custom_prop) {
                if (d.has_var) any_var_in_custom = true;
            } else if (d.prop_id != CssPropId::Unknown) {
                r.has_known_prop = true;
            }
            if (d.prop_id == CssPropId::MaskImage) {
                has_mask_image_rules = true;
                if (r.sel.target.classes.empty()) has_unclassed_mask_rules = true;
                else for (const auto &cl : r.sel.target.classes) mask_classes.insert(cl);
            } else if (d.prop_id == CssPropId::Float) {
                if (d.val_lower != "none") has_float_rules = true;
            } else if (d.prop_id == CssPropId::Order) {
                has_contents_or_order_rules = true;
            } else if (d.prop_id == CssPropId::Display && d.val_lower == "contents") {
                has_contents_or_order_rules = true;
            } else if (d.prop_id == CssPropId::Fill) {
                has_fill_rules = true;
            }
        }

        // Prune dead rules whose declarations are all unsupported (no custom props, no handled props)
        if (!r.has_custom_prop && !r.has_known_prop)
            continue;

        if (index_by_simple(r.sel.target, &r))
            continue;

        // Index rules targeting :where(...) / :is(...) (e.g. `.prose :where(h1, p, code):not(...)`)
        bool indexed_any = false;
        if (!r.sel.target.any_of_groups.empty()) {
            const auto &grp = r.sel.target.any_of_groups[0];
            bool all_indexable = !grp.empty();
            for (const auto &alt : grp) {
                if (!alt) { all_indexable = false; break; }
                const SimpleSelector &at = alt->target;
                if (at.id.empty() && at.classes.empty() && at.tag.empty() &&
                    at.pseudo != PseudoKind::Root && at.attrs.empty()) {
                    all_indexable = false;
                    break;
                }
            }
            if (all_indexable) {
                for (const auto &alt : grp)
                    index_by_simple(alt->target, &r);
                indexed_any = true;
            }
        }
        if (!indexed_any) {
            if (r.has_custom_prop && !any_var_in_custom && next_const_var_bit < 63)
                r.const_var_rule_bit = (1ULL << next_const_var_bit++);
            universal_rules.push_back(&r);
        }
    }
}

void parse_stylesheet(const std::string &css, Stylesheet &sheet,
                      float viewport_w, bool dark_mode, int origin) {
    std::string clean = strip_comments(css);
    size_t i = 0;
    int order = (int)sheet.rules.size();
    sheet.indexed = false;
    parse_rules_rec(clean, i, clean.size(), sheet, order, origin, viewport_w, dark_mode);
}

void add_user_agent_styles(Stylesheet &sheet, bool dark_mode) {
    const char *link_col = dark_mode ? "#60a5fa" : "#1d4ed8";
    const char *code_bg  = dark_mode ? "#1e293b" : "#f1f5f9";
    const char *quote_bd = dark_mode ? "#475569" : "#cbd5e1";
    std::string ua = R"CSS(
head, title, meta, link, style, script, noscript, template, datalist { display: none; }
dialog:not([open]) { display: none; }
html, div, section, article, main, header, footer, nav, aside, figure, figcaption, details, summary, address, fieldset, dialog { display: block; }
form { display: block; margin-bottom: 14px; }
body { display: block; margin: 8px; }
span, a, strong, b, em, i, u, s, strike, del, ins, code, kbd, samp, small, sub, sup, mark, abbr, cite, q, time, label { display: inline; }
h1 { display: block; font-size: 32px; font-weight: bold; margin-top: 16px; margin-bottom: 10px; }
h2 { display: block; font-size: 24px; font-weight: bold; margin-top: 14px; margin-bottom: 8px; }
h3 { display: block; font-size: 20px; font-weight: bold; margin-top: 12px; margin-bottom: 6px; }
h4 { display: block; font-size: 17px; font-weight: bold; margin-top: 10px; margin-bottom: 6px; }
h5 { display: block; font-size: 15px; font-weight: bold; margin-top: 8px; margin-bottom: 4px; }
h6 { display: block; font-size: 13px; font-weight: bold; margin-top: 8px; margin-bottom: 4px; }
p  { display: block; margin-top: 0px; margin-bottom: 10px; }
ul, ol { display: block; margin-top: 6px; margin-bottom: 10px; padding-left: 24px; }
li { display: list-item; margin-bottom: 3px; }
b, strong { font-weight: bold; }
i, em, cite, dfn { font-style: italic; }
u, ins { text-decoration: underline; }
s, strike, del { text-decoration: line-through; }
small { font-size: 13px; }
sub, sup { font-size: 12px; }
pre { display: block; white-space: pre; padding: 10px 12px; border-radius: 6px; margin-top: 8px; margin-bottom: 10px; font-family: monospace; font-size: 14px; }
code, kbd, samp, tt { font-family: monospace; font-size: 14px; }
blockquote { display: block; padding-left: 16px; margin-top: 8px; margin-bottom: 10px; }
table { display: table; text-align: left; }
tr { display: table-row; }
td, th { display: table-cell; padding: 1px; }
th { font-weight: bold; }
center { display: block; text-align: center; }
)CSS";
    ua += std::string("a { color: ") + link_col + "; text-decoration: underline; }\n";
    ua += std::string("pre { background-color: ") + code_bg + "; }\n";
    ua += std::string("blockquote { border-left: 3px solid ") + quote_bd + "; }\n";
    parse_stylesheet(ua, sheet, 1200.0f, dark_mode, /*origin=*/0);
}

// ---------------------------------------------------------------------------
// CSS var(--name, fallback) expansion
// ---------------------------------------------------------------------------
static std::string resolve_vars(const std::string &val,
                                const ComputedStyle::VarScope *vars,
                                int depth = 0) {
    if (depth > 8 || val.find("var(") == std::string::npos)
        return val;
    std::string out;
    size_t i = 0;
    while (i < val.size()) {
        size_t pos = val.find("var(", i);
        if (pos == std::string::npos) {
            out.append(val, i, std::string::npos);
            break;
        }
        out.append(val, i, pos - i);
        size_t j = pos + 4;
        int paren = 1;
        while (j < val.size() && paren > 0) {
            if (val[j] == '(') ++paren;
            else if (val[j] == ')') --paren;
            ++j;
        }
        if (paren != 0) {
            out.append(val, pos, std::string::npos);
            break;
        }
        std::string inner = val.substr(pos + 4, (j - 1) - (pos + 4));
        // Split at first top-level comma
        size_t comma = std::string::npos;
        int p2 = 0;
        for (size_t k = 0; k < inner.size(); ++k) {
            if (inner[k] == '(') ++p2;
            else if (inner[k] == ')' && p2 > 0) --p2;
            else if (inner[k] == ',' && p2 == 0) { comma = k; break; }
        }
        std::string name = trim(comma == std::string::npos ? inner : inner.substr(0, comma));
        std::string fb   = (comma == std::string::npos) ? "" : trim(inner.substr(comma + 1));
        const std::string *found = vars ? vars->find(name) : nullptr;
        if (found && !found->empty())
            out += resolve_vars(*found, vars, depth + 1);
        else
            out += resolve_vars(fb, vars, depth + 1);
        i = j;
    }
    return out;
}

static std::vector<std::string> split_ws_tokens(const std::string &s) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && std::isspace((unsigned char)s[i])) ++i;
        if (i >= s.size()) break;
        size_t start = i;
        int paren = 0;
        while (i < s.size()) {
            if (s[i] == '(') ++paren;
            else if (s[i] == ')' && paren > 0) --paren;
            else if (paren == 0 && std::isspace((unsigned char)s[i])) break;
            ++i;
        }
        out.push_back(s.substr(start, i - start));
    }
    return out;
}

static void parse_4_sides(const std::string &val, float em_px, float vw,
                          float &t, float &r, float &b, float &l,
                          bool *auto_x = nullptr) {
    auto toks = split_ws_tokens(val);
    if (toks.empty()) return;
    float nums[4] = {0, 0, 0, 0};
    bool is_auto[4] = {false, false, false, false};
    int n = std::min((int)toks.size(), 4);
    for (int k = 0; k < n; ++k) {
        std::string tl = to_lower(toks[k]);
        if (tl == "auto") { is_auto[k] = true; nums[k] = 0.0f; continue; }
        float px = 0, pct = 0;
        if (parse_css_length(tl, em_px, vw, px, pct))
            nums[k] = px;
    }
    if (n == 1) {
        t = r = b = l = nums[0];
        if (auto_x && is_auto[0]) *auto_x = true;
    } else if (n == 2) {
        t = b = nums[0];
        r = l = nums[1];
        if (auto_x && is_auto[1]) *auto_x = true;
    } else if (n == 3) {
        t = nums[0]; r = l = nums[1]; b = nums[2];
        if (auto_x && is_auto[1]) *auto_x = true;
    } else {
        t = nums[0]; r = nums[1]; b = nums[2]; l = nums[3];
        if (auto_x && is_auto[1] && is_auto[3]) *auto_x = true;
    }
}

static std::string extract_css_url(const std::string &val) {
    size_t u = to_lower(val).find("url(");
    if (u == std::string::npos) return {};
    size_t i = u + 4;
    while (i < val.size() && std::isspace((unsigned char)val[i])) ++i;
    if (i >= val.size()) return {};
    if (val[i] == '"' || val[i] == '\'') {
        char q = val[i++];
        std::string out;
        while (i < val.size()) {
            if (val[i] == '\\' && i + 1 < val.size()) {
                out += val[i + 1];
                i += 2;
                continue;
            }
            if (val[i] == q) return out;
            out += val[i++];
        }
        return {};
    }
    size_t close = val.find(')', i);
    if (close == std::string::npos) return {};
    return trim(std::string_view(val).substr(i, close - i));
}

static void apply_decl(const CssDecl &d, ComputedStyle &cs,
                       const ComputedStyle &parent_style,
                       float parent_font_css_px, float viewport_w,
                       const std::string &base_url, bool is_author) {
    if (d.is_custom_prop || d.prop_id == CssPropId::Unknown)
        return;
    std::string resolved;
    std::string low_buf;
    const std::string &val = d.has_var ? (resolved = resolve_vars(d.val, cs.vars.get())) : d.val;
    const std::string &low = d.has_var ? (low_buf = to_lower(trim(val))) : d.val_lower;
    float em_px = cs.text.fontSize / kCssFontScale;

    switch (d.prop_id) {
        case CssPropId::Color: {
            if (low == "inherit") {
                cs.text.fgColor = parent_style.text.fgColor;
            } else {
                bool ok = false;
                NVGcolor c = parse_css_color(low, ok);
                if (ok) cs.text.fgColor = c;
            }
            break;
        }
        case CssPropId::BackgroundColor:
            if (low == "inherit") {
                cs.background_color = parent_style.background_color;
                cs.bg_current_color = parent_style.bg_current_color;
            } else if (low == "currentcolor") {
                cs.bg_current_color = true;
                cs.background_color = cs.text.fgColor;
            } else {
                bool ok = false;
                NVGcolor c = parse_css_color(low, ok);
                if (ok) { cs.background_color = c; cs.bg_current_color = false; }
            }
            break;
        case CssPropId::BackgroundImage: {
            if (low == "none") {
                cs.background_image_url.clear();
            } else {
                std::string u = extract_css_url(val);
                if (!u.empty()) cs.background_image_url = resolve_url(base_url, u);
            }
            break;
        }
        case CssPropId::BackgroundSize:
            cs.bg_cover = (low == "cover" || low.find("100%") != std::string::npos ||
                           low.find("100vw") != std::string::npos);
            break;
        case CssPropId::BackgroundPosition:
            cs.bg_pos_top = (low.find("top") != std::string::npos);
            cs.bg_pos_right = (low.find("right") != std::string::npos);
            break;
        case CssPropId::MaskImage: {
            std::string u = extract_css_url(val);
            if (!u.empty()) cs.mask_image_url = resolve_url(base_url, u);
            break;
        }
        case CssPropId::Fill:
            if (low == "none" || low == "transparent") {
                cs.has_svg_fill = true;
                cs.svg_fill_own = true;
                cs.svg_fill_current_color = false;
                cs.svg_fill = nvgRGBA(0, 0, 0, 0);
            } else if (low == "currentcolor") {
                cs.has_svg_fill = true;
                cs.svg_fill_own = true;
                cs.svg_fill_current_color = true;
                cs.svg_fill = cs.text.fgColor;
            } else {
                bool ok = false;
                NVGcolor c = parse_css_color(low, ok);
                if (ok) {
                    cs.has_svg_fill = true;
                    cs.svg_fill_own = true;
                    cs.svg_fill_current_color = false;
                    cs.svg_fill = c;
                }
            }
            break;
        case CssPropId::Background: {
            std::string u = extract_css_url(val);
            if (!u.empty()) cs.background_image_url = resolve_url(base_url, u);
            for (const auto &tok : split_ws_tokens(val)) {
                if (ascii_ieq(tok, "currentcolor")) {
                    cs.bg_current_color = true;
                    cs.background_color = cs.text.fgColor;
                    break;
                }
                bool ok = false;
                NVGcolor c = parse_css_color(tok, ok);
                if (ok) { cs.background_color = c; cs.bg_current_color = false; break; }
            }
            break;
        }
        case CssPropId::Position:
            if (low == "absolute") cs.position = Position::Absolute;
            else if (low == "fixed") cs.position = Position::Fixed;
            else if (low == "relative") cs.position = Position::Relative;
            else if (low == "sticky") cs.position = Position::Sticky;
            else cs.position = Position::Static;
            break;
        case CssPropId::ZIndex:
            if (low != "auto") {
                char *end = nullptr;
                long zv = std::strtol(low.c_str(), &end, 10);
                if (end != low.c_str()) { cs.has_z_index = true; cs.z_index = (int)zv; }
            }
            break;
        case CssPropId::Left:
        case CssPropId::Top:
        case CssPropId::Right:
        case CssPropId::Bottom:
        case CssPropId::InsetInlineStart:
        case CssPropId::InsetInlineEnd:
        case CssPropId::InsetBlockStart:
        case CssPropId::InsetBlockEnd:
            if (low != "auto") {
                float px = 0.f, pct = 0.f;
                if (parse_css_length(low, parent_font_css_px, viewport_w, px, pct)) {
                    if (d.prop_id == CssPropId::Left || d.prop_id == CssPropId::InsetInlineStart)        { cs.has_left = true;   cs.left_px = px; }
                    else if (d.prop_id == CssPropId::Top || d.prop_id == CssPropId::InsetBlockStart)     { cs.has_top = true;    cs.top_px = px; }
                    else if (d.prop_id == CssPropId::Right || d.prop_id == CssPropId::InsetInlineEnd)    { cs.has_right = true;  cs.right_px = px; }
                    else                                                                                 { cs.has_bottom = true; cs.bottom_px = px; }
                }
            }
            break;
        case CssPropId::Inset:
        case CssPropId::InsetInline:
        case CssPropId::InsetBlock: {
            auto toks = split_ws_tokens(low);
            auto parse_side = [&](const std::string &tok, bool &has, float &out) {
                if (tok == "auto") return;
                float px = 0.f, pct = 0.f;
                if (parse_css_length(tok, parent_font_css_px, viewport_w, px, pct)) {
                    has = true; out = px;
                }
            };
            if (d.prop_id == CssPropId::Inset && !toks.empty()) {
                const std::string &t = toks[0];
                const std::string &r = toks.size() >= 2 ? toks[1] : t;
                const std::string &b = toks.size() >= 3 ? toks[2] : t;
                const std::string &l = toks.size() >= 4 ? toks[3] : r;
                parse_side(t, cs.has_top, cs.top_px);
                parse_side(r, cs.has_right, cs.right_px);
                parse_side(b, cs.has_bottom, cs.bottom_px);
                parse_side(l, cs.has_left, cs.left_px);
            } else if (d.prop_id == CssPropId::InsetInline && !toks.empty()) {
                parse_side(toks[0], cs.has_left, cs.left_px);
                parse_side(toks.size() >= 2 ? toks[1] : toks[0], cs.has_right, cs.right_px);
            } else if (d.prop_id == CssPropId::InsetBlock && !toks.empty()) {
                parse_side(toks[0], cs.has_top, cs.top_px);
                parse_side(toks.size() >= 2 ? toks[1] : toks[0], cs.has_bottom, cs.bottom_px);
            }
            break;
        }
        case CssPropId::Cursor:
            cs.cursor_pointer = (low == "pointer");
            break;
        case CssPropId::PointerEvents:
            cs.pointer_events_none = (low == "none");
            break;
        case CssPropId::Float:
            if (low == "right" || low == "inline-end") cs.float_side = FloatSide::Right;
            else if (low == "left" || low == "inline-start") cs.float_side = FloatSide::Left;
            else cs.float_side = FloatSide::None;
            break;
        case CssPropId::Clear:
            cs.clear_float = (low == "both" || low == "left" || low == "right");
            break;
        case CssPropId::Clip:
            if (low.find("rect(") != std::string::npos &&
                (low.find("1px") != std::string::npos || low.find("0") != std::string::npos))
                cs.clip_sr_only = true;
            break;
        case CssPropId::ClipPath:
            if (low.find("inset(50%)") != std::string::npos || low.find("inset(100%)") != std::string::npos)
                cs.clip_sr_only = true;
            break;
        case CssPropId::Transform:
            if (low.find("-100%") != std::string::npos || low.find("-200%") != std::string::npos ||
                low.find("translate(100%") != std::string::npos ||
                low.find("translatex(100%") != std::string::npos ||
                low.find("translate3d(100%") != std::string::npos) {
                cs.offscreen_hidden = true;
            } else if (low == "none" || low == "0 0") {
                cs.offscreen_hidden = false;
                cs.has_translate = false;
                cs.translate_x = 0.f;
                cs.translate_y = 0.f;
            } else {
                auto parse_xy = [&](const std::string &args_str, bool y_only, bool x_only) {
                    auto parts = split_top_commas(args_str);
                    float px = 0.f, pct = 0.f;
                    if (y_only && !parts.empty()) {
                        if (parse_css_length(parts[0], parent_font_css_px, viewport_w, px, pct) && pct == 0.f) {
                            cs.has_translate = true; cs.translate_y = px; cs.offscreen_hidden = false;
                        }
                    } else if (x_only && !parts.empty()) {
                        if (parse_css_length(parts[0], parent_font_css_px, viewport_w, px, pct) && pct == 0.f) {
                            cs.has_translate = true; cs.translate_x = px; cs.offscreen_hidden = false;
                        }
                    } else if (!parts.empty()) {
                        float tx = 0.f, ty = 0.f, pct_x = 0.f, pct_y = 0.f;
                        bool ok_x = parse_css_length(parts[0], parent_font_css_px, viewport_w, tx, pct_x) && pct_x == 0.f;
                        bool ok_y = parts.size() < 2 ||
                                    (parse_css_length(parts[1], parent_font_css_px, viewport_w, ty, pct_y) && pct_y == 0.f);
                        if (ok_x && ok_y) {
                            cs.has_translate = true;
                            cs.translate_x = tx;
                            cs.translate_y = (parts.size() >= 2) ? ty : 0.f;
                            cs.offscreen_hidden = false;
                        }
                    }
                };
                auto extract_fn_args = [&](size_t open_paren) -> std::string {
                    int d = 1;
                    size_t i = open_paren + 1;
                    while (i < low.size() && d > 0) {
                        if (low[i] == '(') ++d;
                        else if (low[i] == ')') --d;
                        if (d > 0) ++i;
                    }
                    return (d == 0) ? low.substr(open_paren + 1, i - (open_paren + 1)) : std::string{};
                };
                size_t t3d = low.find("translate3d(");
                size_t txy = low.find("translate(");
                size_t txp = low.find("translatex(");
                size_t typ = low.find("translatey(");
                if (t3d != std::string::npos) {
                    std::string args = extract_fn_args(t3d + 11);
                    if (!args.empty()) parse_xy(args, false, false);
                } else if (txy != std::string::npos) {
                    std::string args = extract_fn_args(txy + 9);
                    if (!args.empty()) parse_xy(args, false, false);
                } else if (txp != std::string::npos) {
                    std::string args = extract_fn_args(txp + 10);
                    if (!args.empty()) parse_xy(args, false, true);
                } else if (typ != std::string::npos) {
                    std::string args = extract_fn_args(typ + 10);
                    if (!args.empty()) parse_xy(args, true, false);
                }
            }
            break;
        case CssPropId::BoxShadow:
            if (low == "none") {
                cs.has_box_shadow = false;
            } else if (low.find("inset") == std::string::npos) {
                std::vector<float> nums;
                NVGcolor col = nvgRGBA(0, 0, 0, 0);
                bool has_col = false;
                for (const auto &tok : split_ws_tokens(val)) {
                    bool ok = false;
                    NVGcolor c = parse_css_color(tok, ok);
                    if (ok) { col = c; has_col = true; continue; }
                    float px = 0.f, pct = 0.f;
                    if (parse_css_length(tok, em_px, viewport_w, px, pct) && pct == 0.f)
                        nums.push_back(px);
                }
                if (nums.size() >= 3 && nums[2] >= 2.f && has_col && col.a > 0.01f) {
                    cs.has_box_shadow = true;
                    cs.shadow_x = nums[0];
                    cs.shadow_y = nums[1];
                    cs.shadow_blur = nums[2];
                    cs.shadow_color = col;
                } else if (cs.border_b <= 0.f && has_col &&
                           (low.rfind("0 1px ", 0) == 0 || low.rfind("0px 1px ", 0) == 0)) {
                    cs.border_b = 1.f;
                    cs.border_color = col;
                }
            }
            break;
        case CssPropId::Display:
            cs.display_explicit = true;
            if (low == "none") cs.display = Display::None;
            else if (low == "inline") cs.display = Display::Inline;
            else if (low == "inline-block") cs.display = Display::InlineBlock;
            else if (low == "flex") cs.display = Display::Flex;
            else if (low == "inline-flex") cs.display = Display::InlineFlex;
            else if (low == "grid") { cs.display = Display::Flex; if (cs.grid_cols <= 1) cs.flex_direction = FlexDir::Column; }
            else if (low == "inline-grid") { cs.display = Display::InlineFlex; }
            else if (low == "table") cs.display = Display::Table;
            else if (low == "table-row") cs.display = Display::TableRow;
            else if (low == "table-cell") cs.display = Display::TableCell;
            else if (low == "list-item") cs.display = Display::ListItem;
            else if (low == "contents") cs.display = Display::Contents;
            else cs.display = Display::Block;
            break;
        case CssPropId::Visibility:
            cs.visibility_hidden = (low == "hidden" || low == "collapse");
            break;
        case CssPropId::Opacity: {
            char *end = nullptr;
            float op = std::strtof(low.c_str(), &end);
            if (end != low.c_str() && finite_css(op))
                cs.text.opacity = std::clamp(op, 0.0f, 1.0f);
            break;
        }
        case CssPropId::FontSize: {
            if (low == "inherit") {
                cs.text.fontSize = parent_style.text.fontSize;
                break;
            }
            float px = 0, pct = 0;
            if (low == "small") px = 13.f;
            else if (low == "x-small" || low == "xx-small") px = 11.f;
            else if (low == "medium") px = 16.f;
            else if (low == "large") px = 19.f;
            else if (low == "x-large") px = 24.f;
            else if (low == "xx-large") px = 32.f;
            else if (low == "smaller") px = parent_font_css_px * 0.85f;
            else if (low == "larger") px = parent_font_css_px * 1.2f;
            else if (parse_css_length(low, parent_font_css_px, viewport_w, px, pct)) {
                if (pct > 0.f) px = parent_font_css_px * (pct / 100.f);
            }
            if (px > 0.f)
                cs.text.fontSize = std::clamp(px * kCssFontScale, 8.f, 96.f);
            break;
        }
        case CssPropId::FontWeight:
            if (low == "inherit") cs.text.bold = parent_style.text.bold;
            else if (low == "bold" || low == "bolder") cs.text.bold = true;
            else if (low == "normal" || low == "lighter") cs.text.bold = false;
            else {
                int w = std::atoi(low.c_str());
                if (w >= 600) cs.text.bold = true;
                else if (w > 0) cs.text.bold = false;
            }
            break;
        case CssPropId::FontStyle:
            if (low == "inherit") cs.text.italic = parent_style.text.italic;
            else cs.text.italic = (low == "italic" || low == "oblique");
            break;
        case CssPropId::FontFamily:
            cs.text.monospace = (low.find("mono") != std::string::npos ||
                                 low.find("courier") != std::string::npos ||
                                 low.find("consolas") != std::string::npos ||
                                 low.find("menlo") != std::string::npos);
            break;
        case CssPropId::TextDecoration:
            if (low == "inherit") {
                cs.text.underline = parent_style.text.underline;
                cs.text.strike = parent_style.text.strike;
            } else if (low.find("none") != std::string::npos) {
                cs.text.underline = false;
                cs.text.strike = false;
            } else {
                if (low.find("underline") != std::string::npos) cs.text.underline = true;
                if (low.find("line-through") != std::string::npos) cs.text.strike = true;
            }
            break;
        case CssPropId::TextTransform:
            if (low == "inherit") cs.text.allCaps = parent_style.text.allCaps;
            else cs.text.allCaps = (low == "uppercase");
            break;
        case CssPropId::TextAlign:
            if (low == "inherit") {
                cs.text_align = parent_style.text_align;
                cs.has_text_align = parent_style.has_text_align;
            } else {
                cs.has_text_align = true;
                if (low == "center") cs.text_align = nanogui::TextAlignment::Center;
                else if (low == "right" || low == "end") cs.text_align = nanogui::TextAlignment::Right;
                else if (low == "justify") cs.text_align = nanogui::TextAlignment::Justify;
                else cs.text_align = nanogui::TextAlignment::Left;
            }
            break;
        case CssPropId::WhiteSpace:
            if (low == "inherit") cs.text.whiteSpace = parent_style.text.whiteSpace;
            else if (low == "pre") cs.text.whiteSpace = nanogui::WhiteSpace::Pre;
            else if (low == "pre-wrap" || low == "pre-line") cs.text.whiteSpace = nanogui::WhiteSpace::PreWrap;
            else if (low == "nowrap") cs.text.whiteSpace = nanogui::WhiteSpace::Nowrap;
            else cs.text.whiteSpace = nanogui::WhiteSpace::Normal;
            break;
        case CssPropId::LineHeight:
            if (low == "inherit") {
                cs.text.lineHeight = parent_style.text.lineHeight;
            } else if (low == "normal") {
                cs.text.lineHeight = 0.0f;
            } else {
                char *end = nullptr;
                float n = std::strtof(low.c_str(), &end);
                if (end != low.c_str() && finite_css(n) && n > 0.f) {
                    std::string unit = trim(end);
                    if (unit.empty()) cs.text.lineHeight = em_px * n;
                    else {
                        float px = 0, pct = 0;
                        if (parse_css_length(low, em_px, viewport_w, px, pct))
                            cs.text.lineHeight = (pct > 0.f) ? em_px * (pct / 100.f) : px;
                    }
                }
            }
            break;
        case CssPropId::LetterSpacing: {
            float px = 0, pct = 0;
            if (parse_css_length(low, em_px, viewport_w, px, pct))
                cs.text.letterSpacing = px;
            break;
        }
        case CssPropId::Width:
            if (low == "auto" || low == "inherit") { cs.width_px = 0.f; cs.width_pct = 0.f; cs.width_zero = false; }
            else {
                float px = 0, pct = 0;
                if (parse_css_length(low, em_px, viewport_w, px, pct)) {
                    if (pct > 0.f) { cs.width_pct = pct; cs.width_px = 0.f; cs.width_zero = false; }
                    else if (px >= 0.f) { cs.width_px = px; cs.width_pct = 0.f; cs.width_zero = (px == 0.f); }
                }
            }
            break;
        case CssPropId::MinWidth:
            if (low == "auto" || low == "none") { cs.min_width_px = 0.f; }
            else {
                float px = 0, pct = 0;
                if (parse_css_length(low, em_px, viewport_w, px, pct) && px >= 0.f)
                    cs.min_width_px = px;
            }
            break;
        case CssPropId::MaxWidth:
            if (low == "none") { cs.max_width_px = 0.f; }
            else {
                float px = 0, pct = 0;
                if (parse_css_length(low, em_px, viewport_w, px, pct) && px >= 0.f)
                    cs.max_width_px = px;
            }
            break;
        case CssPropId::Height:
            if (low == "auto" || low == "inherit") { cs.height_px = 0.f; cs.height_zero = false; }
            else {
                float px = 0, pct = 0;
                if (parse_css_length(low, em_px, viewport_w, px, pct) && px >= 0.f) {
                    cs.height_px = px;
                    cs.height_zero = (px == 0.f && pct == 0.f);
                }
            }
            break;
        case CssPropId::MinHeight:
            if (low == "auto" || low == "none") { cs.min_height_px = 0.f; }
            else {
                float px = 0, pct = 0;
                if (parse_css_length(low, em_px, viewport_w, px, pct) && px >= 0.f)
                    cs.min_height_px = px;
            }
            break;
        case CssPropId::MaxHeight:
            if (low == "none") { cs.max_height_px = 0.f; }
            else {
                float px = 0, pct = 0;
                if (parse_css_length(low, em_px, viewport_w, px, pct) && px >= 0.f)
                    cs.max_height_px = px;
            }
            break;
        case CssPropId::Padding:
            parse_4_sides(low, em_px, viewport_w, cs.pad_t, cs.pad_r, cs.pad_b, cs.pad_l);
            if (is_author) cs.has_author_pad = true;
            break;
        case CssPropId::PaddingTop:
        case CssPropId::PaddingBlockStart: {
            float px = 0, pct = 0;
            if (parse_css_length(low, em_px, viewport_w, px, pct)) { cs.pad_t = std::max(0.f, px); if (is_author) cs.has_author_pad = true; }
            break;
        }
        case CssPropId::PaddingRight:
        case CssPropId::PaddingInlineEnd: {
            float px = 0, pct = 0;
            if (parse_css_length(low, em_px, viewport_w, px, pct)) { cs.pad_r = std::max(0.f, px); if (is_author) cs.has_author_pad = true; }
            break;
        }
        case CssPropId::PaddingBottom:
        case CssPropId::PaddingBlockEnd: {
            float px = 0, pct = 0;
            if (parse_css_length(low, em_px, viewport_w, px, pct)) { cs.pad_b = std::max(0.f, px); if (is_author) cs.has_author_pad = true; }
            break;
        }
        case CssPropId::PaddingLeft:
        case CssPropId::PaddingInlineStart: {
            float px = 0, pct = 0;
            if (parse_css_length(low, em_px, viewport_w, px, pct)) { cs.pad_l = std::max(0.f, px); if (is_author) cs.has_author_pad = true; }
            break;
        }
        case CssPropId::PaddingInline: {
            float px = 0, pct = 0;
            if (parse_css_length(low, em_px, viewport_w, px, pct)) { cs.pad_l = cs.pad_r = std::max(0.f, px); if (is_author) cs.has_author_pad = true; }
            break;
        }
        case CssPropId::PaddingBlock: {
            float px = 0, pct = 0;
            if (parse_css_length(low, em_px, viewport_w, px, pct)) { cs.pad_t = cs.pad_b = std::max(0.f, px); if (is_author) cs.has_author_pad = true; }
            break;
        }
        case CssPropId::Margin:
            parse_4_sides(low, em_px, viewport_w, cs.mar_t, cs.mar_r, cs.mar_b, cs.mar_l, &cs.margin_auto_x);
            if (is_author) cs.has_author_margin = true;
            break;
        case CssPropId::MarginTop:
        case CssPropId::MarginBlockStart: {
            float px = 0, pct = 0;
            if (parse_css_length(low, em_px, viewport_w, px, pct)) { cs.mar_t = px; if (is_author) cs.has_author_margin = true; }
            break;
        }
        case CssPropId::MarginRight:
        case CssPropId::MarginInlineEnd:
            if (low == "auto") { cs.margin_auto_r = true; if (cs.margin_auto_l) cs.margin_auto_x = true; }
            else { float px = 0, pct = 0; if (parse_css_length(low, em_px, viewport_w, px, pct)) cs.mar_r = px; }
            if (is_author) cs.has_author_margin = true;
            break;
        case CssPropId::MarginBottom:
        case CssPropId::MarginBlockEnd: {
            float px = 0, pct = 0;
            if (parse_css_length(low, em_px, viewport_w, px, pct)) { cs.mar_b = px; if (is_author) cs.has_author_margin = true; }
            break;
        }
        case CssPropId::MarginLeft:
        case CssPropId::MarginInlineStart:
            if (low == "auto") { cs.margin_auto_l = true; if (cs.margin_auto_r) cs.margin_auto_x = true; }
            else { float px = 0, pct = 0; if (parse_css_length(low, em_px, viewport_w, px, pct)) cs.mar_l = px; }
            if (is_author) cs.has_author_margin = true;
            break;
        case CssPropId::MarginInline:
            if (low == "auto") { cs.margin_auto_x = cs.margin_auto_l = cs.margin_auto_r = true; }
            else { float px = 0, pct = 0; if (parse_css_length(low, em_px, viewport_w, px, pct)) cs.mar_l = cs.mar_r = px; }
            if (is_author) cs.has_author_margin = true;
            break;
        case CssPropId::MarginBlock: {
            float px = 0, pct = 0;
            if (parse_css_length(low, em_px, viewport_w, px, pct)) { cs.mar_t = cs.mar_b = px; if (is_author) cs.has_author_margin = true; }
            break;
        }
        case CssPropId::GridTemplateColumns: {
            int cols = (int)split_ws_tokens(low).size();
            if (low.rfind("repeat(", 0) == 0) cols = std::max(cols, std::atoi(low.c_str() + 7));
            cs.grid_cols = cols;
            if (cols > 1 && cs.display == Display::Flex) cs.flex_direction = FlexDir::Row;
            break;
        }
        case CssPropId::Border:
        case CssPropId::BorderTop:
        case CssPropId::BorderRight:
        case CssPropId::BorderBottom:
        case CssPropId::BorderLeft:
            if (low == "none" || low == "0") {
                if (d.prop_id == CssPropId::Border) cs.border_w = cs.border_t = cs.border_r = cs.border_b = cs.border_l = 0.f;
                else if (d.prop_id == CssPropId::BorderTop) cs.border_t = 0.f;
                else if (d.prop_id == CssPropId::BorderRight) cs.border_r = 0.f;
                else if (d.prop_id == CssPropId::BorderBottom) cs.border_b = 0.f;
                else cs.border_l = 0.f;
            } else {
                float bw = 1.0f;
                for (const auto &tok : split_ws_tokens(low)) {
                    bool cok = false;
                    NVGcolor c = parse_css_color(tok, cok);
                    if (cok) { cs.border_color = c; continue; }
                    float px = 0, pct = 0;
                    if (parse_css_length(tok, em_px, viewport_w, px, pct) && px >= 0.f)
                        bw = px;
                }
                if (d.prop_id == CssPropId::Border) cs.border_w = cs.border_t = cs.border_r = cs.border_b = cs.border_l = bw;
                else if (d.prop_id == CssPropId::BorderTop) cs.border_t = bw;
                else if (d.prop_id == CssPropId::BorderRight) cs.border_r = bw;
                else if (d.prop_id == CssPropId::BorderBottom) cs.border_b = bw;
                else cs.border_l = bw;
            }
            break;
        case CssPropId::BorderBottomWidth: { float px = 0, pct = 0; if (parse_css_length(low, em_px, viewport_w, px, pct)) cs.border_b = std::max(0.f, px); break; }
        case CssPropId::BorderTopWidth:    { float px = 0, pct = 0; if (parse_css_length(low, em_px, viewport_w, px, pct)) cs.border_t = std::max(0.f, px); break; }
        case CssPropId::BorderLeftWidth:   { float px = 0, pct = 0; if (parse_css_length(low, em_px, viewport_w, px, pct)) cs.border_l = std::max(0.f, px); break; }
        case CssPropId::BorderRightWidth:  { float px = 0, pct = 0; if (parse_css_length(low, em_px, viewport_w, px, pct)) cs.border_r = std::max(0.f, px); break; }
        case CssPropId::BorderWidth: {
            float px = 0, pct = 0;
            if (parse_css_length(low, em_px, viewport_w, px, pct))
                cs.border_w = cs.border_t = cs.border_r = cs.border_b = cs.border_l = std::max(0.f, px);
            break;
        }
        case CssPropId::BorderColor: {
            if (low == "inherit") {
                cs.border_color = parent_style.border_color;
            } else {
                bool ok = false;
                NVGcolor c = parse_css_color(low, ok);
                if (ok) cs.border_color = c;
            }
            break;
        }
        case CssPropId::BorderRadius: {
            float px = 0, pct = 0;
            if (parse_css_length(low, em_px, viewport_w, px, pct))
                cs.border_radius = std::max(0.f, px);
            break;
        }
        case CssPropId::BoxSizing:
            cs.border_box = (low == "border-box");
            break;
        case CssPropId::Overflow:
            cs.overflow_hidden = (low == "hidden" || low == "clip");
            break;
        case CssPropId::FlexDirection:
            if (low == "column") cs.flex_direction = FlexDir::Column;
            else if (low == "row-reverse") cs.flex_direction = FlexDir::RowReverse;
            else if (low == "column-reverse") cs.flex_direction = FlexDir::ColumnReverse;
            else cs.flex_direction = FlexDir::Row;
            break;
        case CssPropId::FlexFlow:
            for (const auto &tok : split_ws_tokens(low)) {
                if (tok == "column") cs.flex_direction = FlexDir::Column;
                else if (tok == "row") cs.flex_direction = FlexDir::Row;
                else if (tok == "row-reverse") cs.flex_direction = FlexDir::RowReverse;
                else if (tok == "column-reverse") cs.flex_direction = FlexDir::ColumnReverse;
                else if (tok == "wrap" || tok == "wrap-reverse") cs.flex_wrap = true;
                else if (tok == "nowrap") cs.flex_wrap = false;
            }
            break;
        case CssPropId::JustifyContent:
            if (low == "center") cs.justify_content = FlexJustify::Center;
            else if (low == "flex-end" || low == "end") cs.justify_content = FlexJustify::FlexEnd;
            else if (low == "space-between") cs.justify_content = FlexJustify::SpaceBetween;
            else if (low == "space-around" || low == "space-evenly") cs.justify_content = FlexJustify::SpaceAround;
            else cs.justify_content = FlexJustify::FlexStart;
            break;
        case CssPropId::AlignItems:
            if (low == "center") cs.align_items = FlexAlign::Center;
            else if (low == "flex-start" || low == "start") cs.align_items = FlexAlign::FlexStart;
            else if (low == "flex-end" || low == "end") cs.align_items = FlexAlign::FlexEnd;
            else cs.align_items = FlexAlign::Stretch;
            break;
        case CssPropId::Gap: {
            float px = 0, pct = 0;
            if (parse_css_length(low, em_px, viewport_w, px, pct))
                cs.gap = std::max(0.f, px);
            break;
        }
        case CssPropId::FlexGrow:
            cs.flex_grow = std::max(0.f, std::strtof(low.c_str(), nullptr));
            break;
        case CssPropId::FlexBasis:
            cs.flex_basis_zero = (low == "0" || low == "0px" || low == "0%");
            break;
        case CssPropId::Flex: {
            auto toks = split_ws_tokens(low);
            if (!toks.empty()) {
                if (toks[0] == "none" || toks[0] == "initial") {
                    cs.flex_grow = 0.f;
                    cs.flex_basis_zero = false;
                } else if (toks[0] == "auto") {
                    cs.flex_grow = 1.f;
                    cs.flex_basis_zero = false;
                } else {
                    cs.flex_grow = std::max(0.f, std::strtof(toks[0].c_str(), nullptr));
                    if (toks.size() == 1 && cs.flex_grow > 0.f) {
                        // CSS Flexbox: `flex: <positive-number>` sets flex-basis: 0%
                        cs.flex_basis_zero = true;
                    } else if (toks.size() >= 3) {
                        cs.flex_basis_zero = (toks[2] == "0" || toks[2] == "0px" || toks[2] == "0%");
                    } else {
                        cs.flex_basis_zero = false;
                    }
                }
            }
            break;
        }
        case CssPropId::FlexWrap:
            cs.flex_wrap = (low == "wrap" || low == "wrap-reverse");
            break;
        case CssPropId::Order:
            cs.flex_order = std::atoi(low.c_str());
            break;
        case CssPropId::ListStyle:
            cs.list_style_none = (low.find("none") != std::string::npos);
            break;
        case CssPropId::Unknown:
            break;
    }
}

// ---------------------------------------------------------------------------
// Cascade computation
// ---------------------------------------------------------------------------
ComputedStyle compute_style(const DomNode *el, const ComputedStyle &parent_style,
                            const Stylesheet &sheet, float viewport_w,
                            bool dark_mode, const std::string &base_url,
                            bool *out_sibling_shareable) {
    (void)dark_mode;
    if (out_sibling_shareable) *out_sibling_shareable = false;
    ComputedStyle cs;
    // Inherit typographic properties + copy-on-write custom vars scope (zero allocation!)
    cs.text = parent_style.text;
    cs.text.bgColor = nvgRGBA(0, 0, 0, 0);
    cs.text.borderWidth = 0.f;
    cs.text.padX = 0.f;
    cs.text.padY = 0.f;
    cs.text_align = parent_style.text_align;
    cs.list_style_none = parent_style.list_style_none;
    cs.visibility_hidden = parent_style.visibility_hidden;
    cs.has_svg_fill = parent_style.has_svg_fill;
    cs.svg_fill_current_color = parent_style.svg_fill_current_color;
    cs.svg_fill = parent_style.svg_fill;
    cs.vars = parent_style.vars;
    const uint64_t parent_bloom = parent_style.ancestor_bloom_valid ? parent_style.ancestor_class_bloom : ~0ULL;
    cs.ancestor_bloom_valid = parent_style.ancestor_bloom_valid;
    cs.ancestor_class_bloom = parent_style.ancestor_bloom_valid ? parent_style.ancestor_class_bloom : 0ULL;

    if (!el || !el->is_element()) return cs;

    // Fast skip for non-rendered metadata tags
    const std::string &tag = el->tag;
    if (tag == "head" || tag == "script" || tag == "style" || tag == "meta" ||
        tag == "link" || tag == "title" || tag == "noscript" || tag == "template" ||
        tag == "datalist") {
        cs.display = Display::None;
        return cs;
    }

    sheet.build_index();
    thread_local std::vector<const CssRule *> cands;
    thread_local std::vector<const CssRule *> matched;
    cands.clear();
    matched.clear();

    auto push_bucket = [&](const std::unordered_map<std::string, std::vector<const CssRule *>> &m,
                           const std::string &key) {
        auto it = m.find(key);
        if (it != m.end()) cands.insert(cands.end(), it->second.begin(), it->second.end());
    };

    if (!sheet.by_id.empty()) {
        if (const std::string *id = el->find_attr("id"))
            push_bucket(sheet.by_id, to_lower(*id));
    }
    if (!sheet.by_class.empty() || cs.ancestor_bloom_valid) {
        if (const std::string *cl = el->find_attr("class")) {
            const size_t n = cl->size();
            thread_local std::string tok;
            size_t i = 0;
            while (i < n) {
                while (i < n && std::isspace((unsigned char)(*cl)[i])) ++i;
                size_t j = i;
                while (j < n && !std::isspace((unsigned char)(*cl)[j])) ++j;
                if (j > i) {
                    tok.resize(j - i);
                    for (size_t k = 0; k < j - i; ++k) tok[k] = ascii_lower((*cl)[i + k]);
                    if (cs.ancestor_bloom_valid) cs.ancestor_class_bloom |= class_bloom_bits(tok);
                    if (!sheet.by_class.empty()) push_bucket(sheet.by_class, tok);
                }
                i = j;
            }
        }
    }
    push_bucket(sheet.by_tag, tag);
    if (!sheet.by_attr.empty() && !el->attrs.empty()) {
        for (const auto &kv : el->attrs)
            push_bucket(sheet.by_attr, kv.first);
    }
    cands.insert(cands.end(), sheet.universal_rules.begin(), sheet.universal_rules.end());

    bool shareable = false;
    bool is_middle = false;
    if (out_sibling_shareable && el->parent &&
        (el->attrs.empty() || (el->attrs.size() == 1 && el->attrs[0].first == "class"))) {
        is_middle = (el->prev_element_sibling() != nullptr && el->next_element_sibling() != nullptr);
        shareable = is_middle;
    }

    for (const CssRule *r : cands) {
        if ((parent_bloom & r->sel.required_ancestor_bloom) != r->sel.required_ancestor_bloom)
            continue;
        if (shareable && r->has_nth_or_sibling) {
            // Check whether any ancestor constraint in the selector chain fails for
            // el->parent (and therefore provably fails for every child of el->parent).
            bool dead_for_parent = false;
            const auto &ch = r->sel.chain;
            size_t k = 0;
            while (k < ch.size() && (ch[k].combinator == '~' || ch[k].combinator == '+'))
                ++k;
            if (k < ch.size()) {
                if (ch[k].combinator == '>') {
                    if (!el->parent->is_element() || !match_simple(el->parent, ch[k]) ||
                        !match_chain(el->parent, ch, k + 1))
                        dead_for_parent = true;
                } else if (ch[k].combinator == ' ') {
                    if (!match_chain(el, ch, k))
                        dead_for_parent = true;
                }
            }
            if (!dead_for_parent) shareable = false;
        }
        if (match_selector_bloom(el, r->sel, parent_bloom))
            matched.push_back(r);
    }
    if (out_sibling_shareable) *out_sibling_shareable = shareable;
    std::sort(matched.begin(), matched.end(), [](const CssRule *a, const CssRule *b) {
        if (a->origin != b->origin) return a->origin < b->origin;
        if (a->sel.spec != b->sel.spec) return a->sel.spec < b->sel.spec;
        return a->order < b->order;
    });
    matched.erase(std::unique(matched.begin(), matched.end()), matched.end());

    // Inline style declarations
    std::vector<CssDecl> inline_decls;
    if (const std::string *st = el->find_attr("style")) {
        if (!st->empty()) parse_decls(*st, inline_decls);
    }

    float parent_css_px = parent_style.text.fontSize / kCssFontScale;

    // Pass 0: custom properties (--*) — O(1) fast-skip for inherited universal constant
    // rules (e.g. Tailwind's `* { --tw-*: ... }`) and copy-on-write only when a value changes.
    std::shared_ptr<ComputedStyle::VarScope> local_vars;
    uint64_t inherited_const_mask = cs.vars ? cs.vars->const_var_rules_mask : 0ULL;
    uint64_t added_const_bits = 0ULL;
    bool tainted_const_mask = false;

    for (const CssRule *r : matched) {
        if (!r->has_custom_prop) continue;
        if (r->const_var_rule_bit != 0 && !local_vars &&
            (inherited_const_mask & r->const_var_rule_bit) != 0) {
            continue; // all constant --* vars from this universal rule are already active unchanged
        }
        bool any_changed = false;
        for (const auto &d : r->decls) {
            if (!d.is_custom_prop) continue;
            if (!local_vars) {
                const std::string *cur = cs.vars ? cs.vars->find(d.prop) : nullptr;
                if (cur && *cur == d.val) continue;
                local_vars = std::make_shared<ComputedStyle::VarScope>();
                local_vars->parent = cs.vars;
            }
            local_vars->local[d.prop] = d.val;
            any_changed = true;
        }
        if (r->const_var_rule_bit != 0) {
            added_const_bits |= r->const_var_rule_bit;
        } else if (any_changed) {
            tainted_const_mask = true;
        }
    }
    for (const auto &d : inline_decls) {
        if (!d.is_custom_prop) continue;
        if (!local_vars) {
            const std::string *cur = cs.vars ? cs.vars->find(d.prop) : nullptr;
            if (cur && *cur == d.val) continue;
            local_vars = std::make_shared<ComputedStyle::VarScope>();
            local_vars->parent = cs.vars;
        }
        local_vars->local[d.prop] = d.val;
        tainted_const_mask = true;
    }
    if (local_vars) {
        local_vars->const_var_rules_mask = tainted_const_mask ? 0ULL : (inherited_const_mask | added_const_bits);
        cs.vars = std::move(local_vars);
    }

    // Pass 1: HTML presentational attributes (lowest author priority)
    if (!el->attrs.empty()) {
        if (const std::string *bg = el->find_attr("bgcolor")) {
            bool ok = false;
            NVGcolor c = parse_css_color(*bg, ok);
            if (ok) cs.background_color = c;
        }
        if (const std::string *al = el->find_attr("align")) {
            if (ascii_ieq(*al, "center")) { cs.text_align = nanogui::TextAlignment::Center; cs.has_text_align = true; }
            else if (ascii_ieq(*al, "right")) { cs.text_align = nanogui::TextAlignment::Right; cs.has_text_align = true; }
            else if (ascii_ieq(*al, "left")) { cs.text_align = nanogui::TextAlignment::Left; cs.has_text_align = true; }
        }
        if (tag == "font") {
            if (const std::string *c = el->find_attr("color")) {
                bool ok = false;
                NVGcolor col = parse_css_color(*c, ok);
                if (ok) cs.text.fgColor = col;
            }
        }
        if (el->has_attr("hidden"))
            cs.display = Display::None;
    }

    // Pass 2: normal stylesheet rules
    for (const CssRule *r : matched)
        for (const auto &d : r->decls)
            if (!d.important && !d.is_custom_prop)
                apply_decl(d, cs, parent_style, parent_css_px, viewport_w, base_url, r->origin > 0);

    // Pass 3: normal inline style
    for (const auto &d : inline_decls)
        if (!d.important && !d.is_custom_prop)
            apply_decl(d, cs, parent_style, parent_css_px, viewport_w, base_url, true);

    // Pass 4: !important stylesheet rules
    for (const CssRule *r : matched) {
        if (!r->has_important) continue;
        for (const auto &d : r->decls)
            if (d.important && !d.is_custom_prop)
                apply_decl(d, cs, parent_style, parent_css_px, viewport_w, base_url, r->origin > 0);
    }

    // Pass 5: !important inline style
    for (const auto &d : inline_decls)
        if (d.important && !d.is_custom_prop)
            apply_decl(d, cs, parent_style, parent_css_px, viewport_w, base_url, true);

    // Resolve background-color / fill: currentColor after final color is known
    if (cs.bg_current_color)
        cs.background_color = cs.text.fgColor;
    if (cs.svg_fill_current_color)
        cs.svg_fill = cs.text.fgColor;

    // CSS 2.1 §9.7: floated inline elements compute to block-level boxes
    if (cs.float_side != FloatSide::None && cs.display == Display::Inline)
        cs.display = Display::Block;

    // HTML width/height attributes on tables/cells/images if CSS didn't override
    if (cs.width_px <= 0.f && cs.width_pct <= 0.f && !el->attrs.empty()) {
        if (const std::string *w = el->find_attr("width")) {
            float px = 0, pct = 0;
            if (parse_css_length(*w, parent_css_px, viewport_w, px, pct)) {
                cs.width_px = px;
                cs.width_pct = pct;
            }
        }
    }

    return cs;
}

// ---------------------------------------------------------------------------
// DOM querySelector / querySelectorAll
// ---------------------------------------------------------------------------
static std::vector<Selector> parse_selector_list(const std::string &list) {
    std::vector<Selector> out;
    size_t p = 0;
    while (p < list.size()) {
        size_t c = list.find(',', p);
        std::string one = list.substr(p, c == std::string::npos ? std::string::npos : c - p);
        p = (c == std::string::npos) ? list.size() : c + 1;
        Selector s;
        if (parse_selector(one, s))
            out.push_back(std::move(s));
    }
    return out;
}

static void query_walk(DomNode *node, const std::vector<Selector> &sels,
                       std::vector<DomNode *> &out, bool first_only) {
    for (auto &c : node->children) {
        if (c->is_element()) {
            for (const auto &s : sels) {
                if (match_selector(c.get(), s)) {
                    out.push_back(c.get());
                    if (first_only) return;
                    break;
                }
            }
        }
        query_walk(c.get(), sels, out, first_only);
        if (first_only && !out.empty()) return;
    }
}

DomNode *css_query_selector(DomNode *root, const std::string &selector_list) {
    if (!root) return nullptr;
    auto sels = parse_selector_list(selector_list);
    if (sels.empty()) return nullptr;
    std::vector<DomNode *> out;
    query_walk(root, sels, out, true);
    return out.empty() ? nullptr : out[0];
}

std::vector<DomNode *> css_query_selector_all(DomNode *root, const std::string &selector_list) {
    std::vector<DomNode *> out;
    if (!root) return out;
    auto sels = parse_selector_list(selector_list);
    if (sels.empty()) return out;
    query_walk(root, sels, out, false);
    return out;
}

} // namespace ft
