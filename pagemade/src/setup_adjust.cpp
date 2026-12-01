/*
 * pagemade/setup_adjust.cpp — see setup_adjust.h.
 */
#include "setup_adjust.h"

#include "geometry.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <utility>
#include <vector>

namespace pagemade {

namespace {

/* Old -> new along one axis: straight lines between matching guides, and
 * a plain shift past the first and last (the pasteboard keeps its offset). */
struct AxisMap {
    std::vector<std::pair<float, float>> pts;   // (old, new), old increasing

    void add(float from, float to) {
        if (pts.empty() || from > pts.back().first + 1e-3f)
            pts.push_back({from, to});
    }
    float operator()(float v) const {
        if (pts.empty())
            return v;
        if (v <= pts.front().first)
            return v - pts.front().first + pts.front().second;
        for (size_t i = 1; i < pts.size(); ++i)
            if (v <= pts[i].first) {
                const auto &a = pts[i - 1], &b = pts[i];
                const float t = (v - a.first) / (b.first - a.first);
                return a.second + t * (b.second - a.second);
            }
        return v - pts.back().first + pts.back().second;
    }
};

/* The column edges of a page, left to right, inside its margins. */
std::vector<float> column_edges(const PageSetup &s, size_t page) {
    float left = 0.f, right = 0.f;
    page_side_margins(s, page, left, right);
    const int n = std::max(1, s.columns);
    const float live = std::max(1.f, s.width - left - right);
    const float gutter = n > 1 ? std::min(s.gutter, live / (float) (n - 1) * 0.5f) : 0.f;
    const float col = (live - gutter * (float) (n - 1)) / (float) n;
    std::vector<float> e;
    for (int k = 0; k < n; ++k) {
        e.push_back(left + (float) k * (col + gutter));
        e.push_back(left + (float) k * (col + gutter) + col);
    }
    return e;
}

void page_maps(const PageSetup &from, const PageSetup &to, size_t page, AxisMap &mx, AxisMap &my) {
    mx.add(0.f, 0.f);
    const std::vector<float> a = column_edges(from, page), b = column_edges(to, page);
    if (a.size() == b.size()) {
        for (size_t i = 0; i < a.size(); ++i)
            mx.add(a[i], b[i]);
    } else {
        /* Different column counts: the margins still match */
        mx.add(a.front(), b.front());
        mx.add(a.back(), b.back());
    }
    mx.add(from.width, to.width);

    my.add(0.f, 0.f);
    my.add(from.margin_top, to.margin_top);
    my.add(from.height - from.margin_bottom, to.height - to.margin_bottom);
    my.add(from.height, to.height);
}

/* Items that move as one: a group, or a single item. */
std::vector<std::vector<size_t>> units(const Page &p) {
    std::vector<std::vector<size_t>> out;
    std::map<uint32_t, size_t> group;
    for (size_t i = 0; i < p.items.size(); ++i) {
        const uint32_t g = p.items[i].root_group();   // a group inside another moves with it
        if (g && group.count(g)) {
            out[group[g]].push_back(i);
            continue;
        }
        if (g)
            group[g] = out.size();
        out.push_back({i});
    }
    return out;
}

/* Place a unit's items in the box `to`, from `from`, stretched by sx and
 * sy along the page axes: as a group is resized. Turned items keep their
 * angle. */
void refit(Page &p, const std::vector<size_t> &unit, const Bounds &from, float nx0, float ny0,
           float sx, float sy, bool scale_strokes) {
    auto stretch = [&](Point v) {
        const float len = std::hypot(v.x, v.y);
        return len > 0.f ? std::hypot(v.x * sx, v.y * sy) / len : 1.f;
    };
    for (size_t i : unit) {
        Item &it = p.items[i];
        const Item o = it;
        it.w = o.w * stretch(o.xf.apply_vector({1.f, 0.f}));
        it.h = o.h * stretch(o.xf.apply_vector({0.f, 1.f}));
        const Point origin = o.xf.apply({0.f, 0.f});
        it.xf.e = nx0 + (origin.x - from.x0) * sx;
        it.xf.f = ny0 + (origin.y - from.y0) * sy;
        if (const PlacedImage *im = o.image())
            it.content = scale_placement(*im, o.w, o.h, it.w, it.h);
        if (const PlacedVector *pv = o.vector())
            it.content = scale_placement(*pv, o.w, o.h, it.w, it.h);
        if (scale_strokes) {
            const float k = std::sqrt(sx * sy);
            if (Shape *sh = it.shape()) {
                sh->stroke.weight *= k;
                sh->corner_radius *= k;
            }
            if (PlacedImage *im = it.image())
                im->stroke.weight *= k;
            if (PlacedVector *pv = it.vector())
                pv->stroke.weight *= k;
        }
    }
}

bool has_picture(const Page &p, const std::vector<size_t> &unit) {
    for (size_t i : unit)
        if (p.items[i].image() || p.items[i].vector())
            return true;
    return false;
}

void map_guides(std::vector<Guide> &gs, const AxisMap &mx, const AxisMap &my) {
    for (Guide &g : gs)
        g.pos = g.vertical ? mx(g.pos) : my(g.pos);
}

/* ---- Automagical -------------------------------------------------------- */

constexpr float kCluster = 2.f;          // edges this close are one line
constexpr float kSnapZone = 3.f;         // a line this close to a guide is on it
constexpr float kMaxGutter = 36.f;       // a wider gap between blocks is open space
constexpr float kOnGuide = 0.5f;         // a gutter's edge this close is on a guide

bool turned(const Transform &t) { return std::fabs(t.b) > 1e-4f || std::fabs(t.c) > 1e-4f; }

/* An edge line of one axis: the old positions it gathers, where it lands. */
struct Line {
    float lo = 0, hi = 0, rep = 0;       // old extent and its one position
    bool  pinned = false;
    float to = 0;                        // new position
};

/* An axis's old -> new map: the lines (an edge on one maps to it exactly)
 * and straight stretches between them. */
struct MagicAxis {
    std::vector<Line> lines;             // by rep, increasing
    AxisMap between;

