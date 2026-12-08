/*
 * pagemade/plugin/svg_import.cpp — the SVG decoder.
 *
 * Linked into pagemade, not loaded from disk. It draws solid and gradient
 * fills and strokes, positioned text (baked to outlines later) and
 * pictures embedded as data URIs. A gradient keeps its stops and its
 * geometry in the graphic's box, and an href lends it the stops and
 * attributes it leaves out. clip-path naming a <clipPath> becomes a clip on
 * the shapes, text and pictures it covers; a clip this slice cannot read
 * (a basic shape, <use> or text in the clip) is left out and the content
 * is drawn whole. Each of those is named once on the scene so Place can
 * say what it left out. Path arcs become cubics. Coordinates are baked
 * into the graphic's point box (96 CSS px = 72 pt), y down.
 *
 * A picture goes through the walk as a stand-in rectangle, so the clips
 * around it apply as they do to shapes, and is taken out of the shapes at
 * the end. A picture that is not a data URI is named and left out.
 */
#include "plugin/xml.h"
#include "plugin/svg_place.h"
#include "image.h"
#include "plugin/plugin.h"
#include "vector.h"

#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstdlib>
#include <map>
#include <string>
#include <unordered_map>

namespace pagemade {

namespace {

constexpr float kPi = 3.14159265358979f;
constexpr float kKappa = 0.5522847498f;
constexpr float kPxToPt = 72.f / 96.f;

struct Grad {
    bool radial = false;
    std::vector<GradientStop> stops;
    std::string href;                    // lends stops and attributes this one leaves out
    /* x1 ... fy, gradientUnits, gradientTransform, spreadMethod, as written. */
    std::map<std::string, std::string> attrs;
};

const char *kGradAttrs[] = {"x1", "y1", "x2", "y2", "cx", "cy", "r", "fx", "fy",
                            "gradientUnits", "gradientTransform", "spreadMethod"};

/* <clipPath> elements by id. They point into the parsed tree. */
using ClipDefs = std::map<std::string, const XmlNode *>;

struct Decl {
    std::string prop, value;
    int spec = 0, order = 0;
};

struct Rule {
    std::string element;
    std::vector<std::string> classes;
    int spec = 0, order = 0;
    std::vector<std::pair<std::string, std::string>> props;
};

struct Viewport {
    float vb_x = 0, vb_y = 0, vb_w = 1, vb_h = 1;
    float vp_w_px = 1, vp_h_px = 1;
    float box_w = 1, box_h = 1;
    Transform map;
};

/* What a CSS px is in points at the root: 3/4 by the CSS rule, or 1 for a
 * paste from a drawing program, which writes points without a unit. */

struct Style {
    VectorPaint fill;
    float fill_opacity = 1.f;
    FillRule rule = FillRule::NonZero;
    VectorPaint stroke;
    float stroke_opacity = 1.f;
    float stroke_width = 1.f;
    LineCap cap = LineCap::Butt;
    LineJoin join = LineJoin::Miter;
    float miter = 4.f;
    std::vector<float> dash;
    float dash_offset = 0;
    float opacity = 1.f;
    bool display = true;
    bool visible = true;
    Color current{0, 0, 0, 1};
    float font_px = 16.f;
    /* Text, kept for a paste (not drawn) */
    std::string font_family;
    int font_weight = 400;
    bool italic = false, small_caps = false, underline = false, strike = false;
    float letter_spacing = 0.f;          // user units
    std::string transform;
    std::string clip;
    FillRule clip_rule = FillRule::NonZero;
    /* The gradients fill and stroke name, when they name one. */
    const Grad *fill_grad = nullptr, *stroke_grad = nullptr;
    Style() {
        fill.kind = PaintKind::Solid;
        fill.color = {0, 0, 0, 1};
    }
};

void note_skip(VectorScene &scene, const char *token) {
    for (const std::string &s : scene.skipped)
        if (s == token)
            return;
    scene.skipped.emplace_back(token);
}

std::string trim(std::string s) {
    size_t a = 0;
    while (a < s.size() && std::isspace((unsigned char) s[a]))
        ++a;
    size_t b = s.size();
    while (b > a && std::isspace((unsigned char) s[b - 1]))
        --b;
    return s.substr(a, b - a);
}

std::string lower(std::string s) {
    for (char &c : s)
        c = (char) std::tolower((unsigned char) c);
    return s;
}

bool parse_number(const std::string &s, size_t &i, float &out) {
    while (i < s.size() && (std::isspace((unsigned char) s[i]) || s[i] == ','))
        ++i;
    if (i >= s.size())
        return false;
    const char *b = s.c_str() + i;
    char *e = nullptr;
    out = std::strtof(b, &e);
    if (e == b)
        return false;
    i = (size_t) (e - s.c_str());
    return true;
}

enum class Unit { None, Px, Pt, Pc, In, Mm, Cm, Em, Percent };

struct Len {
    float n = 0;
    Unit unit = Unit::None;
    bool ok = false;
};

Len parse_len(const std::string &raw) {
    Len L;
    const std::string s = trim(raw);
    if (s.empty())
        return L;
    size_t i = 0;
    if (!parse_number(s, i, L.n))
        return L;
    const std::string u = lower(trim(s.substr(i)));
    if (u.empty())
        L.unit = Unit::None;
    else if (u == "px")
        L.unit = Unit::Px;
    else if (u == "pt")
        L.unit = Unit::Pt;
    else if (u == "pc")
        L.unit = Unit::Pc;
    else if (u == "in")
        L.unit = Unit::In;
    else if (u == "mm")
        L.unit = Unit::Mm;
    else if (u == "cm")
        L.unit = Unit::Cm;
    else if (u == "em")
        L.unit = Unit::Em;
    else if (u == "%")
        L.unit = Unit::Percent;
    else
        return L;
    L.ok = true;
    return L;
}

/* A CSS length as pixels. A bare number is a pixel, which is what the
 * root width and height are (the viewport), not a user coordinate. */
bool length_px(const std::string &raw, float font_px, float &px, bool &percent, float &pct) {
    const Len L = parse_len(raw);
    if (!L.ok)
        return false;
    percent = L.unit == Unit::Percent;
    pct = L.n;
    switch (L.unit) {
    case Unit::None:
    case Unit::Px: px = L.n; break;
    case Unit::Pt: px = L.n * 96.f / 72.f; break;
    case Unit::Pc: px = L.n * 16.f; break;
    case Unit::In: px = L.n * 96.f; break;
    case Unit::Mm: px = L.n * 96.f / 25.4f; break;
    case Unit::Cm: px = L.n * 96.f / 2.54f; break;
    case Unit::Em: px = L.n * font_px; break;
    case Unit::Percent: px = 0; break;
    }
    return true;
}

/* A length inside a viewport, in that viewport's user units. A bare
 * number is already a user unit; px and the absolute units are converted
 * through the viewport (1px == one user unit when the view box matches
 * the width in px). */
float length_user(const std::string &raw, float fallback, bool horiz, const Viewport &vp,
                  float font_px) {
    if (trim(raw).empty())
        return fallback;
    const Len L = parse_len(raw);
    if (!L.ok)
        return fallback;
    if (L.unit == Unit::None)
        return L.n;
    float px = 0, pct = 0;
    bool percent = false;
    if (!length_px(raw, font_px, px, percent, pct))
        return fallback;
    const float vp_px = horiz ? vp.vp_w_px : vp.vp_h_px;
    const float vb = horiz ? vp.vb_w : vp.vb_h;
    if (percent)
        px = pct / 100.f * vp_px;
    const float user_per_px = vp_px != 0.f ? vb / vp_px : 1.f;
    return px * user_per_px;
}

int hex_nibble(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

bool parse_color(const std::string &raw, const Color &current, Color &out, bool &none) {
    const std::string s = lower(trim(raw));
    none = false;
    if (s.empty())
        return false;
    if (s == "none") {
        none = true;
        return true;
    }
    if (s == "transparent") {
        out = {0, 0, 0, 0};
        return true;
    }
    if (s == "currentcolor") {
        out = current;
        return true;
    }
    auto named = [&](const char *n, float r, float g, float b) {
        if (s != n)
            return false;
        out = {r, g, b, 1};
        return true;
    };
    if (named("black", 0, 0, 0) || named("white", 1, 1, 1) || named("red", 1, 0, 0) ||
        named("green", 0, 0.5f, 0) || named("lime", 0, 1, 0) || named("blue", 0, 0, 1) ||
        named("yellow", 1, 1, 0) || named("cyan", 0, 1, 1) || named("aqua", 0, 1, 1) ||
        named("magenta", 1, 0, 1) || named("fuchsia", 1, 0, 1) || named("gray", 0.5f, 0.5f, 0.5f) ||
        named("grey", 0.5f, 0.5f, 0.5f) || named("orange", 1, 0.647f, 0) ||
        named("purple", 0.5f, 0, 0.5f) || named("navy", 0, 0, 0.5f) || named("teal", 0, 0.5f, 0.5f) ||
        named("silver", 0.75f, 0.75f, 0.75f) || named("maroon", 0.5f, 0, 0) ||
        named("olive", 0.5f, 0.5f, 0))
        return true;
    if (!s.empty() && s[0] == '#') {
        const std::string h = s.substr(1);
        int r = 0, g = 0, b = 0, a = 255;
        if (h.size() == 3 || h.size() == 4) {
            int v[4];
            for (size_t i = 0; i < h.size(); ++i) {
                v[i] = hex_nibble(h[i]);
                if (v[i] < 0)
                    return false;
                v[i] = v[i] * 16 + v[i];
            }
            r = v[0];
            g = v[1];
            b = v[2];
            if (h.size() == 4)
                a = v[3];
        } else if (h.size() == 6 || h.size() == 8) {
            int v[4] = {0, 0, 0, 255};
            for (size_t i = 0; i < h.size() / 2; ++i) {
                const int hi = hex_nibble(h[i * 2]), lo = hex_nibble(h[i * 2 + 1]);
                if (hi < 0 || lo < 0)
                    return false;
                v[i] = hi * 16 + lo;
            }
            r = v[0];
            g = v[1];
            b = v[2];
            a = v[3];
        } else
            return false;
        out = {r / 255.f, g / 255.f, b / 255.f, a / 255.f};
        return true;
    }
    if (s.compare(0, 3, "rgb") == 0) {
        const size_t p = s.find('(');
        if (p == std::string::npos)
            return false;
        float n[4] = {0, 0, 0, 1};
        size_t i = p + 1;
        int got = 0;
        while (got < 4 && i < s.size()) {
            while (i < s.size() && (std::isspace((unsigned char) s[i]) || s[i] == ','))
                ++i;
            if (i >= s.size() || s[i] == ')')
                break;
            char *e = nullptr;
            n[got] = std::strtof(s.c_str() + i, &e);
            if (e == s.c_str() + i)
                return false;
            i = (size_t) (e - s.c_str());
            if (i < s.size() && s[i] == '%') {
                n[got] /= 100.f;
                ++i;
            } else if (got < 3)
                n[got] /= 255.f;
            ++got;
        }
        if (got < 3)
            return false;
        out = {n[0], n[1], n[2], n[3]};
        return true;
    }
    return false;
}

bool parse_url_id(const std::string &raw, std::string &id) {
    const std::string s = trim(raw);
    const size_t u = lower(s).find("url(");
    if (u == std::string::npos)
        return false;
    size_t i = u + 4;
    while (i < s.size() && std::isspace((unsigned char) s[i]))
        ++i;
    if (i < s.size() && (s[i] == '\'' || s[i] == '"'))
        ++i;
    if (i < s.size() && s[i] == '#')
        ++i;
    const size_t b = i;
    while (i < s.size() && s[i] != ')' && s[i] != '\'' && s[i] != '"' &&
           !std::isspace((unsigned char) s[i]))
        ++i;
    id = s.substr(b, i - b);
    return !id.empty();
}

Transform viewbox_map(float minx, float miny, float vw, float vh, float bw, float bh,
                      const std::string &par) {
    if (!(vw > 0.f) || !(vh > 0.f) || !(bw > 0.f) || !(bh > 0.f))
        return {};
    const std::string p = lower(par);
    const float sx = bw / vw, sy = bh / vh;
    if (p.find("none") != std::string::npos)
        return Transform::translate(-minx * sx, -miny * sy) * Transform::scale(sx, sy);
    const bool slice = p.find("slice") != std::string::npos;
    const float s = slice ? std::max(sx, sy) : std::min(sx, sy);
    float ax = 0.5f, ay = 0.5f;
    if (p.find("xmin") != std::string::npos)
        ax = 0;
    else if (p.find("xmax") != std::string::npos)
        ax = 1;
    if (p.find("ymin") != std::string::npos)
        ay = 0;
    else if (p.find("ymax") != std::string::npos)
        ay = 1;
    const float tx = (bw - vw * s) * ax - minx * s;
    const float ty = (bh - vh * s) * ay - miny * s;
    return Transform::translate(tx, ty) * Transform::scale(s, s);
}

bool parse_viewbox(const std::string &s, float &x, float &y, float &w, float &h) {
    size_t i = 0;
    return parse_number(s, i, x) && parse_number(s, i, y) && parse_number(s, i, w) &&
           parse_number(s, i, h) && w > 0.f && h > 0.f;
}

Viewport make_viewport(const XmlNode &svg, const Viewport *parent, float px_to_pt = kPxToPt) {
    Viewport vp;
    const float font_px = 16.f;
    float w_px = 0, h_px = 0, w_pct = 0, h_pct = 0;
    bool w_is_pct = false, h_is_pct = false;
    const bool has_w = length_px(xml_attr_value(svg, "width"), font_px, w_px, w_is_pct, w_pct);
    const bool has_h = length_px(xml_attr_value(svg, "height"), font_px, h_px, h_is_pct, h_pct);
    if (w_is_pct)
        w_px = parent ? w_pct / 100.f * parent->vp_w_px : 300.f * w_pct / 100.f;
    if (h_is_pct)
        h_px = parent ? h_pct / 100.f * parent->vp_h_px : 150.f * h_pct / 100.f;
    float vx = 0, vy = 0, vw = 0, vh = 0;
    const bool has_vb = parse_viewbox(xml_attr_value(svg, "viewBox"), vx, vy, vw, vh);
    if (!has_w && !has_h) {
        w_px = has_vb ? vw : 300.f;
        h_px = has_vb ? vh : 150.f;
    } else if (has_w && !has_h)
        h_px = has_vb && vw > 0.f ? w_px * vh / vw : w_px;
    else if (!has_w && has_h)
        w_px = has_vb && vh > 0.f ? h_px * vw / vh : h_px;
    if (!has_vb) {
        vx = 0;
        vy = 0;
        vw = w_px > 0.f ? w_px : 1.f;
        vh = h_px > 0.f ? h_px : 1.f;
    }
    vp.vb_x = vx;
    vp.vb_y = vy;
    vp.vb_w = vw;
    vp.vb_h = vh;
    vp.vp_w_px = w_px > 0.f ? w_px : 1.f;
    vp.vp_h_px = h_px > 0.f ? h_px : 1.f;
    vp.box_w = vp.vp_w_px * px_to_pt;
    vp.box_h = vp.vp_h_px * px_to_pt;
    vp.map = viewbox_map(vx, vy, vw, vh, vp.box_w, vp.box_h, xml_attr_value(svg, "preserveAspectRatio"));
    return vp;
}

Transform parse_transform(const std::string &s) {
    Transform m;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (std::isspace((unsigned char) s[i]) || s[i] == ','))
            ++i;
        if (i >= s.size())
            break;
        const size_t b = i;
        while (i < s.size() && std::isalpha((unsigned char) s[i]))
            ++i;
        const std::string name = s.substr(b, i - b);
        while (i < s.size() && std::isspace((unsigned char) s[i]))
            ++i;
        if (i >= s.size() || s[i] != '(')
            break;
        ++i;
        float a[6] = {};
        int n = 0;
        while (n < 6 && parse_number(s, i, a[n]))
            ++n;
        while (i < s.size() && s[i] != ')')
            ++i;
        if (i < s.size() && s[i] == ')')
            ++i;
        Transform t;
        if (name == "matrix" && n >= 6)
            t = {a[0], a[1], a[2], a[3], a[4], a[5]};
        else if (name == "translate" && n >= 1)
            t = Transform::translate(a[0], n >= 2 ? a[1] : 0.f);
        else if (name == "scale" && n >= 1)
            t = Transform::scale(a[0], n >= 2 ? a[1] : a[0]);
        else if (name == "rotate" && n >= 1) {
            const float rad = a[0] * kPi / 180.f;
            t = Transform::rotate(rad);
            if (n >= 3)
                t = Transform::translate(a[1], a[2]) * t * Transform::translate(-a[1], -a[2]);
        } else if (name == "skewX" && n >= 1)
            t = {1, 0, std::tan(a[0] * kPi / 180.f), 1, 0, 0};
        else if (name == "skewY" && n >= 1)
            t = {1, std::tan(a[0] * kPi / 180.f), 0, 1, 0, 0};
        else
            continue;
        /* Left to right: the rightmost function hits the point first. */
        m = m * t;
    }
    return m;
}

PathCmd cmd_move(float x, float y) { return {PathCmd::Move, 0, 0, 0, 0, x, y}; }
PathCmd cmd_line(float x, float y) { return {PathCmd::Line, 0, 0, 0, 0, x, y}; }
PathCmd cmd_cubic(float c1x, float c1y, float c2x, float c2y, float x, float y) {
    return {PathCmd::Cubic, c1x, c1y, c2x, c2y, x, y};
}
PathCmd cmd_close() { return {PathCmd::Close, 0, 0, 0, 0, 0, 0}; }

void arc_to_cubics(Path &path, float x0, float y0, float rx, float ry, float phi_deg, bool large,
                   bool sweep, float x, float y) {
    if (!(std::fabs(rx) > 1e-6f) || !(std::fabs(ry) > 1e-6f)) {
        path.push_back(cmd_line(x, y));
        return;
    }
    if (std::hypot(x - x0, y - y0) < 1e-6f)
        return;
    const float phi = phi_deg * kPi / 180.f;
    const float cosp = std::cos(phi), sinp = std::sin(phi);
    const float dx = (x0 - x) * 0.5f, dy = (y0 - y) * 0.5f;
    const float x1 = cosp * dx + sinp * dy;
    const float y1 = -sinp * dx + cosp * dy;
    rx = std::fabs(rx);
    ry = std::fabs(ry);
    const float lam = (x1 * x1) / (rx * rx) + (y1 * y1) / (ry * ry);
    if (lam > 1.f) {
        const float s = std::sqrt(lam);
        rx *= s;
        ry *= s;
    }
    const float rx2 = rx * rx, ry2 = ry * ry, x12 = x1 * x1, y12 = y1 * y1;
    float num = rx2 * ry2 - rx2 * y12 - ry2 * x12;
    float den = rx2 * y12 + ry2 * x12;
    float coef = den > 0.f ? std::sqrt(std::max(0.f, num / den)) : 0.f;
    if (large == sweep)
        coef = -coef;
    const float cx1 = coef * rx * y1 / ry;
    const float cy1 = coef * -ry * x1 / rx;
    const float cx = cosp * cx1 - sinp * cy1 + (x0 + x) * 0.5f;
    const float cy = sinp * cx1 + cosp * cy1 + (y0 + y) * 0.5f;
    auto ang = [](float ux, float uy, float vx, float vy) {
        const float dot = ux * vx + uy * vy;
        const float len = std::hypot(ux, uy) * std::hypot(vx, vy);
        float a = len > 0.f ? std::acos(std::clamp(dot / len, -1.f, 1.f)) : 0.f;
        if (ux * vy - uy * vx < 0.f)
            a = -a;
        return a;
    };
    const float theta1 = ang(1, 0, (x1 - cx1) / rx, (y1 - cy1) / ry);
    float dtheta = ang((x1 - cx1) / rx, (y1 - cy1) / ry, (-x1 - cx1) / rx, (-y1 - cy1) / ry);
    if (!sweep && dtheta > 0.f)
        dtheta -= 2.f * kPi;
    else if (sweep && dtheta < 0.f)
        dtheta += 2.f * kPi;
    const int nseg = std::max(1, (int) std::ceil(std::fabs(dtheta) / (kPi * 0.5f + 1e-4f)));
    const float delta = dtheta / (float) nseg;
    const float k = (4.f / 3.f) * std::tan(delta * 0.25f);
    auto at = [&](float th) {
        const float lx = rx * std::cos(th), ly = ry * std::sin(th);
        return Point{cosp * lx - sinp * ly + cx, sinp * lx + cosp * ly + cy};
    };
    auto deriv = [&](float th) {
        const float lx = -rx * std::sin(th), ly = ry * std::cos(th);
        return Point{cosp * lx - sinp * ly, sinp * lx + cosp * ly};
    };
    for (int i = 0; i < nseg; ++i) {
        const float t1 = theta1 + delta * (float) i;
        const float t2 = t1 + delta;
        const Point p1 = at(t1), p2 = at(t2), d1 = deriv(t1), d2 = deriv(t2);
        path.push_back(cmd_cubic(p1.x + k * d1.x, p1.y + k * d1.y, p2.x - k * d2.x, p2.y - k * d2.y,
                                 p2.x, p2.y));
    }
}

Path parse_path_d(const std::string &d) {
    Path path;
    size_t i = 0;
    float cx = 0, cy = 0, sx = 0, sy = 0, lx = 0, ly = 0;
    char prev = 0;
    bool have_ctrl = false;
    auto reflect = [&](float &ox, float &oy) {
        if (!have_ctrl) {
            ox = cx;
            oy = cy;
            return;
        }
        ox = 2.f * cx - lx;
        oy = 2.f * cy - ly;
    };
    while (i < d.size()) {
        while (i < d.size() && (std::isspace((unsigned char) d[i]) || d[i] == ','))
            ++i;
        if (i >= d.size())
            break;
        char op = d[i];
        if (std::isalpha((unsigned char) op))
            ++i;
        else if (prev)
            op = prev;
        else
            break;
        const bool rel = std::islower((unsigned char) op);
        const char cmd = (char) std::toupper((unsigned char) op);
        auto num = [&](float &o) { return parse_number(d, i, o); };
        if (cmd == 'M') {
            float x, y;
            if (!num(x) || !num(y))
                break;
            if (rel) {
                x += cx;
                y += cy;
            }
            path.push_back(cmd_move(x, y));
            cx = sx = x;
            cy = sy = y;
            have_ctrl = false;
            prev = rel ? 'l' : 'L';
            while (parse_number(d, i, x) && parse_number(d, i, y)) {
                if (rel) {
                    x += cx;
                    y += cy;
                }
                path.push_back(cmd_line(x, y));
                cx = x;
                cy = y;
                have_ctrl = false;
            }
            continue;
        }
        if (cmd == 'Z') {
            path.push_back(cmd_close());
            cx = sx;
            cy = sy;
            have_ctrl = false;
            prev = 0;
            continue;
        }
        if (cmd == 'L') {
            float x, y;
            while (num(x) && num(y)) {
                if (rel) {
                    x += cx;
                    y += cy;
                }
                path.push_back(cmd_line(x, y));
                cx = x;
                cy = y;
                have_ctrl = false;
            }
            prev = op;
            continue;
        }
        if (cmd == 'H') {
            float x;
            while (num(x)) {
                if (rel)
                    x += cx;
                path.push_back(cmd_line(x, cy));
                cx = x;
                have_ctrl = false;
            }
            prev = op;
            continue;
        }
        if (cmd == 'V') {
            float y;
            while (num(y)) {
                if (rel)
                    y += cy;
                path.push_back(cmd_line(cx, y));
                cy = y;
                have_ctrl = false;
            }
            prev = op;
            continue;
        }
        if (cmd == 'C') {
            float c1x, c1y, c2x, c2y, x, y;
            while (num(c1x) && num(c1y) && num(c2x) && num(c2y) && num(x) && num(y)) {
                if (rel) {
                    c1x += cx;
                    c1y += cy;
                    c2x += cx;
                    c2y += cy;
                    x += cx;
                    y += cy;
                }
                path.push_back(cmd_cubic(c1x, c1y, c2x, c2y, x, y));
                lx = c2x;
                ly = c2y;
                cx = x;
                cy = y;
                have_ctrl = true;
            }
            prev = op;
            continue;
        }
        if (cmd == 'S') {
            float c2x, c2y, x, y;
            while (num(c2x) && num(c2y) && num(x) && num(y)) {
                float c1x, c1y;
                reflect(c1x, c1y);
                if (rel) {
                    c2x += cx;
                    c2y += cy;
                    x += cx;
                    y += cy;
                }
                path.push_back(cmd_cubic(c1x, c1y, c2x, c2y, x, y));
                lx = c2x;
                ly = c2y;
                cx = x;
                cy = y;
                have_ctrl = true;
            }
            prev = op;
            continue;
        }
        if (cmd == 'Q') {
            float c1x, c1y, x, y;
            while (num(c1x) && num(c1y) && num(x) && num(y)) {
                if (rel) {
                    c1x += cx;
                    c1y += cy;
                    x += cx;
                    y += cy;
                }
                /* One quadratic as a cubic, so every backend sees cubics. */
                path.push_back(cmd_cubic(cx + 2.f / 3.f * (c1x - cx), cy + 2.f / 3.f * (c1y - cy),
                                         x + 2.f / 3.f * (c1x - x), y + 2.f / 3.f * (c1y - y), x, y));
                lx = c1x;
                ly = c1y;
                cx = x;
                cy = y;
                have_ctrl = true;
            }
            prev = op;
            continue;
        }
        if (cmd == 'T') {
            float x, y;
            while (num(x) && num(y)) {
                float c1x, c1y;
                reflect(c1x, c1y);
                if (rel) {
                    x += cx;
                    y += cy;
                }
                path.push_back(cmd_cubic(cx + 2.f / 3.f * (c1x - cx), cy + 2.f / 3.f * (c1y - cy),
                                         x + 2.f / 3.f * (c1x - x), y + 2.f / 3.f * (c1y - y), x, y));
                lx = c1x;
                ly = c1y;
                cx = x;
                cy = y;
                have_ctrl = true;
            }
            prev = op;
            continue;
        }
        if (cmd == 'A') {
            float rx, ry, phi, x, y;
            float large, sweep;
            while (num(rx) && num(ry) && num(phi) && num(large) && num(sweep) && num(x) && num(y)) {
                if (rel) {
                    x += cx;
                    y += cy;
                }
                arc_to_cubics(path, cx, cy, rx, ry, phi, large != 0.f, sweep != 0.f, x, y);
                cx = x;
                cy = y;
                have_ctrl = false;
            }
            prev = op;
            continue;
        }
        break;
    }
    return path;
}

Path round_rect(float x, float y, float w, float h, float rx, float ry) {
    rx = std::max(0.f, std::min(rx, std::fabs(w) * 0.5f));
    ry = std::max(0.f, std::min(ry, std::fabs(h) * 0.5f));
    if (rx <= 0.f && ry <= 0.f)
        return rect_path(x, y, w, h);
    if (std::fabs(rx - ry) < 1e-3f)
        return rect_path(x, y, w, h, rx);
    const float kx = rx * kKappa, ky = ry * kKappa;
    const float x1 = x + w, y1 = y + h;
    return {cmd_move(x + rx, y),
            cmd_line(x1 - rx, y),
            cmd_cubic(x1 - rx + kx, y, x1, y + ry - ky, x1, y + ry),
            cmd_line(x1, y1 - ry),
            cmd_cubic(x1, y1 - ry + ky, x1 - rx + kx, y1, x1 - rx, y1),
            cmd_line(x + rx, y1),
            cmd_cubic(x + rx - kx, y1, x, y1 - ry + ky, x, y1 - ry),
            cmd_line(x, y + ry),
            cmd_cubic(x, y + ry - ky, x + rx - kx, y, x + rx, y),
            cmd_close()};
}

Path parse_points(const std::string &s, bool close_it) {
    Path path;
    size_t i = 0;
    float x, y;
    bool first = true;
    while (parse_number(s, i, x) && parse_number(s, i, y)) {
        path.push_back(first ? cmd_move(x, y) : cmd_line(x, y));
        first = false;
    }
    if (close_it && !path.empty())
        path.push_back(cmd_close());
    return path;
}

void strip_css_comments(std::string &s) {
    for (;;) {
        const size_t a = s.find("/*");
        if (a == std::string::npos)
            return;
        const size_t b = s.find("*/", a + 2);
        if (b == std::string::npos) {
            s.erase(a);
            return;
        }
        s.erase(a, b + 2 - a);
    }
}

std::vector<std::pair<std::string, std::string>> parse_decls(const std::string &body) {
    std::vector<std::pair<std::string, std::string>> out;
    size_t i = 0;
    while (i < body.size()) {
        const size_t semi = body.find(';', i);
        std::string one = body.substr(i, semi == std::string::npos ? std::string::npos : semi - i);
        i = semi == std::string::npos ? body.size() : semi + 1;
        const size_t colon = one.find(':');
        if (colon == std::string::npos)
            continue;
        std::string prop = lower(trim(one.substr(0, colon)));
        std::string value = trim(one.substr(colon + 1));
        const size_t bang = value.find("!important");
        if (bang != std::string::npos)
            value = trim(value.substr(0, bang));
        if (!prop.empty() && !value.empty())
            out.emplace_back(prop, value);
    }
    return out;
}

bool simple_selector(const std::string &raw, Rule &rule) {
    const std::string s = trim(raw);
    if (s.empty())
        return false;
    for (char c : s)
        if (c == ' ' || c == '>' || c == '+' || c == '~' || c == '[' || c == ':' || c == '#' || c == '*')
            return false;
    rule.element.clear();
    rule.classes.clear();
    rule.spec = 0;
    size_t i = 0;
    if (s[0] != '.') {
        const size_t dot = s.find('.');
        rule.element = s.substr(0, dot);
        rule.spec += 1;
        if (dot == std::string::npos)
            return !rule.element.empty();
        i = dot;
    }
    while (i < s.size()) {
        if (s[i] != '.')
            return false;
        ++i;
        const size_t next = s.find('.', i);
        const std::string cls = s.substr(i, next == std::string::npos ? std::string::npos : next - i);
        if (cls.empty())
            return false;
        rule.classes.push_back(cls);
        rule.spec += 10;
        if (next == std::string::npos)
            break;
        i = next;
    }
    return true;
}

void parse_stylesheet(const std::string &css, std::vector<Rule> &rules) {
    std::string s = css;
    strip_css_comments(s);
    size_t i = 0;
    int order = 1;
    while (i < s.size()) {
        while (i < s.size() && std::isspace((unsigned char) s[i]))
            ++i;
        if (i >= s.size())
            break;
        if (s[i] == '@') {
            /* One level of braces: the inner rules of an at-rule are skipped. */
            const size_t open = s.find('{', i);
            if (open == std::string::npos)
                break;
            int depth = 1;
            size_t j = open + 1;
            for (; j < s.size() && depth; ++j) {
                if (s[j] == '{')
                    ++depth;
                else if (s[j] == '}')
                    --depth;
            }
            i = j;
            continue;
        }
        const size_t open = s.find('{', i);
        if (open == std::string::npos)
            break;
        const std::string sels = s.substr(i, open - i);
        const size_t close = s.find('}', open + 1);
        if (close == std::string::npos)
            break;
        const auto props = parse_decls(s.substr(open + 1, close - open - 1));
        size_t k = 0;
        while (k < sels.size()) {
            const size_t comma = sels.find(',', k);
            const std::string one = sels.substr(k, comma == std::string::npos ? std::string::npos : comma - k);
            k = comma == std::string::npos ? sels.size() : comma + 1;
            Rule rule;
            if (!simple_selector(one, rule))
                continue;
            rule.order = order;
            rule.props = props;
            rules.push_back(std::move(rule));
        }
        ++order;
        i = close + 1;
    }
}

std::vector<std::string> class_list(const std::string &s) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && std::isspace((unsigned char) s[i]))
            ++i;
        const size_t b = i;
        while (i < s.size() && !std::isspace((unsigned char) s[i]))
            ++i;
        if (i > b)
            out.push_back(s.substr(b, i - b));
    }
    return out;
}