    float operator()(float v) const {
        for (const Line &l : lines)
            if (v >= l.lo - 1e-3f && v <= l.hi + 1e-3f)
                return l.to;
        return between(v);
    }
};

struct Box { float x0, y0, x1, y1; };

/* One axis's map. `edges` are the blocks' edges along it; `anchors` the
 * old -> new guides (`always` ones are lines even without an edge on them);
 * `gutters` the old gaps that keep their width. */
struct Anchor { float from, to; bool always; };

MagicAxis solve_axis(std::vector<float> edges, const std::vector<Anchor> &anchors,
                     const std::vector<std::pair<float, float>> &gutters, bool fixed_gutters) {
    MagicAxis m;
    std::sort(edges.begin(), edges.end());
    std::vector<Line> lines;
    for (float e : edges) {
        if (!lines.empty() && e - lines.back().lo <= kCluster) {
            lines.back().hi = e;
            continue;
        }
        Line l;
        l.lo = l.hi = e;
        lines.push_back(l);
    }
    for (Line &l : lines) {
        l.rep = (l.lo + l.hi) * 0.5f;
        /* On a guide: it goes where the guide goes */
        /* A gutter's edge near a margin or column guide is there by chance
         * unless it is right on it: the gutter wins */
        bool gutter_edge = false;
        for (const auto &g : gutters)
            for (float e : {g.first, g.second})
                if (e >= l.lo - 1e-3f && e <= l.hi + 1e-3f)
                    gutter_edge = true;
        float best = kSnapZone;
        const float at = l.rep;
        for (const Anchor &a : anchors) {
            const float d = std::fabs(a.from - at);
            if (gutter_edge && !a.always && d > kOnGuide)
                continue;
            if (d <= best) {
                best = d;
                l.pinned = true;
                l.rep = a.from;
                l.to = a.to;
            }
        }
    }
    for (const Anchor &a : anchors) {
        if (!a.always)
            continue;
        bool have = false;
        for (const Line &l : lines)
            if (l.pinned && std::fabs(l.rep - a.from) < 1e-3f)
                have = true;
        if (have)
            continue;
        Line l;
        l.lo = l.hi = l.rep = a.from;
        l.pinned = true;
        l.to = a.to;
        lines.push_back(l);
    }
    std::sort(lines.begin(), lines.end(), [](const Line &a, const Line &b) { return a.rep < b.rep; });

    /* Where a gap falls, by the lines' positions */
    auto rep_of = [&](float v) {
        for (const Line &l : lines)
            if (v >= l.lo - 1e-3f && v <= l.hi + 1e-3f)
                return l.rep;
        return v;
    };
    std::vector<std::pair<float, float>> rigid;
    if (fixed_gutters)
        for (const auto &g : gutters)
            rigid.push_back({rep_of(g.first), rep_of(g.second)});
    auto is_rigid = [&](float a, float b) {
        for (const auto &r : rigid)
            if (a >= r.first - 1e-3f && b <= r.second + 1e-3f)
                return true;
        return false;
    };

    /* Between each two pinned lines: gutters keep their width, the rest
     * shares what is left evenly. Too little left: all of it stretches. */
    std::vector<size_t> pins;
    for (size_t i = 0; i < lines.size(); ++i)
        if (lines[i].pinned)
            pins.push_back(i);
    if (pins.empty()) {
        for (Line &l : lines)
            l.to = l.rep;
    } else {
        for (size_t k = 0; k + 1 < pins.size(); ++k) {
            const size_t p = pins[k], q = pins[k + 1];
            float rigid_len = 0.f, elastic = 0.f;
            for (size_t i = p; i < q; ++i) {
                const float len = lines[i + 1].rep - lines[i].rep;
                (is_rigid(lines[i].rep, lines[i + 1].rep) ? rigid_len : elastic) += len;
            }
            const float span = lines[q].to - lines[p].to;
            const float old_span = lines[q].rep - lines[p].rep;
            float ke = 1.f, kr = 1.f;
            if (elastic > 1e-3f && span - rigid_len > 0.25f * elastic * (span / std::max(old_span, 1e-3f))) {
                ke = (span - rigid_len) / elastic;
            } else {
                ke = kr = old_span > 1e-3f ? span / old_span : 1.f;
            }
            float at = lines[p].to;
            for (size_t i = p; i < q; ++i) {
                const float len = lines[i + 1].rep - lines[i].rep;
                at += len * (is_rigid(lines[i].rep, lines[i + 1].rep) ? kr : ke);
                if (i + 1 < q)
                    lines[i + 1].to = at;
            }
        }
        /* Past the outermost pinned lines: a plain shift */
        for (size_t i = 0; i < pins.front(); ++i)
            lines[i].to = lines[i].rep - lines[pins.front()].rep + lines[pins.front()].to;
        for (size_t i = pins.back() + 1; i < lines.size(); ++i)
            lines[i].to = lines[i].rep - lines[pins.back()].rep + lines[pins.back()].to;
    }
    for (const Line &l : lines)
        m.between.add(l.rep, l.to);
    m.lines = std::move(lines);
    return m;
}

/* The gaps between facing blocks along x (`horizontal`) or y: nothing
 * between them, overlapping across, no wider than kMaxGutter. */
std::vector<std::pair<float, float>> find_gutters(const std::vector<Box> &boxes, bool horizontal) {
    auto a0 = [&](const Box &b) { return horizontal ? b.x0 : b.y0; };
    auto a1 = [&](const Box &b) { return horizontal ? b.x1 : b.y1; };
    auto c0 = [&](const Box &b) { return horizontal ? b.y0 : b.x0; };
    auto c1 = [&](const Box &b) { return horizontal ? b.y1 : b.x1; };
    std::vector<std::pair<float, float>> out;
    for (const Box &a : boxes)
        for (const Box &b : boxes) {
            const float g0 = a1(a), g1 = a0(b);
            if (!(g1 - g0 > 0.5f && g1 - g0 <= kMaxGutter))
                continue;
            const float lo = std::max(c0(a), c0(b)), hi = std::min(c1(a), c1(b));
            if (hi - lo < 1.f)
                continue;                // not facing each other
            bool blocked = false;
            for (const Box &c : boxes) {
                const bool edge_inside = (a0(c) > g0 + kCluster && a0(c) < g1 - kCluster) ||
                                         (a1(c) > g0 + kCluster && a1(c) < g1 - kCluster);
                if (edge_inside && std::min(hi, c1(c)) - std::max(lo, c0(c)) > 1.f) {
                    blocked = true;
                    break;
                }
            }
            if (!blocked)
                out.push_back({g0, g1});
        }
    return out;
}

/* A picture or drawing in a frame going from ow x oh to nw x nh: one that
 * filled the frame fills it again (scaled by the larger stretch); one
 * inside it stays whole (the smaller). About the frame's middle, never
 * squished. */
template <typename P>
P refill(P p, float ow, float oh, float nw, float nh) {
    if (ow == 0.f || oh == 0.f)
        return p;
    const float t = 0.01f;
    const float fx0 = std::min(0.f, ow), fx1 = std::max(0.f, ow);
    const float fy0 = std::min(0.f, oh), fy1 = std::max(0.f, oh);
    const bool covers = std::min(p.x, p.x + p.w) <= fx0 + t && std::max(p.x, p.x + p.w) >= fx1 - t &&
                        std::min(p.y, p.y + p.h) <= fy0 + t && std::max(p.y, p.y + p.h) >= fy1 - t;
    const float sx = nw / ow, sy = nh / oh;
    const float k = covers ? std::max(sx, sy) : std::min(sx, sy);
    p.x = nw * 0.5f + (p.x - ow * 0.5f) * k;
    p.y = nh * 0.5f + (p.y - oh * 0.5f) * k;
    p.w *= k;
    p.h *= k;
    return p;
}

void place_item(Item &it, const MagicAxis &mx, const MagicAxis &my) {
    const Item o = it;
    if (turned(o.xf)) {
        /* Its middle follows; it keeps its angle and proportions */
        const Bounds b = item_bounds(o);
        const float bw = b.x1 - b.x0, bh = b.y1 - b.y0;
        const float sx = bw > 0.01f ? (mx(b.x1) - mx(b.x0)) / bw : 1.f;
        const float sy = bh > 0.01f ? (my(b.y1) - my(b.y0)) / bh : 1.f;
        const float s = bw > 0.01f && bh > 0.01f ? std::sqrt(std::max(0.f, sx * sy))
                        : bw > 0.01f ? sx : sy;
        const Point c = o.xf.apply({o.w * 0.5f, o.h * 0.5f});
        const Point nc{mx(c.x), my(c.y)};
        it.w = o.w * s;
        it.h = o.h * s;
        const Point v = o.xf.apply_vector({it.w * 0.5f, it.h * 0.5f});
        it.xf.e = nc.x - v.x;
        it.xf.f = nc.y - v.y;
        if (const PlacedImage *im = o.image())
            it.content = scale_placement(*im, o.w, o.h, it.w, it.h);
        if (const PlacedVector *pv = o.vector())
            it.content = scale_placement(*pv, o.w, o.h, it.w, it.h);
        return;
    }
    /* Square to the page: its box goes where its edges go */
    const float spanx = o.xf.a * o.w, spany = o.xf.d * o.h;    // signed
    const float x0 = o.xf.e + std::min(0.f, spanx), x1 = o.xf.e + std::max(0.f, spanx);
    const float y0 = o.xf.f + std::min(0.f, spany), y1 = o.xf.f + std::max(0.f, spany);
    const float nx0 = mx(x0), nx1 = std::max(nx0, mx(x1));
    const float ny0 = my(y0), ny1 = std::max(ny0, my(y1));
    if (x1 - x0 > 0.01f)
        it.w = o.w * (nx1 - nx0) / (x1 - x0);
    if (y1 - y0 > 0.01f)
        it.h = o.h * (ny1 - ny0) / (y1 - y0);
    it.xf.e = spanx >= 0.f ? nx0 : nx1;
    it.xf.f = spany >= 0.f ? ny0 : ny1;
    if (x1 - x0 <= 0.01f)
        it.xf.e = mx(o.xf.e);            // a vertical rule: just its place
    if (y1 - y0 <= 0.01f)
        it.xf.f = my(o.xf.f);
    if (const PlacedImage *im = o.image())
        it.content = refill(*im, o.w, o.h, it.w, it.h);
    if (const PlacedVector *pv = o.vector())
        it.content = refill(*pv, o.w, o.h, it.w, it.h);
}

void automagical_page(Page &p, const PageSetup &from, const PageSetup &to, size_t pi,
                      const SetupAdjustOptions &opt, MagicAxis &mx, MagicAxis &my) {
    std::vector<Box> boxes;
    std::vector<float> ex, ey;
    for (const Item &it : p.items) {
        if (turned(it.xf))
            continue;                    // its edges aren't the layout's
        const Bounds b = item_bounds(it);
        if (b.empty())
            continue;
        boxes.push_back({b.x0, b.y0, b.x1, b.y1});
        ex.push_back(b.x0);
        ex.push_back(b.x1);
        ey.push_back(b.y0);
        ey.push_back(b.y1);
    }
    std::vector<Anchor> ax, ay;
    const bool bleed = from.bleed > kSnapZone;
    if (bleed) {
        ax.push_back({-from.bleed, -to.bleed, true});
        ax.push_back({from.width + from.bleed, to.width + to.bleed, true});
        ay.push_back({-from.bleed, -to.bleed, true});
        ay.push_back({from.height + from.bleed, to.height + to.bleed, true});
    }
    ax.push_back({0.f, 0.f, true});
    ax.push_back({from.width, to.width, true});
    ay.push_back({0.f, 0.f, true});
    ay.push_back({from.height, to.height, true});
    const std::vector<float> a = column_edges(from, pi), b = column_edges(to, pi);
    if (a.size() == b.size()) {
        for (size_t i = 0; i < a.size(); ++i)
            ax.push_back({a[i], b[i], false});
    } else {
        ax.push_back({a.front(), b.front(), false});
        ax.push_back({a.back(), b.back(), false});
    }
    ay.push_back({from.margin_top, to.margin_top, false});
    ay.push_back({from.height - from.margin_bottom, to.height - to.margin_bottom, false});

    const std::vector<std::pair<float, float>> gx = find_gutters(boxes, true);
    const std::vector<std::pair<float, float>> gy = find_gutters(boxes, false);
    mx = solve_axis(ex, ax, gx, opt.fixed_gutters);
    my = solve_axis(ey, ay, gy, opt.fixed_gutters);
    for (Item &it : p.items)
        place_item(it, mx, my);
}

void map_guides(std::vector<Guide> &gs, const MagicAxis &mx, const MagicAxis &my) {
    for (Guide &g : gs)
        g.pos = g.vertical ? mx(g.pos) : my(g.pos);
}

} // namespace

void scale_char_style(CharStyle &cs, float s) {
    cs.size *= s;
    if (cs.leading > 0.f)
        cs.leading *= s;
    cs.baseline_shift *= s;
}

void scale_para_style(ParaStyle &ps, float s) {
    ps.left_indent *= s;
    ps.right_indent *= s;
    ps.first_indent *= s;
    ps.last_indent *= s;
    ps.space_before *= s;
    ps.space_after *= s;
    ps.extra_spacing *= s;
    for (TabStop &t : ps.tabs)
        t.pos *= s;
    ps.default_tab *= s;
    ps.hyphen_zone *= s;
}

void change_setup(PageDoc &doc, const PageSetup &to, SetupAdjust how,
                  const SetupAdjustOptions &opt) {
    const PageSetup from = doc.setup;
    doc.setup = to;
    if (how == SetupAdjust::Leave)
        return;

    if (how == SetupAdjust::Scale) {
        const float s = std::min(to.width / std::max(1.f, from.width),
                                 to.height / std::max(1.f, from.height));
        const float cx = (to.width - from.width * s) * 0.5f;
        const float cy = (to.height - from.height * s) * 0.5f;
        AxisMap mx, my;
        mx.add(0.f, cx);
        mx.add(from.width, cx + from.width * s);
        my.add(0.f, cy);
        my.add(from.height, cy + from.height * s);
        /* The old page's corner goes to (cx, cy); everything scales from it */
        Bounds old_page;
        old_page.add(Point{0.f, 0.f});
        old_page.add(Point{from.width, from.height});
        auto scale_page = [&](Page &p) {
            std::vector<size_t> all(p.items.size());
            for (size_t i = 0; i < all.size(); ++i)
                all[i] = i;
            refit(p, all, old_page, cx, cy, s, s, true);
            map_guides(p.guides, mx, my);
        };
        for (Page &p : doc.pages)
            scale_page(p);
        for (MasterPage &m : doc.masters)    // the masters' pages scale alike
            for (Page &p : m.pages)
                scale_page(p);
        map_guides(doc.guides, mx, my);
        /* The type, everywhere it is set or defined */
        for (StoryEntry &se : doc.stories)
            for (Paragraph &para : se.story.paragraphs) {
                scale_para_style(para.style, s);
                for (Run &r : para.runs)
                    scale_char_style(r.style, s);
            }
        for (StyleDef &d : doc.styles) {
            scale_para_style(d.para, s);
            scale_char_style(d.type, s);
        }
        for (CharStyleDef &d : doc.char_styles)
            scale_char_style(d.type, s);
        return;
    }

    /* Adjust: page by page, as the margins of facing pages differ. A
     * master's pages adjust as a right-hand page (single) or as the two
     * sides of a spread, unless it keeps margins of its own. */
    struct Target {
        Page *page;
        size_t index;                    // its place, for the facing side
        bool doc_page;
    };
    std::vector<Target> targets;
    for (size_t pi = 0; pi < doc.pages.size(); ++pi)
        targets.push_back({&doc.pages[pi], pi, true});
    for (MasterPage &m : doc.masters)
        if (!m.own_margins)
            for (size_t side = 0; side < m.pages.size(); ++side)
                targets.push_back({&m.pages[side], m.spread() ? side + 1 : 0, false});
    for (const Target &t : targets) {
        Page &p = *t.page;
        const size_t pi = t.index;
        if (how == SetupAdjust::Automagical) {
            MagicAxis mx, my;
            automagical_page(p, from, to, pi, opt, mx, my);
            if (pi == 0 && t.doc_page)
                map_guides(doc.guides, mx, my);
            map_guides(p.guides, mx, my);
            continue;
        }
        AxisMap mx, my;
        page_maps(from, to, pi, mx, my);
        for (const std::vector<size_t> &unit : units(p)) {
            Bounds b;
            for (size_t i : unit)
                b.add(item_bounds(p.items[i]));
            if (b.empty())
                continue;
            const float nx0 = mx(b.x0), nx1 = mx(b.x1), ny0 = my(b.y0), ny1 = my(b.y1);
            float sx = b.x1 - b.x0 > 0.01f ? (nx1 - nx0) / (b.x1 - b.x0) : 1.f;
            float sy = b.y1 - b.y0 > 0.01f ? (ny1 - ny0) / (b.y1 - b.y0) : 1.f;
            if (has_picture(p, unit))
                sy = sx;                 // a picture keeps its proportions
            refit(p, unit, b, nx0, ny0, sx, sy, false);
        }
        if (pi == 0 && t.doc_page)
            map_guides(doc.guides, mx, my);
        map_guides(p.guides, mx, my);
    }
}

} // namespace pagemade