bool rule_matches(const Rule &rule, const std::string &element, const std::vector<std::string> &classes) {
    if (!rule.element.empty() && rule.element != element)
        return false;
    for (const std::string &c : rule.classes) {
        bool found = false;
        for (const std::string &h : classes)
            found = found || h == c;
        if (!found)
            return false;
    }
    return true;
}

const char *kPaintProps[] = {"fill",        "fill-opacity",      "fill-rule",         "stroke",
                             "stroke-width", "stroke-opacity",    "stroke-linecap",    "stroke-linejoin",
                             "stroke-miterlimit", "stroke-dasharray", "stroke-dashoffset", "opacity",
                             "display",      "visibility",        "color",             "font-size",
                             "clip-path",    "clip-rule",         "transform",         "font-family",
                             "font-weight",  "font-style",        "font-variant",      "letter-spacing",
                             "text-decoration"};

void consider(std::map<std::string, Decl> &best, const std::string &prop, const std::string &value,
              int spec, int order) {
    if (lower(trim(value)) == "inherit")
        return;
    auto it = best.find(prop);
    if (it == best.end() || spec > it->second.spec ||
        (spec == it->second.spec && order >= it->second.order))
        best[prop] = Decl{prop, value, spec, order};
}

float parse_opacity(const std::string &s, float fallback) {
    const Len L = parse_len(s);
    if (!L.ok)
        return fallback;
    return L.unit == Unit::Percent ? L.n / 100.f : L.n;
}

void apply_prop(Style &st, const std::string &prop, const std::string &value, const Viewport &vp,
                const std::map<std::string, Grad> &grads, VectorScene &scene) {
    if (prop == "fill" || prop == "stroke" || prop == "color") {
        std::string id;
        if (parse_url_id(value, id)) {
            auto it = grads.find(id);
            VectorPaint paint;
            const Grad *grad = nullptr;
            if (it != grads.end() && !it->second.stops.empty()) {
                grad = &it->second;
                paint.kind = it->second.radial ? PaintKind::Radial : PaintKind::Linear;
                paint.stops = it->second.stops;
                float best = 1e9f;
                int idx = 0;
                for (int i = 0; i < (int) paint.stops.size(); ++i) {
                    const float d = std::fabs(paint.stops[i].offset - 0.5f);
                    /* Later stop wins a tie. A slightly worse later stop does not. */
                    if (i == 0 || d < best - 1e-4f ||
                        (std::fabs(d - best) <= 1e-4f && d <= best)) {
                        best = d;
                        idx = i;
                    }
                }
                paint.color = paint.stops[idx].color;
            } else if (it != grads.end()) {
                /* No stops: the paint is none. */
            } else {
                note_skip(scene, "gradients");
                paint.kind = PaintKind::Solid;
                paint.color = {0, 0, 0, 1};
            }
            if (prop == "fill") {
                st.fill = paint;
                st.fill_grad = grad;
            } else if (prop == "stroke") {
                st.stroke = paint;
                st.stroke_grad = grad;
            } else
                st.current = paint.color;
            return;
        }
        Color c;
        bool none = false;
        if (!parse_color(value, st.current, c, none))
            return;
        if (prop == "color") {
            if (!none)
                st.current = c;
            return;
        }
        VectorPaint paint;
        if (!none) {
            paint.kind = PaintKind::Solid;
            paint.color = c;
        }
        if (prop == "fill") {
            st.fill = paint;
            st.fill_grad = nullptr;
        } else {
            st.stroke = paint;
            st.stroke_grad = nullptr;
        }
        return;
    }
    if (prop == "fill-opacity")
        st.fill_opacity = parse_opacity(value, st.fill_opacity);
    else if (prop == "stroke-opacity")
        st.stroke_opacity = parse_opacity(value, st.stroke_opacity);
    else if (prop == "opacity")
        st.opacity = parse_opacity(value, st.opacity);
    else if (prop == "fill-rule")
        st.rule = lower(trim(value)) == "evenodd" ? FillRule::EvenOdd : FillRule::NonZero;
    else if (prop == "clip-rule")
        st.clip_rule = lower(trim(value)) == "evenodd" ? FillRule::EvenOdd : FillRule::NonZero;
    else if (prop == "stroke-width")
        st.stroke_width = length_user(value, st.stroke_width, true, vp, st.font_px);
    else if (prop == "stroke-linecap") {
        const std::string v = lower(trim(value));
        st.cap = v == "round" ? LineCap::Round : v == "square" ? LineCap::Square : LineCap::Butt;
    } else if (prop == "stroke-linejoin") {
        const std::string v = lower(trim(value));
        st.join = v == "round" ? LineJoin::Round : v == "bevel" ? LineJoin::Bevel : LineJoin::Miter;
    } else if (prop == "stroke-miterlimit") {
        const Len L = parse_len(value);
        if (L.ok)
            st.miter = L.n;
    } else if (prop == "stroke-dasharray") {
        const std::string v = lower(trim(value));
        st.dash.clear();
        if (v != "none") {
            size_t i = 0;
            float n;
            std::string rest = value;
            while (parse_number(rest, i, n))
                st.dash.push_back(length_user(std::to_string(n), n, true, vp, st.font_px));
        }
    } else if (prop == "stroke-dashoffset")
        st.dash_offset = length_user(value, st.dash_offset, true, vp, st.font_px);
    else if (prop == "display")
        st.display = lower(trim(value)) != "none";
    else if (prop == "visibility") {
        const std::string v = lower(trim(value));
        st.visible = v != "hidden" && v != "collapse";
    } else if (prop == "font-size") {
        float px = 0, pct = 0;
        bool percent = false;
        if (length_px(value, st.font_px, px, percent, pct))
            st.font_px = percent ? pct / 100.f * st.font_px : px;
    } else if (prop == "clip-path")
        st.clip = value;
    else if (prop == "transform")
        st.transform = value;
    else if (prop == "font-family")
        st.font_family = trim(value);
    else if (prop == "font-weight") {
        const std::string v = lower(trim(value));
        if (v == "bold" || v == "bolder")
            st.font_weight = 700;
        else if (v == "normal")
            st.font_weight = 400;
        else if (v == "lighter")
            st.font_weight = 300;
        else if (!v.empty() && std::isdigit((unsigned char) v[0]))
            st.font_weight = std::clamp(std::atoi(v.c_str()), 100, 900);
    } else if (prop == "font-style") {
        const std::string v = lower(trim(value));
        st.italic = v == "italic" || v.rfind("oblique", 0) == 0;
    } else if (prop == "font-variant")
        st.small_caps = lower(value).find("small-caps") != std::string::npos;
    else if (prop == "letter-spacing") {
        const std::string v = lower(trim(value));
        st.letter_spacing = v == "normal" ? 0.f : length_user(value, 0.f, true, vp, st.font_px);
    } else if (prop == "text-decoration") {
        const std::string v = lower(value);
        st.underline = v.find("underline") != std::string::npos;
        st.strike = v.find("line-through") != std::string::npos;
    }
}

Style compute_style(const XmlNode &el, const Style &inherited, const std::vector<Rule> &rules,
                    const Viewport &vp, const std::map<std::string, Grad> &grads, VectorScene &scene) {
    Style st = inherited;
    st.opacity = 1.f;
    st.display = true;
    st.transform.clear();
    st.clip.clear();
    std::map<std::string, Decl> best;
    for (const char *prop : kPaintProps) {
        const std::string v = xml_attr_value(el, prop);
        if (!v.empty())
            consider(best, prop, v, 0, 0);
    }
    const auto classes = class_list(xml_attr_value(el, "class"));
    for (const Rule &rule : rules) {
        if (!rule_matches(rule, el.local, classes))
            continue;
        for (const auto &p : rule.props)
            consider(best, p.first, p.second, rule.spec, rule.order);
    }
    int n = 0;
    for (const auto &p : parse_decls(xml_attr_value(el, "style")))
        consider(best, p.first, p.second, 1000, 1000000 + n++);
    for (const auto &kv : best)
        apply_prop(st, kv.first, kv.second.value, vp, grads, scene);
    return st;
}

PathCmd bake(const Transform &t, PathCmd c) {
    auto P = [&](float x, float y) { return t.apply({x, y}); };
    if (c.kind == PathCmd::Quad || c.kind == PathCmd::Cubic) {
        const Point c1 = P(c.cx1, c.cy1);
        c.cx1 = c1.x;
        c.cy1 = c1.y;
    }
    if (c.kind == PathCmd::Cubic) {
        const Point c2 = P(c.cx2, c.cy2);
        c.cx2 = c2.x;
        c.cy2 = c2.y;
    }
    if (c.kind != PathCmd::Close) {
        const Point p = P(c.x, c.y);
        c.x = p.x;
        c.y = p.y;
    }
    return c;
}

/* A gradient's geometry for one shape. `user` is the shape in its user
 * space and `world` maps that to the box. A gradient with one stop, or with
 * no length or radius, paints solid; one on a shape whose bounding box has
 * no area paints nothing (SVG). */
void gradient_paint(VectorPaint &p, const Grad &g, const Path &user, const Transform &world,
                    const Viewport &vp, float font_px) {
    auto solid = [&](const Color &c) {
        p.kind = PaintKind::Solid;
        p.color = c;
        p.stops.clear();
    };
    if (g.stops.size() < 2) {
        if (g.stops.empty())
            p = VectorPaint();
        else
            solid(g.stops[0].color);
        return;
    }
    auto attr = [&](const char *k, const char *def) {
        auto it = g.attrs.find(k);
        return it == g.attrs.end() ? std::string(def) : it->second;
    };
    const bool bbox_units = lower(trim(attr("gradientUnits", ""))) != "userspaceonuse";
    Transform units;
    if (bbox_units) {
        /* The fill's own extent, not its control points. */
        const Bounds cb = path_bounds(user);
        const float size = cb.empty() ? 0.f : std::max(cb.x1 - cb.x0, cb.y1 - cb.y0);
        Bounds b;
        for (const Polyline &pl : flatten(user, std::max(size * 1e-3f, 1e-4f)))
            for (const Point &pt : pl.pts)
                b.add(pt);
        if (b.empty() || !(b.x1 - b.x0 > 0.f) || !(b.y1 - b.y0 > 0.f)) {
            p = VectorPaint();
            return;
        }
        units = Transform{b.x1 - b.x0, 0, 0, b.y1 - b.y0, b.x0, b.y0};
    }
    /* axis: 0 x, 1 y, 2 a radius (a percentage of the view's diagonal). */
    auto len = [&](const std::string &v, int axis) {
        const Len L = parse_len(v);
        if (!L.ok)
            return 0.f;
        if (bbox_units)
            return L.unit == Unit::Percent ? L.n / 100.f : L.n;
        if (L.unit == Unit::Percent && axis == 2)
            return L.n / 100.f * std::sqrt((vp.vb_w * vp.vb_w + vp.vb_h * vp.vb_h) / 2.f);
        return length_user(v, 0.f, axis != 1, vp, font_px);
    };
    const std::string spread = lower(trim(attr("spreadMethod", "pad")));
    p.spread = spread == "reflect" ? Spread::Reflect : spread == "repeat" ? Spread::Repeat : Spread::Pad;
    p.stops = g.stops;
    p.focal = {0, 0};
    Transform m;
    if (!g.radial) {
        const float x1 = len(attr("x1", "0%"), 0), y1 = len(attr("y1", "0%"), 1);
        const float x2 = len(attr("x2", "100%"), 0), y2 = len(attr("y2", "0%"), 1);
        const float dx = x2 - x1, dy = y2 - y1;
        if (dx == 0.f && dy == 0.f) {
            solid(g.stops.back().color);
            return;
        }
        p.kind = PaintKind::Linear;
        m = Transform{dx, dy, -dy, dx, x1, y1};
    } else {
        const float cx = len(attr("cx", "50%"), 0), cy = len(attr("cy", "50%"), 1);
        const float r = len(attr("r", "50%"), 2);
        if (!(r > 0.f)) {
            solid(g.stops.back().color);
            return;
        }
        const float fx = g.attrs.count("fx") ? len(attr("fx", ""), 0) : cx;
        const float fy = g.attrs.count("fy") ? len(attr("fy", ""), 1) : cy;
        p.kind = PaintKind::Radial;
        p.focal = {(fx - cx) / r, (fy - cy) / r};
        m = Transform{r, 0, 0, r, cx, cy};
    }
    p.xf = world * units * parse_transform(attr("gradientTransform", "")) * m;
}

void emit_shape(VectorScene &scene, const Path &user, const Transform &xf, const Style &st, float alpha,
                bool fill_it, const Viewport &vp) {
    if (user.empty() || !st.visible)
        return;
    const float det = xf.a * xf.d - xf.b * xf.c;
    const float scale = std::sqrt(std::fabs(det));
    const float s = scale > 1e-8f ? scale : 1.f;
    VectorShape shape;
    shape.rule = st.rule;
    shape.path.reserve(user.size());
    for (const PathCmd &c : user)
        shape.path.push_back(bake(xf, c));
    auto tint = [&](Color c, float extra) {
        c.a *= alpha * extra;
        if (c.a < 0.f)
            c.a = 0.f;
        if (c.a > 1.f)
            c.a = 1.f;
        return c;
    };
    auto paint = [&](VectorPaint p, const Grad *g, float extra) {
        if (g)
            gradient_paint(p, *g, user, xf, vp, st.font_px);
        p.color = tint(p.color, extra);
        for (GradientStop &stop : p.stops)
            stop.color = tint(stop.color, extra);
        return p;
    };
    if (fill_it && !st.fill.none())
        shape.fill = paint(st.fill, st.fill_grad, st.fill_opacity);
    if (!st.stroke.none() && st.stroke_width > 0.f) {
        shape.stroke.paint = paint(st.stroke, st.stroke_grad, st.stroke_opacity);
        shape.stroke.width = st.stroke_width * s;
        shape.stroke.cap = st.cap;
        shape.stroke.join = st.join;
        shape.stroke.miter_limit = st.miter;
        shape.stroke.dash = st.dash;
        for (float &d : shape.stroke.dash)
            d *= s;
        shape.stroke.dash_offset = st.dash_offset * s;
    }
    if (shape.fill.none() && shape.stroke.none())
        return;
    if (!shape.fill.none())
        shape.windings = std::make_shared<const std::vector<uint8_t>>(fill_windings(shape.path));
    scene.shapes.push_back(std::move(shape));
    scene.order.push_back({VectorSlot::Shape, (int) scene.shapes.size() - 1});
}

float attr_user(const XmlNode &el, const char *name, float fallback, bool horiz, const Viewport &vp,
                float font_px) {
    return length_user(xml_attr_value(el, name), fallback, horiz, vp, font_px);
}

void collect(const XmlNode &el, std::vector<Rule> &rules, std::map<std::string, Grad> &grads,
             ClipDefs &clips) {
    if (el.text)
        return;
    if (el.local == "style")
        parse_stylesheet(xml_text(el), rules);
    if (el.local == "clipPath") {
        const std::string id = xml_attr_value(el, "id");
        if (!id.empty())
            clips[id] = &el;
    }
    if (el.local == "linearGradient" || el.local == "radialGradient") {
        const std::string id = xml_attr_value(el, "id");
        if (!id.empty()) {
            Grad g;
            g.radial = el.local == "radialGradient";
            parse_url_id("url(" + trim(xml_attr_value(el, "href")) + ")", g.href);
            for (const char *a : kGradAttrs) {
                const XmlNode::Attr *at = xml_attr(el, a);
                if (at)
                    g.attrs[a] = at->value;
            }
            for (const XmlNode &c : el.children) {
                if (c.local != "stop")
                    continue;
                GradientStop stop;
                std::string off = xml_attr_value(c, "offset");
                std::string color = xml_attr_value(c, "stop-color");
                std::string op = xml_attr_value(c, "stop-opacity");
                for (const auto &p : parse_decls(xml_attr_value(c, "style"))) {
                    if (p.first == "stop-color")
                        color = p.second;
                    else if (p.first == "stop-opacity")
                        op = p.second;
                    else if (p.first == "offset")
                        off = p.second;
                }
                const Len L = parse_len(off);
                stop.offset = L.ok ? (L.unit == Unit::Percent ? L.n / 100.f : L.n) : 0.f;
                bool none = false;
                Color col{0, 0, 0, 1};
                if (!color.empty())
                    parse_color(color, col, col, none);
                if (!op.empty())
                    col.a *= parse_opacity(op, 1.f);
                stop.color = col;
                g.stops.push_back(stop);
            }
            grads[id] = std::move(g);
        }
    }
    for (const XmlNode &c : el.children)
        collect(c, rules, grads, clips);
}

/* A gradient with no stops of its own uses those of the gradient its href
 * names, following a chain of them. */
void resolve_gradient_hrefs(std::map<std::string, Grad> &grads) {
    for (auto &kv : grads) {
        Grad &g = kv.second;
        const Grad *from = &g;
        for (int depth = 0; !from->href.empty() && depth < 16; ++depth) {
            auto it = grads.find(from->href);
            if (it == grads.end() || &it->second == &g)
                break;
            from = &it->second;
            if (g.stops.empty())
                g.stops = from->stops;
            for (const auto &a : from->attrs)
                g.attrs.insert(a);           // keeps the ones g already has
        }
        /* Offsets are clamped to 0..1 and never go back. */
        float last = 0.f;
        for (GradientStop &st : g.stops) {
            st.offset = std::max(last, std::clamp(st.offset, 0.f, 1.f));
            last = st.offset;
        }
    }
}

bool is_skippable(const std::string &local) {
    return local == "defs" || local == "symbol" || local == "clipPath" || local == "linearGradient" ||
           local == "radialGradient" || local == "pattern" || local == "mask" || local == "marker" ||
           local == "style" || local == "title" || local == "desc" || local == "metadata" ||
           local == "script" || local == "filter";
}

/* The outline of a basic shape element in its user space. False when `el`
 * is not one. A line is not filled. */
bool shape_geometry(const XmlNode &el, const Style &st, const Viewport &vp, Path &user, bool &fill_it) {
    fill_it = true;
    if (el.local == "path")
        user = parse_path_d(xml_attr_value(el, "d"));
    else if (el.local == "rect") {
        const float w = attr_user(el, "width", 0, true, vp, st.font_px);
        const float h = attr_user(el, "height", 0, false, vp, st.font_px);
        if (w > 0.f && h > 0.f) {
            float rx = attr_user(el, "rx", -1, true, vp, st.font_px);
            float ry = attr_user(el, "ry", -1, false, vp, st.font_px);
            if (rx < 0 && ry < 0)
                rx = ry = 0;
            else if (rx < 0)
                rx = ry;
            else if (ry < 0)
                ry = rx;
            user = round_rect(attr_user(el, "x", 0, true, vp, st.font_px),
                              attr_user(el, "y", 0, false, vp, st.font_px), w, h, rx, ry);
        }
    } else if (el.local == "circle") {
        const float r = attr_user(el, "r", 0, true, vp, st.font_px);
        if (r > 0.f)
            user = ellipse_path(attr_user(el, "cx", 0, true, vp, st.font_px),
                                attr_user(el, "cy", 0, false, vp, st.font_px), r, r);
    } else if (el.local == "ellipse") {
        const float rx = attr_user(el, "rx", 0, true, vp, st.font_px);
        const float ry = attr_user(el, "ry", 0, false, vp, st.font_px);
        if (rx > 0.f && ry > 0.f)
            user = ellipse_path(attr_user(el, "cx", 0, true, vp, st.font_px),
                                attr_user(el, "cy", 0, false, vp, st.font_px), rx, ry);
    } else if (el.local == "line") {
        user = {cmd_move(attr_user(el, "x1", 0, true, vp, st.font_px),
                         attr_user(el, "y1", 0, false, vp, st.font_px)),
                cmd_line(attr_user(el, "x2", 0, true, vp, st.font_px),
                         attr_user(el, "y2", 0, false, vp, st.font_px))};
        fill_it = false;
    } else if (el.local == "polyline" || el.local == "polygon")
        user = parse_points(xml_attr_value(el, "points"), el.local == "polygon");
    else
        return false;
    return true;
}

/* Interned clips by content hash: finding an equal clip was a scan of
 * every clip so far (k clipped elements: k^2 path comparisons). Clips are
 * only appended during an import, and never change once made. */
struct ClipIndex {
    std::unordered_multimap<uint64_t, int> by_hash;
    size_t indexed = 0;                  // scene.clips[0, indexed) are in by_hash
};

struct Decode {
    ClipIndex *clip_index = nullptr;     // owned by the import; written through a const Decode
    const Viewport *vp = nullptr;
    const std::vector<Rule> *rules = nullptr;
    const std::map<std::string, Grad> *grads = nullptr;
    const ClipDefs *clips = nullptr;
};

/* The layers the <clipPath> `cp` adds, in the user space `user` (the
 * clipped element's, after its own transform). `bbox` maps the unit square
 * to the element's bounding box, for clipPathUnits="objectBoundingBox".
 * A clip-path on `cp` itself adds its own layers. False when the clip
 * cannot be read; the caller then leaves the shapes unclipped. */
bool clip_layers(const XmlNode &cp, const Transform &user, const Transform &bbox, const Decode &dc,
                 VectorScene &scene, ClipLayers &out, int depth) {
    if (depth > 8)
        return false;
    const Viewport &vp = *dc.vp;
    const Style cs = compute_style(cp, Style(), *dc.rules, vp, *dc.grads, scene);
    Transform space = user;
    if (lower(trim(xml_attr_value(cp, "clipPathUnits"))) == "objectboundingbox")
        space = space * bbox;
    space = space * parse_transform(cs.transform.empty() ? xml_attr_value(cp, "transform") : cs.transform);
    std::vector<ClipPath> layer;
    for (const XmlNode &c : cp.children) {
        if (c.text)
            continue;
        const Style st = compute_style(c, cs, *dc.rules, vp, *dc.grads, scene);
        if (!st.display || !st.visible)
            continue;
        Path path;
        bool fill_it = true;
        if (!shape_geometry(c, st, vp, path, fill_it)) {
            if (c.local == "use" || c.local == "text")
                return false;
            continue;
        }
        if (!fill_it || path.empty())
            continue;
        const Transform xf =
            space * parse_transform(st.transform.empty() ? xml_attr_value(c, "transform") : st.transform);
        ClipPath clip;
        clip.rule = st.clip_rule;
        clip.path.reserve(path.size());
        for (const PathCmd &cmd : path)
            clip.path.push_back(bake(xf, cmd));
        layer.push_back(std::move(clip));
    }
    /* An empty layer is kept: it clips everything away. */
    out.push_back(std::move(layer));
    std::string id;
    if (parse_url_id(cs.clip, id)) {
        auto it = dc.clips->find(id);
        if (it != dc.clips->end() && !clip_layers(*it->second, user, bbox, dc, scene, out, depth + 1))
            return false;
    }
    return true;
}

bool same_path(const Path &a, const Path &b) {
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i) {
        const PathCmd &p = a[i], &q = b[i];
        if (p.kind != q.kind || p.x != q.x || p.y != q.y || p.cx1 != q.cx1 || p.cy1 != q.cy1 ||
            p.cx2 != q.cx2 || p.cy2 != q.cy2)
            return false;
    }
    return true;
}

bool same_clip(const ClipLayers &a, const ClipLayers &b) {
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].size() != b[i].size())
            return false;
        for (size_t j = 0; j < a[i].size(); ++j)
            if (a[i][j].rule != b[i][j].rule || !same_path(a[i][j].path, b[i][j].path))
                return false;
    }
    return true;
}

uint64_t clip_hash(const ClipLayers &c) {
    uint64_t h = 1469598103934665603ull;            // FNV-1a
    auto mix = [&](const void *p, size_t n) {
        const unsigned char *b = (const unsigned char *) p;
        for (size_t i = 0; i < n; ++i) {
            h ^= b[i];
            h *= 1099511628211ull;
        }
    };
    const size_t layers = c.size();
    mix(&layers, sizeof layers);
    for (const auto &layer : c) {
        const size_t paths = layer.size();
        mix(&paths, sizeof paths);
        for (const ClipPath &cp : layer) {
            const int rule = (int) cp.rule;
            mix(&rule, sizeof rule);
            for (const PathCmd &p : cp.path) {
                const int kind = (int) p.kind;
                const float v[6] = {p.x, p.y, p.cx1, p.cy1, p.cx2, p.cy2};
                mix(&kind, sizeof kind);
                mix(v, sizeof v);
            }
        }
    }
    return h;
}

/* The index of a clip equal to `layers`, adding it when there is none */
int intern_clip(VectorScene &scene, ClipIndex &ix, ClipLayers &&layers) {
    for (; ix.indexed < scene.clips.size(); ++ix.indexed)
        ix.by_hash.emplace(clip_hash(scene.clips[ix.indexed]), (int) ix.indexed);
    const uint64_t h = clip_hash(layers);
    auto range = ix.by_hash.equal_range(h);
    for (auto it = range.first; it != range.second; ++it)
        if (same_clip(scene.clips[(size_t) it->second], layers))
            return it->second;
    scene.clips.push_back(std::move(layers));
    const int idx = (int) scene.clips.size() - 1;
    ix.by_hash.emplace(h, idx);
    ix.indexed = scene.clips.size();
    return idx;
}

/* Drop paint-order entries for content an empty clip erased. Shape
 * indices at or after `first` are the tail that is about to be removed.
 * Text from `text0` and pictures whose stand-in is in that tail go too. */
void drop_order_tail(VectorScene &scene, size_t first, size_t text0) {
    std::vector<char> drop_image(scene.images.size(), 0);
    for (size_t i = first; i < scene.shapes.size(); ++i) {
        const int img = scene.shapes[i].image;
        if (img >= 0 && (size_t) img < drop_image.size())
            drop_image[(size_t) img] = 1;
    }
    std::vector<VectorSlotRef> order;
    order.reserve(scene.order.size());
    for (const VectorSlotRef &r : scene.order) {
        if (r.slot == VectorSlot::Shape && r.index >= (int) first)
            continue;
        if (r.slot == VectorSlot::Text && r.index >= (int) text0)
            continue;
        if (r.slot == VectorSlot::Image && r.index >= 0 && (size_t) r.index < drop_image.size() &&
            drop_image[(size_t) r.index])
            continue;
        order.push_back(r);
    }
    scene.order = std::move(order);
}

/* The shapes drawn for one element, [first, end), and the text from
 * `text0`, get the clip `value` names, in the element's user space `user`.
 * A layer with no paths removes them. */
void apply_clip(VectorScene &scene, size_t first, size_t text0, const std::string &value,
                const Transform &user, const Decode &dc) {
    const std::string v = lower(trim(value));
    if (v.empty() || v == "none" || (first >= scene.shapes.size() && text0 >= scene.texts.size()))
        return;
    std::string id;
    if (!parse_url_id(value, id)) {
        note_skip(scene, "clips");        // a basic shape, inset() and the like
        return;
    }
    auto it = dc.clips->find(id);
    if (it == dc.clips->end())
        return;                           // a reference to nothing does not clip
    /* objectBoundingBox: the shapes' control-point box, back in user space. */
    const Transform inv = user.inverse();
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    auto grow = [&](float x, float y) {
        const Point p = inv.apply({x, y});
        x0 = std::min(x0, p.x);
        y0 = std::min(y0, p.y);
        x1 = std::max(x1, p.x);
        y1 = std::max(y1, p.y);
    };
    for (size_t i = first; i < scene.shapes.size(); ++i)
        for (const PathCmd &c : scene.shapes[i].path) {
            if (c.kind == PathCmd::Quad || c.kind == PathCmd::Cubic)
                grow(c.cx1, c.cy1);
            if (c.kind == PathCmd::Cubic)
                grow(c.cx2, c.cy2);
            if (c.kind != PathCmd::Close)
                grow(c.x, c.y);
        }
    const Transform bbox = x1 >= x0 ? Transform{x1 - x0, 0, 0, y1 - y0, x0, y0} : Transform::scale(0, 0);
    ClipLayers add;
    if (!clip_layers(*it->second, user, bbox, dc, scene, add, 0)) {
        note_skip(scene, "clips");
        return;
    }
    for (const auto &layer : add)
        if (layer.empty()) {
            drop_order_tail(scene, first, text0);
            scene.shapes.erase(scene.shapes.begin() + (std::ptrdiff_t) first, scene.shapes.end());
            return;
        }
    /* Shapes that shared a clip share the new one, and so do siblings
     * that name the same <clipPath> in the same space: a renderer sets a
     * clip up once for a run of shapes that share it. */
    ClipIndex local_ix;
    ClipIndex &ix = dc.clip_index ? *dc.clip_index : local_ix;
    std::map<int, int> made;
    for (size_t i = first; i < scene.shapes.size(); ++i) {
        const int old = scene.shapes[i].clip;
        auto m = made.find(old);
        if (m == made.end()) {
            ClipLayers layers = old >= 0 && (size_t) old < scene.clips.size() ? scene.clips[(size_t) old]
                                                                              : ClipLayers();
            layers.insert(layers.end(), add.begin(), add.end());
            m = made.emplace(old, intern_clip(scene, ix, std::move(layers))).first;
        }
        scene.shapes[i].clip = m->second;
    }
    auto intern = [&](int old) {
        ClipLayers layers = old >= 0 && (size_t) old < scene.clips.size() ? scene.clips[(size_t) old]
                                                                          : ClipLayers();
        layers.insert(layers.end(), add.begin(), add.end());
        return intern_clip(scene, ix, std::move(layers));
    };
    for (size_t i = text0; i < scene.texts.size(); ++i)
        scene.texts[i].clip = intern(scene.texts[i].clip);
}

void walk(const XmlNode &el, const Transform &parent, float parent_a, const Style &inherited,
          const Decode &dc, VectorScene &scene);

/* The families of a font-family list, unquoted, in order */
std::vector<std::string> font_families(const std::string &list) {
    std::vector<std::string> out;
    std::string cur;
    char quote = 0;
    auto flush = [&] {
        const std::string t = trim(cur);
        if (!t.empty())
            out.push_back(t);
        cur.clear();
    };
    for (char c : list) {
        if (quote) {
            if (c == quote)
                quote = 0;
            else
                cur += c;
        } else if (c == '\'' || c == '"') {
            quote = c;
        } else if (c == ',') {
            flush();
        } else {
            cur += c;
        }
    }
    flush();
    return out;
}

/* The first number of an x, y, dx or dy list */
bool first_length(const XmlNode &el, const char *name, bool horiz, const Viewport &vp,
                  float font_px, float &out) {
    std::string v = trim(xml_attr_value(el, name));
    if (v.empty())
        return false;
    const size_t sep = v.find_first_of(" ,\t\n");
    if (sep != std::string::npos)
        v = v.substr(0, sep);
    out = length_user(v, 0.f, horiz, vp, font_px);
    return true;
}

/* A <text>'s runs, for a paste: its character data and each <tspan>'s,
 * in order, with the position each one names and its style. A position
 * not yet used by a run (a <text x y> whose first child is a <tspan>
 * without one) passes down to the first run inside. Whitespace collapses
 * unless xml:space is preserve. */
void collect_text(const XmlNode &el, const Style &st, const Decode &dc, VectorScene &scene,
                  VectorText &out, bool preserve, VectorTextRun *carry) {
    const Viewport &vp = *dc.vp;
    VectorTextRun base;
    base.families = font_families(st.font_family);
    base.size = st.font_px;
    base.weight = st.font_weight;
    base.italic = st.italic;
    base.small_caps = st.small_caps;
    base.underline = st.underline;
    base.strike = st.strike;
    base.letter_spacing = st.letter_spacing;
    base.fill = st.fill.kind == PaintKind::None ? Color{0, 0, 0, 0} : st.fill.color;
    base.fill.a *= st.fill_opacity * st.opacity;
    /* This element's position, or one handed down not yet used */
    VectorTextRun pos;
    pos.has_x = first_length(el, "x", true, vp, st.font_px, pos.x);
    pos.has_y = first_length(el, "y", false, vp, st.font_px, pos.y);
    first_length(el, "dx", true, vp, st.font_px, pos.dx);
    first_length(el, "dy", false, vp, st.font_px, pos.dy);
    if (carry) {
        if (!pos.has_x && carry->has_x) { pos.has_x = true; pos.x = carry->x; }
        if (!pos.has_y && carry->has_y) { pos.has_y = true; pos.y = carry->y; }
        pos.dx += carry->dx;
        pos.dy += carry->dy;
        *carry = VectorTextRun();        // used up here
    }
    bool pending = pos.has_x || pos.has_y || pos.dx != 0.f || pos.dy != 0.f;
    for (const XmlNode &c : el.children) {
        if (c.text) {
            std::string t;
            if (!preserve) {
                bool space = false;
                for (char ch : c.local) {
                    if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') {
                        space = true;
                        continue;
                    }
                    if (space)
                        t += ' ';
                    space = false;
                    t += ch;
                }
                if (space)
                    t += ' ';
            } else {
                t = c.local;
                for (char &ch : t)
                    if (ch == '\n' || ch == '\r' || ch == '\t')
                        ch = ' ';
            }
            if (t.empty())
                continue;
            VectorTextRun run = base;
            if (pending) {
                run.has_x = pos.has_x;
                run.has_y = pos.has_y;
                run.x = pos.x;
                run.y = pos.y;
                run.dx = pos.dx;
                run.dy = pos.dy;
                pending = false;
            }
            run.text = std::move(t);
            out.runs.push_back(std::move(run));
            continue;
        }
        if (c.local != "tspan" && c.local != "a")
            continue;
        const Style cs = compute_style(c, st, *dc.rules, vp, *dc.grads, scene);
        if (!cs.display)
            continue;
        const std::string space = xml_attr_value(c, "space");
        VectorTextRun hand = pos;
        collect_text(c, cs, dc, scene, out, space.empty() ? preserve : space == "preserve",
                     pending ? &hand : nullptr);
        pending = false;
    }
}

int b64_val(char c) {
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+')
        return 62;
    if (c == '/')
        return 63;
    return -1;
}

bool b64_decode(const std::string &in, std::vector<uint8_t> &out) {
    out.clear();
    int val = 0, bits = 0;
    for (char c : in) {
        if (c == '=' || std::isspace((unsigned char) c))
            continue;
        const int d = b64_val(c);
        if (d < 0)
            return false;
        val = (val << 6) | d;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back((uint8_t) ((val >> bits) & 0xFF));
        }
    }
    return !out.empty();
}

void percent_decode(const std::string &in, std::vector<uint8_t> &out) {
    out.clear();
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size() && std::isxdigit((unsigned char) in[i + 1]) &&
            std::isxdigit((unsigned char) in[i + 2])) {
            out.push_back((uint8_t) std::strtoul(in.substr(i + 1, 2).c_str(), nullptr, 16));
            i += 2;
        } else {
            out.push_back((uint8_t) in[i]);
        }
    }
}

/* A data:image URI's bytes. False for anything else (a file, a link, SVG). */
bool data_image(const std::string &href, std::vector<uint8_t> &out) {
    if (href.size() < 5 || href.compare(0, 5, "data:") != 0)
        return false;
    const size_t comma = href.find(',');
    if (comma == std::string::npos)
        return false;
    const std::string meta = lower(href.substr(5, comma - 5));
    if (meta.find("image/svg") != std::string::npos)
        return false;
    const bool b64 = meta.find("base64") != std::string::npos;
    if (b64) {
        if (!b64_decode(href.substr(comma + 1), out))
            return false;
    } else {
        percent_decode(href.substr(comma + 1), out);
    }
    if (out.size() < 8)
        return false;
    const bool jpeg = out[0] == 0xFF && out[1] == 0xD8;
    const bool png = out[0] == 0x89 && out[1] == 'P' && out[2] == 'N' && out[3] == 'G';
    const bool typed = meta.find("image/") != std::string::npos;
    return jpeg || png || typed;
}

void draw_element(const XmlNode &el, const Transform &world, float alpha, const Style &st,
                  const Decode &dc, VectorScene &scene) {
    const Viewport &vp = *dc.vp;
    if (el.local == "g" || el.local == "a" || el.local == "switch") {
        for (const XmlNode &c : el.children)
            walk(c, world, alpha, st, dc, scene);
        return;
    }
    if (el.local == "svg") {
        const Viewport nested = make_viewport(el, &vp);
        const float x = attr_user(el, "x", 0, true, vp, st.font_px);
        const float y = attr_user(el, "y", 0, false, vp, st.font_px);
        /* Nested view box, then the parent's map. x,y are in the parent. */
        const Transform into = Transform::translate(x, y) *
                               viewbox_map(nested.vb_x, nested.vb_y, nested.vb_w, nested.vb_h,
                                           attr_user(el, "width", nested.vb_w, true, vp, st.font_px),
                                           attr_user(el, "height", nested.vb_h, false, vp, st.font_px),
                                           xml_attr_value(el, "preserveAspectRatio"));
        Decode inner = dc;
        inner.vp = &nested;
        for (const XmlNode &c : el.children)
            walk(c, world * into, alpha, st, inner, scene);
        return;
    }
    if (el.local == "image") {
        /* A stand-in rectangle walks with the shapes so the clips around
         * it apply, and is taken out at the end. It is not painted. */
        const float x = attr_user(el, "x", 0, true, vp, st.font_px);
        const float y = attr_user(el, "y", 0, false, vp, st.font_px);
        const float w = attr_user(el, "width", 0, true, vp, st.font_px);
        const float h = attr_user(el, "height", 0, false, vp, st.font_px);
        std::string href = xml_attr_value(el, "href");   // xlink:href or href
        std::vector<uint8_t> bytes;
        if (!(w > 0.f) || !(h > 0.f) || !data_image(href, bytes)) {
            note_skip(scene, "images");
            return;
        }
        VectorImage im;
        im.xf = world;
        im.x = x;
        im.y = y;
        im.w = w;
        im.h = h;
        im.href = std::move(href);
        im.preserve = xml_attr_value(el, "preserveAspectRatio");
        im.opacity = alpha;
        /* Its own size, for preserveAspectRatio: the header is enough */
        ImageMetadata meta;
        if (image_loader().probe(bytes.data(), bytes.size(), &meta, nullptr)) {
            im.px_w = meta.width_px;
            im.px_h = meta.height_px;
        }
        im.bytes = std::make_shared<const std::vector<uint8_t>>(std::move(bytes));
        scene.images.push_back(std::move(im));
        scene.order.push_back({VectorSlot::Image, (int) scene.images.size() - 1});
        VectorShape stand_in;
        stand_in.image = (int) scene.images.size() - 1;
        const Point a = world.apply({x, y}), b = world.apply({x + w, y}),
                    c = world.apply({x + w, y + h}), e = world.apply({x, y + h});
        stand_in.path = {{PathCmd::Move, 0, 0, 0, 0, a.x, a.y}, {PathCmd::Line, 0, 0, 0, 0, b.x, b.y},
                         {PathCmd::Line, 0, 0, 0, 0, c.x, c.y}, {PathCmd::Line, 0, 0, 0, 0, e.x, e.y},
                         {PathCmd::Close, 0, 0, 0, 0, 0, 0}};
        scene.shapes.push_back(std::move(stand_in));
        return;
    }
    if (el.local == "use" || el.local == "foreignObject")
        return;
    Path user;
    bool fill_it = true;
    if (!shape_geometry(el, st, vp, user, fill_it))
        return;
    emit_shape(scene, user, world, st, alpha, fill_it, vp);
}

void walk(const XmlNode &el, const Transform &parent, float parent_a, const Style &inherited,
          const Decode &dc, VectorScene &scene) {
    if (el.text || is_skippable(el.local))
        return;
    if (el.local == "tspan" || el.local == "textPath") {
        note_skip(scene, "text");
        return;
    }
    const Style st = compute_style(el, inherited, *dc.rules, *dc.vp, *dc.grads, scene);
    if (!st.display)
        return;
    const Transform local = parse_transform(st.transform.empty() ? xml_attr_value(el, "transform") : st.transform);
    const Transform world = parent * local;
    if (el.local == "text") {
        const size_t text0 = scene.texts.size();
        VectorText text;
        text.xf = world;
        collect_text(el, st, dc, scene, text, xml_attr_value(el, "space") == "preserve", nullptr);
        if (!text.runs.empty()) {
            scene.texts.push_back(std::move(text));
            scene.order.push_back({VectorSlot::Text, (int) scene.texts.size() - 1});
        }
        apply_clip(scene, scene.shapes.size(), text0, st.clip, world, dc);
        return;
    }
    const float alpha = parent_a * st.opacity;
    const size_t first = scene.shapes.size();
    const size_t text0 = scene.texts.size();
    draw_element(el, world, alpha, st, dc, scene);
    apply_clip(scene, first, text0, st.clip, world, dc);
}

bool sniff_svg(const uint8_t *data, size_t n) {
    if (!data)
        return false;
    size_t i = 0;
    if (n >= 3 && data && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF)
        i = 3;
    auto ws = [&] {
        while (i < n && data && std::isspace(data[i]))
            ++i;
    };
    ws();
    while (i < n && data[i] == '<') {
        if (i + 1 < n && data[i + 1] == '?') {
            i += 2;
            while (i + 1 < n && !(data[i] == '?' && data[i + 1] == '>'))
                ++i;
            if (i + 1 >= n)
                return false;
            i += 2;
        } else if (i + 3 < n && data[i + 1] == '!' && data[i + 2] == '-' && data[i + 3] == '-') {
            i += 4;
            while (i + 2 < n && !(data[i] == '-' && data[i + 1] == '-' && data[i + 2] == '>'))
                ++i;
            if (i + 2 >= n)
                return false;
            i += 3;
        } else if (i + 1 < n && data[i + 1] == '!') {
            i += 2;
            int depth = 0;
            for (; i < n; ++i) {
                if (data[i] == '[')
                    ++depth;
                else if (data[i] == ']' && depth)
                    --depth;
                else if (data[i] == '>' && depth == 0) {
                    ++i;
                    break;
                }
            }
        } else
            break;
        ws();
    }
    if (!data || i >= n || data[i] != '<')
        return false;
    ++i;
    if (i < n && (data[i] == '/' || data[i] == '!' || data[i] == '?'))
        return false;
    std::string name;
    while (i < n && (std::isalnum(data[i]) || data[i] == ':' || data[i] == '_' || data[i] == '-' ||
                     data[i] == '.'))
        name.push_back((char) data[i++]);
    const size_t colon = name.rfind(':');
    const std::string local = colon == std::string::npos ? name : name.substr(colon + 1);
    return local == "svg";
}

class SvgDecoder : public VectorDecoder {
public:
    const char *id() const override { return "svg"; }
    bool sniff(const uint8_t *data, size_t n) const override { return sniff_svg(data, n); }
    std::vector<std::pair<std::string, std::string>> types() const override {
        return {{"svg", "SVG"}};
    }
    bool decode(const uint8_t *data, size_t n, VectorScene *out, std::string *error) const override {
        return decode_with(data, n, out, error, false);
    }

    static bool decode_with(const uint8_t *data, size_t n, VectorScene *out, std::string *error,
                            bool unitless_points) {
        if (!out)
            return false;
        *out = VectorScene();
        XmlNode root;
        if (!xml_parse(data, n, &root, error))
            return false;
        if (root.local != "svg") {
            if (error)
                *error = "the file is not an SVG";
            return false;
        }
        std::vector<Rule> rules;
        std::map<std::string, Grad> grads;
        ClipDefs clips;
        collect(root, rules, grads, clips);
        resolve_gradient_hrefs(grads);
        /* A paste reads a bare number (or px) at the root as a point */
        float px_to_pt = kPxToPt;
        if (unitless_points) {
            const std::string w = trim(xml_attr_value(root, "width"));
            const Len L = parse_len(w);
            if (w.empty() || !L.ok || L.unit == Unit::None || L.unit == Unit::Px)
                px_to_pt = 1.f;
        }
        const Viewport vp = make_viewport(root, nullptr, px_to_pt);
        ClipIndex clip_index;
        Decode dc;
        dc.clip_index = &clip_index;
        dc.vp = &vp;
        dc.rules = &rules;
        dc.grads = &grads;
        dc.clips = &clips;
        out->format = "svg";
        out->width = vp.box_w;
        out->height = vp.box_h;
        Style base;
        const Style root_style = compute_style(root, base, rules, vp, grads, *out);
        if (!root_style.display)
            return true;
        const Transform world = vp.map * parse_transform(root_style.transform);
        const float alpha = root_style.opacity;
        for (const XmlNode &c : root.children)
            walk(c, world, alpha, root_style, dc, *out);
        apply_clip(*out, 0, 0, root_style.clip, world, dc);
        /* Pictures' stand-ins leave the shapes, taking their clips along.
         * Shape indices in the paint order move with them. */
        std::vector<int> remap(out->shapes.size(), -1);
        std::vector<VectorShape> shapes;
        shapes.reserve(out->shapes.size());
        for (size_t i = 0; i < out->shapes.size(); ++i) {
            VectorShape &sh = out->shapes[i];
            if (sh.image >= 0 && (size_t) sh.image < out->images.size())
                out->images[(size_t) sh.image].clip = sh.clip;
            else {
                remap[i] = (int) shapes.size();
                shapes.push_back(std::move(sh));
            }
        }
        out->shapes = std::move(shapes);
        std::vector<VectorSlotRef> order;
        order.reserve(out->order.size());
        for (VectorSlotRef r : out->order) {
            if (r.slot == VectorSlot::Shape) {
                if (r.index < 0 || (size_t) r.index >= remap.size() || remap[(size_t) r.index] < 0)
                    continue;
                r.index = remap[(size_t) r.index];
            }
            order.push_back(r);
        }
        out->order = std::move(order);
        return true;
    }
};

} // namespace

void register_svg_decoder(VectorLoader &loader) {
    loader.add(std::make_unique<SvgDecoder>());
}

bool decode_svg_paste(const uint8_t *data, size_t n, VectorScene *out, std::string *error) {
    if (!sniff_svg(data, n)) {
        if (error)
            *error = "not an SVG";
        return false;
    }
    return SvgDecoder::decode_with(data, n, out, error, true);
}

} // namespace pagemade
