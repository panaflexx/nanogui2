/*
 * pagemade/page.cpp — see page.h.
 */
#include "page.h"

#include <algorithm>
#include <cstdio>
#include <map>
#include <set>
#include <cmath>
#include <cstdlib>

namespace pagemade {

/* ---- Transform ---------------------------------------------------------- */

Transform Transform::rotate(float r) {
    const float cs = std::cos(r), sn = std::sin(r);
    return {cs, sn, -sn, cs, 0, 0};
}

Transform Transform::rotate_about(const Transform &t, Point c, float r) {
    return translate(c.x, c.y) * rotate(r) * translate(-c.x, -c.y) * t;
}

Transform Transform::operator*(const Transform &o) const {
    return {a * o.a + c * o.b,     b * o.a + d * o.b,
            a * o.c + c * o.d,     b * o.c + d * o.d,
            a * o.e + c * o.f + e, b * o.e + d * o.f + f};
}

Transform Transform::inverse() const {
    const float det = a * d - b * c;
    if (std::fabs(det) < 1e-12f)
        return {};
    const float id = 1.f / det;
    return {d * id, -b * id, -c * id, a * id,
            (c * f - d * e) * id, (b * e - a * f) * id};
}

float Transform::rotation() const {
    return std::atan2(b, a);
}

/* ---- Swatches ----------------------------------------------------------- */

Gradient default_gradient(const Paint &from) {
    Gradient g;
    g.kind = Gradient::Kind::Linear;
    GradientPoint a, b;
    a.paint = from.none() ? Paint{kBlack, 100.f} : from;
    a.pos = 0.f;
    b.paint = {kPaper, 100.f};
    b.pos = 100.f;
    g.points = {a, b};
    return g;
}

Color cmyk_to_rgb(const Cmyk &cmyk) {
    const float c = std::clamp(cmyk.c, 0.f, 100.f) * 0.01f;
    const float m = std::clamp(cmyk.m, 0.f, 100.f) * 0.01f;
    const float y = std::clamp(cmyk.y, 0.f, 100.f) * 0.01f;
    const float k = std::clamp(cmyk.k, 0.f, 100.f) * 0.01f;
    return {(1 - c) * (1 - k), (1 - m) * (1 - k), (1 - y) * (1 - k), 1};
}

Cmyk rgb_to_cmyk(const Color &rgb) {
    const float k = 1 - std::max({rgb.r, rgb.g, rgb.b});
    if (k >= 1 - 1e-6f)
        return {0, 0, 0, 100};
    const float inv = 1.f / (1 - k);
    return {(1 - rgb.r - k) * inv * 100.f, (1 - rgb.g - k) * inv * 100.f,
            (1 - rgb.b - k) * inv * 100.f, k * 100.f};
}

std::string cmyk_text(const Cmyk &cmyk) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "C=%d M=%d Y=%d K=%d", (int) std::lround(cmyk.c),
                  (int) std::lround(cmyk.m), (int) std::lround(cmyk.y), (int) std::lround(cmyk.k));
    return buf;
}

std::vector<Swatch> default_swatches() {
    auto process = [](SwatchId id, const char *name, float c, float m, float y, float k) {
        Swatch s;
        s.id = id;
        s.name = name;
        s.cmyk = {c, m, y, k};
        s.rgb = cmyk_to_rgb(s.cmyk);
        return s;
    };
    return {
        {kPaper,        "[Paper]",        {1, 1, 1, 1}, {0, 0, 0, 0}},
        {kBlack,        "[Black]",        {0, 0, 0, 1}, {0, 0, 0, 100}},
        {kRegistration, "[Registration]", {0, 0, 0, 1}, {100, 100, 100, 100}},
        process(4, "Blue", 100, 100, 0, 0),
        process(5, "Cyan", 100, 0, 0, 0),
        process(6, "Green", 100, 0, 100, 0),
        process(7, "Magenta", 0, 100, 0, 0),
        process(8, "Red", 0, 100, 100, 0),
        process(9, "Yellow", 0, 0, 100, 0),
    };
}

/* ---- Paragraph styles --------------------------------------------------- */

std::vector<StyleDef> default_styles() {
    auto def = [](const char *name, const char *family, float size, float leading,
                  auto &&para, bool bold = false, bool italic = false) {
        StyleDef d;
        d.name = name;
        d.para.name = name;
        para(d.para);
        d.type.family = family;
        d.type.size = size;
        d.type.leading = leading;
        d.type.bold = bold;
        d.type.italic = italic;
        return d;
    };
    return {
        def("Normal", "Serif", 12, 0, [](ParaStyle &) {}),
        /* Body text keeps two lines together at a block break; headings
         * stay with what follows them. */
        def("Body text", "Serif", 10.5f, 13, [](ParaStyle &p) {
            p.align = Align::Justify;
            p.first_indent = 12;
            p.orphans = p.widows = 2;
        }),
        def("Body first", "Serif", 10.5f, 13, [](ParaStyle &p) {
            p.align = Align::Justify;
            p.orphans = p.widows = 2;
        }),
        def("Drop cap", "Serif", 10.5f, 13, [](ParaStyle &p) {
            p.align = Align::Justify;
            p.drop_lines = 3;
            p.orphans = p.widows = 2;
        }),
        def("Headline", "Display", 34, 36, [](ParaStyle &p) {
            p.align = Align::Center;
            p.space_after = 6;
            p.hyphenate = false;
            p.keep_with_next = p.keep_together = true;
        }, true),
        def("Subhead 1", "Sans", 14, 17, [](ParaStyle &p) {
            p.space_before = 12;
            p.space_after = 3;
            p.hyphenate = false;
            p.keep_with_next = p.keep_together = true;
        }, true),
        def("Subhead 2", "Sans", 11, 13, [](ParaStyle &p) {
            p.space_before = 9;
            p.space_after = 2;
            p.hyphenate = false;
            p.keep_with_next = p.keep_together = true;
        }, true),
        def("Caption", "Sans", 8.5f, 10.5f, [](ParaStyle &p) { p.space_before = 4; }, false, true),
        /* A table of contents line: "Entry<Tab>page", the page number on the
         * block's right side at any width, dots leading to it. A long entry
         * wraps with a hanging indent. */
        def("Contents", "Serif", 10.5f, 14, [](ParaStyle &p) {
            p.tabs = {{0, TabAlign::Right, ".", true}};
            p.left_indent = 12;
            p.first_indent = -12;
            p.space_after = 2;
            p.hyphenate = false;
        }),
        def("Bulleted list", "Serif", 10.5f, 13, [](ParaStyle &p) {
            p.left_indent = 18;
            p.first_indent = -18;
            p.space_after = 3;
            p.list = ListKind::Bullet;
        }),
        def("Numbered list", "Serif", 10.5f, 13, [](ParaStyle &p) {
            p.left_indent = 18;
            p.first_indent = -18;
            p.space_after = 3;
            p.list = ListKind::Number;
        }),
        def("Hanging indent", "Serif", 10.5f, 13, [](ParaStyle &p) {
            p.left_indent = 18;
            p.first_indent = -18;
            p.space_after = 4;
        }),
        def("Pull quote", "Serif", 16, 20, [](ParaStyle &p) {
            p.align = Align::Center;
            p.left_indent = p.right_indent = 18;
            p.space_before = p.space_after = 12;
            p.hyphenate = false;
        }, false, true),
        def("Byline", "Sans", 8.5f, 0, [](ParaStyle &p) {
            p.align = Align::Center;
            p.space_before = 12;
        }, true),
    };
}

/* ---- Character styles ------------------------------------------------------ */

const char *char_field_name(int bit) {
    static const char *names[] = {"family", "face", "bold", "italic", "size", "leading",
                                  "color", "underline", "strike", "caps", "tracking",
                                  "hscale", "baseline", "kerning", "ligatures", "no_break"};
    return bit >= 0 && bit < (int) (sizeof names / sizeof names[0]) ? names[bit] : "";
}

std::vector<CharStyleDef> default_char_styles() {
    CharStyleDef em{"Emphasis", {}, kCharItalic};
    em.type.italic = true;
    CharStyleDef strong{"Strong", {}, kCharBold};
    strong.type.bold = true;
    CharStyleDef sc{"Small caps", {}, kCharCaps | kCharTracking};
    sc.type.caps = Caps::Small;
    sc.type.tracking = 20;
    CharStyleDef accent{"Accent", {}, kCharColor | kCharBold};
    accent.type.swatch = 8;                // Red
    accent.type.bold = true;
    for (CharStyleDef *d : {&em, &strong, &sc, &accent})
        d->type.char_style = d->name;
    return {em, strong, sc, accent};
}

void apply_char_style(CharStyle &cs, const CharStyleDef &def) {
    const CharStyle &t = def.type;
    const uint32_t f = def.fields;
    if (f & kCharFamily) cs.family = t.family;
    if (f & kCharFace) cs.face = t.face;
    else if (f & (kCharBold | kCharItalic)) cs.face.clear();
    if (f & kCharBold) cs.bold = t.bold;
    if (f & kCharItalic) cs.italic = t.italic;
    if (f & kCharSize) cs.size = t.size;
    if (f & kCharLeading) cs.leading = t.leading;
    if (f & kCharColor) {
        cs.color = t.color;
        cs.swatch = t.swatch;
        cs.tint = t.tint;
    }
    if (f & kCharUnderline) cs.underline = t.underline;
    if (f & kCharStrike) cs.strike = t.strike;
    if (f & kCharCaps) cs.caps = t.caps;
    if (f & kCharTracking) cs.tracking = t.tracking;
    if (f & kCharHScale) cs.hscale = t.hscale;
    if (f & kCharBaseline) cs.baseline_shift = t.baseline_shift;
    if (f & kCharKerning) cs.kerning = t.kerning;
    if (f & kCharLigatures) cs.ligatures = t.ligatures;
    if (f & kCharNoBreak) cs.no_break = t.no_break;
    cs.char_style = def.name;
}

namespace {

/* The fields in which two styles differ. */
uint32_t char_differences(const CharStyle &a, const CharStyle &b) {
    uint32_t d = 0;
    if (a.family != b.family) d |= kCharFamily;
    if (a.face != b.face) d |= kCharFace;
    if (a.bold != b.bold) d |= kCharBold;
    if (a.italic != b.italic) d |= kCharItalic;
    if (a.size != b.size) d |= kCharSize;
    if (a.leading != b.leading) d |= kCharLeading;
    if (!(a.color == b.color) || a.swatch != b.swatch || a.tint != b.tint) d |= kCharColor;
    if (a.underline != b.underline) d |= kCharUnderline;
    if (a.strike != b.strike) d |= kCharStrike;
    if (a.caps != b.caps) d |= kCharCaps;
    if (a.tracking != b.tracking) d |= kCharTracking;
    if (a.hscale != b.hscale) d |= kCharHScale;
    if (a.baseline_shift != b.baseline_shift) d |= kCharBaseline;
    if (a.kerning != b.kerning) d |= kCharKerning;
    if (a.ligatures != b.ligatures) d |= kCharLigatures;
    if (a.no_break != b.no_break) d |= kCharNoBreak;
    return d;
}

} // namespace

bool char_style_overridden(const CharStyle &cs, const CharStyleDef &def) {
    /* A face cleared for bold or italic is the style's doing, not an override. */
    uint32_t d = char_differences(cs, def.type) & def.fields;
    if (!(def.fields & kCharFace))
        d &= ~kCharFace;
    return d != 0;
}

CharStyleDef char_style_from(const std::string &name, const CharStyle &cs, const CharStyle &base) {
    CharStyleDef d;
    d.name = name;
    d.type = cs;
    d.type.char_style = name;
    d.fields = char_differences(cs, base);
    if (d.fields == 0)
        d.fields = kCharFamily | kCharFace | kCharBold | kCharItalic | kCharSize | kCharColor;
    return d;
}

const CharStyleDef *PageDoc::find_char_style(const std::string &name) const {
    for (const CharStyleDef &s : char_styles)
        if (s.name == name)
            return &s;
    return nullptr;
}

CharStyleDef *PageDoc::find_char_style(const std::string &name) {
    return const_cast<CharStyleDef *>(static_cast<const PageDoc *>(this)->find_char_style(name));
}

const StyleDef *PageDoc::find_style(const std::string &name) const {
    for (const StyleDef &s : styles)
        if (s.name == name)
            return &s;
    return nullptr;
}

StyleDef *PageDoc::find_style(const std::string &name) {
    return const_cast<StyleDef *>(static_cast<const PageDoc *>(this)->find_style(name));
}

const Run *base_run(const Paragraph &p) {
    const Run *best = nullptr;
    for (const Run &r : p.runs)
        if (!best || r.text.size() > best->text.size())
            best = &r;
    return best;
}

namespace {

bool same_tabs(const std::vector<TabStop> &a, const std::vector<TabStop> &b) {
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].pos != b[i].pos || a[i].align != b[i].align || a[i].leader != b[i].leader ||
            a[i].from_right != b[i].from_right)
            return false;
    return true;
}

/* Everything but the name. */
bool same_format(const ParaStyle &a, const ParaStyle &b) {
    return a.align == b.align && a.left_indent == b.left_indent &&
           a.right_indent == b.right_indent && a.first_indent == b.first_indent &&
           a.last_indent == b.last_indent && a.space_before == b.space_before &&
           a.space_after == b.space_after && a.autoleading == b.autoleading &&
           a.line_spacing == b.line_spacing && a.extra_spacing == b.extra_spacing &&
           a.leading_method == b.leading_method &&
           a.drop_lines == b.drop_lines && a.drop_chars == b.drop_chars &&
           a.drop_scale == b.drop_scale && a.keep_together == b.keep_together &&
           a.keep_with_next == b.keep_with_next && a.start_new_frame == b.start_new_frame &&
           a.orphans == b.orphans && a.widows == b.widows && a.list == b.list &&
           a.bullet == b.bullet && a.number_format == b.number_format &&
           a.number_suffix == b.number_suffix && a.list_start == b.list_start &&
           a.word_min == b.word_min && a.word_desired == b.word_desired &&
           a.word_max == b.word_max && a.letter_min == b.letter_min &&
           a.letter_desired == b.letter_desired && a.letter_max == b.letter_max &&
           same_tabs(a.tabs, b.tabs) && a.default_tab == b.default_tab &&
           a.hyphenate == b.hyphenate && a.hyphen_limit == b.hyphen_limit &&
           a.hyphen_zone == b.hyphen_zone;
}

/* The attributes a style sets on its text. */
bool same_type(const CharStyle &a, const CharStyle &b) {
    return a.family == b.family && a.face == b.face && a.bold == b.bold &&
           a.italic == b.italic && a.caps == b.caps && a.size == b.size &&
           a.leading == b.leading && a.tracking == b.tracking && a.hscale == b.hscale;
}

} // namespace

void apply_style(Paragraph &p, const StyleDef &def, const std::vector<CharStyleDef> &char_styles) {
    p.style = def.para;
    p.style.name = def.name;
    const Run *base = base_run(p);
    const bool base_bold = base ? base->style.bold : false;
    const bool base_italic = base ? base->style.italic : false;
    for (Run &r : p.runs) {
        const bool em_bold = r.style.bold != base_bold;
        const bool em_italic = r.style.italic != base_italic;
        CharStyle &cs = r.style;
        cs.family = def.type.family;
        cs.face = (em_bold || em_italic) ? std::string() : def.type.face;
        cs.bold = def.type.bold != em_bold;
        cs.italic = def.type.italic != em_italic;
        cs.caps = def.type.caps;
        cs.size = def.type.size;
        cs.leading = def.type.leading;
        cs.tracking = def.type.tracking;
        cs.hscale = def.type.hscale;
        /* A run in a character style keeps what that style sets. */
        if (!cs.char_style.empty())
            for (const CharStyleDef &c : char_styles)
                if (c.name == cs.char_style)
                    apply_char_style(cs, c);
    }
}

bool style_overridden(const Paragraph &p, const StyleDef &def) {
    if (!same_format(p.style, def.para))
        return true;
    const Run *base = base_run(p);
    return base && !same_type(base->style, def.type);
}

StyleDef style_from(const std::string &name, const Paragraph &p) {
    StyleDef d;
    d.name = name;
    d.para = p.style;
    d.para.name = name;
    if (const Run *base = base_run(p))
        d.type = base->style;
    /* A style is type, not ornament. */
    d.type.underline = d.type.strike = false;
    d.type.baseline_shift = 0;
    d.type.color = Color();
    d.type.swatch = 0;
    d.type.tint = 100.f;
    d.type.char_style.clear();
    return d;
}

bool same_style(const StyleDef &a, const StyleDef &b) {
    return a.next == b.next && same_format(a.para, b.para) && same_type(a.type, b.type);
}

bool same_char_style(const CharStyleDef &a, const CharStyleDef &b) {
    return a.fields == b.fields && (char_differences(a.type, b.type) & a.fields) == 0;
}

std::string unique_style_name(const std::string &base, const std::vector<std::string> &taken) {
    auto used = [&](const std::string &n) {
        return std::find(taken.begin(), taken.end(), n) != taken.end();
    };
    if (!base.empty() && !used(base))
        return base;
    std::string stem = base.empty() ? std::string("New style") : base;
    /* "Body text 2" counts on from 2 rather than making "Body text 2 2" */
    int n = 2;
    const size_t sp = stem.find_last_of(' ');
    if (sp != std::string::npos && sp + 1 < stem.size() &&
        stem.find_first_not_of("0123456789", sp + 1) == std::string::npos) {
        n = std::atoi(stem.c_str() + sp + 1) + 1;
        stem.erase(sp);
    }
    for (;; ++n) {
        const std::string name = stem + " " + std::to_string(n);
        if (!used(name))
            return name;
    }
}

const Swatch *PageDoc::find_swatch(SwatchId id) const {
    for (const Swatch &s : swatches)
        if (s.id == id)
            return &s;
    return nullptr;
}

Color PageDoc::resolve(const Paint &p) const {
    const Swatch *s = p.none() ? nullptr : find_swatch(p.swatch);
    if (!s)
        return {0, 0, 0, 0};
    /* A tint is a screen of the ink over paper white. */
    const float t = std::clamp(p.tint, 0.f, 100.f) * 0.01f;
    return {1 - (1 - s->rgb.r) * t, 1 - (1 - s->rgb.g) * t, 1 - (1 - s->rgb.b) * t, s->rgb.a};
}

Color PageDoc::text_color(uint32_t swatch, float tint, const Color &rgb) const {
    if (swatch == kNoPaint || !find_swatch(swatch))
        return rgb;
    return resolve(Paint{swatch, tint});
}

SwatchId PageDoc::add_swatch(const std::string &name, Color rgb) {
    SwatchId id = kRegistration;
    for (const Swatch &s : swatches)
        id = std::max(id, s.id);
    Swatch s;
    s.id = id + 1;
    s.name = name;
    s.rgb = rgb;
    s.cmyk = rgb_to_cmyk(rgb);
    swatches.push_back(s);
    return s.id;
}

std::string gradient_auto_name(const Gradient &g, const std::vector<Swatch> &swatches) {
    std::vector<GradientPoint> pts = g.points;
    std::stable_sort(pts.begin(), pts.end(),
                     [](const GradientPoint &a, const GradientPoint &b) { return a.pos < b.pos; });
    std::string out;
    for (const GradientPoint &p : pts) {
        std::string name = "None";
        for (const Swatch &sw : swatches)
            if (sw.id == p.paint.swatch)
                name = sw.name;
        /* "[Paper]" reads as "Paper" */
        if (name.size() > 2 && name.front() == '[' && name.back() == ']')
            name = name.substr(1, name.size() - 2);
        if (p.paint.tint < 99.95f)
            name += " " + std::to_string((int) std::lround(p.paint.tint)) + "%";
        out += (out.empty() ? "" : " ") + name;
    }
    if (g.kind == Gradient::Kind::Radial)
        out += " Radial";
    return out.empty() ? std::string("Gradient") : out;
}

const GradientSwatch *PageDoc::find_gradient(GradientId id) const {
    if (!id)
        return nullptr;
    for (const GradientSwatch &g : gradients)
        if (g.id == id)
            return &g;
    return nullptr;
}

GradientId PageDoc::add_gradient(const std::string &name, Gradient g) {
    GradientId id = 0;
    for (const GradientSwatch &s : gradients)
        id = std::max(id, s.id);
    GradientSwatch s;
    s.id = id + 1;
    s.name = name;
    g.id = s.id;
    s.gradient = std::move(g);
    gradients.push_back(std::move(s));
    return id + 1;
}

void PageDoc::for_each_shape(const std::function<void(Shape &)> &fn) {
    for (Page &p : pages)
        for (Item &it : p.items)
            if (Shape *sh = it.shape())
                fn(*sh);
    for (MasterPage &m : masters)
        for (Page &p : m.pages)
            for (Item &it : p.items)
                if (Shape *sh = it.shape())
                    fn(*sh);
}

void PageDoc::set_gradient(GradientId id, const std::string &name, Gradient g) {
    for (GradientSwatch &s : gradients)
        if (s.id == id) {
            s.name = name;
            g.id = id;
            s.gradient = g;
        }
    sync_gradients();
}

void PageDoc::remove_gradient(GradientId id) {
    gradients.erase(std::remove_if(gradients.begin(), gradients.end(),
                                   [id](const GradientSwatch &s) { return s.id == id; }),
                    gradients.end());
    sync_gradients();
}

void PageDoc::sync_gradients() {
    for_each_shape([this](Shape &sh) {
        if (!sh.gradient.id)
            return;
        if (const GradientSwatch *s = find_gradient(sh.gradient.id))
            sh.gradient = s->gradient;
        else
            sh.gradient.id = 0;          // its name is gone; the look stays
    });
}

/* ---- Lookups ------------------------------------------------------------ */

Item *PageDoc::find_item(ItemId id, size_t *page) {
    return const_cast<Item *>(static_cast<const PageDoc *>(this)->find_item(id, page));
}

const Item *PageDoc::find_item(ItemId id, size_t *page) const {
    for (size_t pi = 0; pi < pages.size(); ++pi)
        for (const Item &it : pages[pi].items)
            if (it.id == id) {
                if (page) *page = pi;
                return &it;
            }
    return nullptr;
}

StoryEntry *PageDoc::find_story(StoryId id) {
    return const_cast<StoryEntry *>(static_cast<const PageDoc *>(this)->find_story(id));
}

const StoryEntry *PageDoc::find_story(StoryId id) const {
    for (const StoryEntry &s : stories)
        if (s.id == id)
            return &s;
    return nullptr;
}

size_t PageDoc::story_index(StoryId id) const {
    for (size_t i = 0; i < stories.size(); ++i)
        if (stories[i].id == id)
            return i;
    return SIZE_MAX;
}

const StoryEntry *PageDoc::story_of(ItemId frame, size_t *thread_index) const {
    for (const StoryEntry &s : stories)
        for (size_t i = 0; i < s.thread.size(); ++i)
            if (s.thread[i] == frame) {
                if (thread_index) *thread_index = i;
                return &s;
            }
    return nullptr;
}

StoryEntry *PageDoc::story_of(ItemId frame, size_t *thread_index) {
    return const_cast<StoryEntry *>(static_cast<const PageDoc *>(this)->story_of(frame, thread_index));
}

std::vector<Frame> PageDoc::thread_frames(const StoryEntry &s) const {
    std::vector<Frame> out;
    for (ItemId id : s.thread) {
        size_t pg = 0;
        const Item *it = find_item(id, &pg);
        Frame f;
        if (it) {
            f.w = it->w;
            f.h = it->h;
            if (const TextFrame *tf = it->text_frame()) {
                /* The composer sees the inset box, still in item space. */
                f.x = tf->inset_left;
                f.y = tf->inset_top;
                f.w = std::max(1.f, it->w - tf->inset_left - tf->inset_right);
                f.h = std::max(1.f, it->h - tf->inset_top - tf->inset_bottom);
                f.valign = tf->valign;
            }
            f.page = (int) pg + 1;
            f.pages = (int) pages.size();
            f.page_label = page_label(pg);
            f.section_name = section_name(pg);
            /* The document's baseline grid, in the frame's item space
             * (exact for upright frames). */
            if (setup.grid_step > 0.f) {
                f.grid_step = setup.grid_step;
                f.grid_origin = setup.grid_start - it->xf.f;
            }
        }
        out.push_back(f);
    }
    return out;
}

/* ---- Edits -------------------------------------------------------------- */

PlacedImage scale_placement(PlacedImage im, float old_w, float old_h, float new_w, float new_h) {
    if (old_w != 0.f) {
        float s = new_w / old_w;
        im.x *= s;
        im.w *= s;
    }
    if (old_h != 0.f) {
        float s = new_h / old_h;
        im.y *= s;
        im.h *= s;
    }
    return im;
}

template <typename P>
static P keep_aspect(P p, float old_w, float old_h, float new_w, float new_h) {
    if (old_w == 0.f || old_h == 0.f)
        return p;
    const float k = std::max(new_w / old_w, new_h / old_h);
    p.x = new_w * 0.5f + (p.x - old_w * 0.5f) * k;
    p.y = new_h * 0.5f + (p.y - old_h * 0.5f) * k;
    p.w *= k;
    p.h *= k;
    return p;
}

PlacedImage scale_placement_keep_aspect(PlacedImage im, float old_w, float old_h, float new_w,
                                        float new_h) {
    return keep_aspect(im, old_w, old_h, new_w, new_h);
}

PlacedVector scale_placement_keep_aspect(PlacedVector v, float old_w, float old_h, float new_w,
                                         float new_h) {
    return keep_aspect(v, old_w, old_h, new_w, new_h);
}

PlacedImage crop_placement(PlacedImage im, float left, float top) {
    im.x -= left;
    im.y -= top;
    return im;
}

PlacedVector scale_placement(PlacedVector v, float old_w, float old_h, float new_w, float new_h) {
    if (old_w != 0.f) {
        float s = new_w / old_w;
        v.x *= s;
        v.w *= s;
    }
    if (old_h != 0.f) {
        float s = new_h / old_h;
        v.y *= s;
        v.h *= s;
    }
    return v;
}

PlacedVector crop_placement(PlacedVector v, float left, float top) {
    v.x -= left;
    v.y -= top;
    return v;
}

const ImageAsset *PageDoc::find_image(uint32_t id) const {
    for (const ImageAsset &a : images)
        if (a.id == id)
            return &a;
    return nullptr;
}

ImageAsset *PageDoc::find_image(uint32_t id) {
    return const_cast<ImageAsset *>(static_cast<const PageDoc *>(this)->find_image(id));
}

uint32_t PageDoc::add_image(ImageAsset asset) {
    if (asset.id == 0)
        asset.id = next_asset++;
    else if (asset.id >= next_asset)
        next_asset = asset.id + 1;
    images.push_back(std::move(asset));
    return images.back().id;
}

bool PageDoc::image_placed(uint32_t id) const {
    bool found = false;
    for_each_page([&](const Page &p) {
        for (const Item &it : p.items)
            if (const PlacedImage *im = it.image())
                found = found || im->asset == id;
    });
    return found;
}

const VectorAsset *PageDoc::find_vector(uint32_t id) const {
    for (const VectorAsset &a : vectors)
        if (a.id == id)
            return &a;
    return nullptr;
}

VectorAsset *PageDoc::find_vector(uint32_t id) {
    return const_cast<VectorAsset *>(static_cast<const PageDoc *>(this)->find_vector(id));
}

uint32_t PageDoc::add_vector(VectorAsset asset) {
    if (asset.id == 0)
        return 0;
    vectors.push_back(std::move(asset));
    return vectors.back().id;
}

bool PageDoc::vector_placed(uint32_t id) const {
    bool found = false;
    for_each_page([&](const Page &p) {
        for (const Item &it : p.items)
            if (const PlacedVector *v = it.vector())
                found = found || v->asset == id;
    });
    return found;
}

bool PageDoc::transfer_item(ItemId id, size_t page) {
    if (page >= pages.size())
        return false;
    for (size_t pi = 0; pi < pages.size(); ++pi) {
        std::vector<Item> &items = pages[pi].items;
        for (size_t i = 0; i < items.size(); ++i) {
            if (items[i].id != id)
                continue;
            if (pi == page)
                return false;
            Item moved = std::move(items[i]);
            items.erase(items.begin() + (long) i);
            if (moved.master_item) {
                /* An overridden copy moved to another page is that page's
                 * own; the page it left doesn't get the master's back */
                pages[pi].master_hidden.push_back(moved.master_item);
                moved.master_item = 0;
                moved.overridden = false;
            }
            pages[page].items.push_back(std::move(moved));
            sort_by_layer();             // the top of its own layer there
            return true;
        }
    }
    return false;
}

ItemId PageDoc::add_item(size_t page, Item item) {
    if (page >= pages.size())
        pages.resize(page + 1);
    item.id = next_id++;
    if (!find_layer(item.layer))
        item.layer = find_layer(active_layer) ? active_layer : layer_of(item);
    /* On top of its own layer: after the last item at or below it */
    std::vector<Item> &items = pages[page].items;
    const size_t li = layer_index(item.layer);
    size_t at = 0;
    for (size_t i = 0; i < items.size(); ++i)
        if (layer_index(layer_of(items[i])) <= li)
            at = i + 1;
    const ItemId id = item.id;
    items.insert(items.begin() + (long) at, std::move(item));
    return id;
}

/* ---- Layers -------------------------------------------------------------- */

const Layer *PageDoc::find_layer(LayerId id) const {
    for (const Layer &l : layers)
        if (l.id == id)
            return &l;
    return nullptr;
}

Layer *PageDoc::find_layer(LayerId id) {
    for (Layer &l : layers)
        if (l.id == id)
            return &l;
    return nullptr;
}

size_t PageDoc::layer_index(LayerId id) const {
    for (size_t i = 0; i < layers.size(); ++i)
        if (layers[i].id == id)
            return i;
    return SIZE_MAX;
}

LayerId PageDoc::layer_of(const Item &it) const {
    if (find_layer(it.layer))
        return it.layer;
    return layers.empty() ? 0 : layers.front().id;
}

bool PageDoc::item_visible(const Item &it) const {
    const Layer *l = find_layer(layer_of(it));
    return !l || l->visible;
}

bool PageDoc::item_editable(const Item &it) const {
    if (linked_editing()) {
        /* Edit Master Here: the master's items on that page, and new ones
         * on the Master layer; nothing else */
        const bool mine = (it.linked && it.master_copy()) ||
                          (!it.master_item && it.id >= linked_first_new &&
                           layer_of(it) == master_layer() && master_layer());
        if (!mine)
            return false;
    } else if (it.master_copy()) {
        return false;                    // the master's until overridden
    }
    const Layer *l = find_layer(layer_of(it));
    return !l || (l->visible && !l->locked);
}

bool PageDoc::active_layer_editable() const {
    const Layer *l = find_layer(active_layer);
    return !l || (l->visible && !l->locked);
}

LayerId PageDoc::add_layer(const std::string &name) {
    if (layers.size() >= kMaxLayers)
        return 0;
    Layer l;
    l.id = next_layer++;
    l.name = name;
    const size_t at = layer_index(active_layer);
    layers.insert(at == SIZE_MAX ? layers.end() : layers.begin() + (long) at + 1, l);
    active_layer = l.id;
    return l.id;
}

bool PageDoc::remove_layer(LayerId id) {
    const size_t i = layer_index(id);
    if (i == SIZE_MAX || layers.size() <= 1)
        return false;
    if (layers[i].master && !masters.empty())
        return false;                    // the masters' items live there
    const LayerId to = layers[i > 0 ? i - 1 : 1].id;
    /* The items go to the top of the layer below (the bottom of the one
     * above), keeping their order */
    for (Page &p : pages)
        for (Item &it : p.items)
            if (layer_of(it) == id)
                it.layer = to;
    layers.erase(layers.begin() + (long) i);
    if (active_layer == id)
        active_layer = to;
    sort_by_layer();
    return true;
}

void PageDoc::move_layer(LayerId id, int dir) {
    const size_t i = layer_index(id);
    if (i == SIZE_MAX || dir == 0)
        return;
    const size_t j = dir > 0 ? i + 1 : i - 1;
    if (dir < 0 && i == 0)
        return;
    if (j >= layers.size())
        return;
    if (layers[i].master || layers[j].master)
        return;                          // the Master layer stays at the bottom
    std::swap(layers[i], layers[j]);
    sort_by_layer();
}

void PageDoc::set_items_layer(const std::vector<ItemId> &ids, LayerId layer) {
    if (!find_layer(layer))
        return;
    for (Page &p : pages) {
        /* Only pages holding a moved item are touched: the split below
         * moves every item out of the page, and a page left half-way
         * keeps moved-from items (empty gradients, paths, groups). */
        if (std::none_of(p.items.begin(), p.items.end(), [&](const Item &it) {
                return std::find(ids.begin(), ids.end(), it.id) != ids.end();
            }))
            continue;
        /* The moved items go on top of their new layer, in their order */
        std::vector<Item> moved, rest;
        for (Item &it : p.items) {
            if (std::find(ids.begin(), ids.end(), it.id) != ids.end()) {
                it.layer = layer;
                moved.push_back(std::move(it));
            } else {
                rest.push_back(std::move(it));
            }
        }
        if (moved.empty())
            continue;
        rest.insert(rest.end(), std::make_move_iterator(moved.begin()),
                    std::make_move_iterator(moved.end()));
        p.items = std::move(rest);
    }
    sort_by_layer();
}

void PageDoc::sort_by_layer() {
    for (Page &p : pages)
        std::stable_sort(p.items.begin(), p.items.end(), [&](const Item &a, const Item &b) {
            return layer_index(layer_of(a)) < layer_index(layer_of(b));
        });
}

void PageDoc::tidy_layers() {
    /* Drop repeated ids and anything past the limit */
    std::vector<Layer> keep;
    for (const Layer &l : layers) {
        bool dup = l.id == 0;
        for (const Layer &k : keep)
            dup = dup || k.id == l.id;
        if (!dup && keep.size() < kMaxLayers)
            keep.push_back(l);
    }
    layers = std::move(keep);
    /* One Master layer, at the bottom */
    bool seen_master = false;
    for (Layer &l : layers) {
        if (l.master && seen_master)
            l.master = false;
        seen_master = seen_master || l.master;
    }
    std::stable_partition(layers.begin(), layers.end(), [](const Layer &l) { return l.master; });
    if (layers.empty() || (layers.size() == 1 && layers[0].master))
        layers.push_back(Layer{0, "Default"});
    for (Layer &l : layers)
        if (l.id == 0) {
            LayerId id = 1;
            while (find_layer(id))
                ++id;
            l.id = id;
        }
    for (const Layer &l : layers)
        next_layer = std::max(next_layer, l.id + 1);
    if (!find_layer(active_layer))
        active_layer = layers.back().id;
    for (Page &p : pages)
        for (Item &it : p.items)
            it.layer = layer_of(it);
    for (MasterPage &m : masters)
        for (Page &p : m.pages)
            for (Item &it : p.items)
                it.layer = layer_of(it);
    sort_by_layer();
}

StoryId PageDoc::add_story(Story story) {
    StoryEntry e;
    e.id = next_id++;
    e.story = std::move(story);
    stories.push_back(std::move(e));
    return stories.back().id;
}

ItemId PageDoc::add_text_frame(size_t page, StoryId story, float w, float h,
                               const Transform &xf, size_t thread_index) {
    Item it;
    it.w = w;
    it.h = h;
    it.xf = xf;
    it.content = TextFrame{};
    ItemId id = add_item(page, std::move(it));
    if (StoryEntry *s = find_story(story)) {
        thread_index = std::min(thread_index, s->thread.size());
        s->thread.insert(s->thread.begin() + (long) thread_index, id);
    }
    return id;
}

void PageDoc::remove_item(ItemId id) {
    for (Page &p : pages)
        for (const Item &it : p.items)
            if (it.id == id && it.master_item &&
                std::find(p.master_hidden.begin(), p.master_hidden.end(), it.master_item) ==
                    p.master_hidden.end())
                p.master_hidden.push_back(it.master_item);
    for (Page &p : pages)
        p.items.erase(std::remove_if(p.items.begin(), p.items.end(),
                                     [&](const Item &it) { return it.id == id; }),
                      p.items.end());
    for (StoryEntry &s : stories)
        s.thread.erase(std::remove(s.thread.begin(), s.thread.end(), id), s.thread.end());
    stories.erase(std::remove_if(stories.begin(), stories.end(),
                                 [](const StoryEntry &s) { return s.thread.empty(); }),
                  stories.end());
}

bool PageDoc::remove_image(uint32_t id) {
    if (image_placed(id))
        return false;
    auto it = std::find_if(images.begin(), images.end(),
                           [&](const ImageAsset &a) { return a.id == id; });
    if (it == images.end())
        return false;
    images.erase(it);
    return true;
}

size_t PageDoc::remove_unused_images() {
    size_t n = 0;
    for (auto it = images.begin(); it != images.end(); ) {
        if (!image_placed(it->id)) {
            it = images.erase(it);
            ++n;
        } else {
            ++it;
        }
    }
    return n;
}

void PageDoc::bring_to_front(ItemId id) {
    for (Page &p : pages) {
        auto it = std::find_if(p.items.begin(), p.items.end(),
                               [&](const Item &i) { return i.id == id; });
        if (it != p.items.end())
            std::rotate(it, it + 1, p.items.end());
    }
    sort_by_layer();                     // the front of its layer
}

void PageDoc::send_to_back(ItemId id) {
    for (Page &p : pages) {
        auto it = std::find_if(p.items.begin(), p.items.end(),
                               [&](const Item &i) { return i.id == id; });
        if (it != p.items.end())
            std::rotate(p.items.begin(), it, it + 1);
    }
    sort_by_layer();                     // the back of its layer
}

void PageDoc::restack(const std::vector<ItemId> &ids, int dir) {
    if (dir == 0)
        return;
    auto selected = [&](ItemId id) {
        return std::find(ids.begin(), ids.end(), id) != ids.end();
    };
    for (Page &p : pages) {
        if (p.items.size() < 2)
            continue;
        if (dir > 0) {
            /* Walk from the front so a selected run swaps once with the
             * item above it and then stays together. */
            for (size_t i = p.items.size() - 1; i-- > 0;)
                if (selected(p.items[i].id) && !selected(p.items[i + 1].id))
                    std::swap(p.items[i], p.items[i + 1]);
        } else {
            for (size_t i = 1; i < p.items.size(); ++i)
                if (selected(p.items[i].id) && !selected(p.items[i - 1].id))
                    std::swap(p.items[i], p.items[i - 1]);
        }
    }
    sort_by_layer();                     // a step never leaves the layer
}

uint32_t PageDoc::group_root(uint32_t group) const {
    if (!group)
        return 0;
    for (const Page &p : pages)
        for (const Item &it : p.items)
            if (it.in_group(group))
                return it.root_group();
    return 0;
}

std::vector<ItemId> PageDoc::group_members(ItemId id) const {
    size_t pg = 0;
    const Item *it = find_item(id, &pg);
    if (!it)
        return {};
    if (it->group == 0)
        return {id};
    const uint32_t root = it->root_group();
    std::vector<ItemId> out;
    for (const Item &o : pages[pg].items)
        if (o.group && o.root_group() == root)
            out.push_back(o.id);
    return out;
}

/* Wrap `members` (whole units) in a new group `gid`: a loose item joins
 * it, a group gets it as the new outermost level. */
static void wrap_in_group(PageDoc &doc, const std::vector<ItemId> &members, uint32_t gid) {
    for (ItemId id : members)
        if (Item *it = doc.find_item(id)) {
            if (!it->group)
                it->group = gid;
            else
                it->outer_groups.push_back(gid);
        }
}

/* The items and whatever they are grouped with, all on one page, in two
 * or more units; empty when they can't be grouped. */
static std::vector<ItemId> group_units(const PageDoc &doc, const std::vector<ItemId> &ids,
                                       size_t &page) {
    page = SIZE_MAX;
    std::vector<ItemId> members;
    std::vector<uint32_t> roots;
    size_t loose = 0;
    for (ItemId id : ids) {
        size_t pg = 0;
        const Item *it = doc.find_item(id, &pg);
        if (!it)
            continue;
        if (page == SIZE_MAX)
            page = pg;
        else if (pg != page)
            return {};
        if (!it->group) {
            if (std::find(members.begin(), members.end(), id) == members.end()) {
                members.push_back(id);
                ++loose;
            }
            continue;
        }
        if (std::find(roots.begin(), roots.end(), it->root_group()) != roots.end())
            continue;
        roots.push_back(it->root_group());
        for (ItemId m : doc.group_members(id))
            members.push_back(m);
    }
    if (loose + roots.size() < 2)
        return {};
    return members;
}

uint32_t PageDoc::group_in_place(const std::vector<ItemId> &ids) {
    size_t page = SIZE_MAX;
    const std::vector<ItemId> members = group_units(*this, ids, page);
    if (members.empty())
        return 0;
    const uint32_t gid = next_id++;
    wrap_in_group(*this, members, gid);
    return gid;
}

uint32_t PageDoc::group_items(const std::vector<ItemId> &ids) {
    size_t page = SIZE_MAX;
    const std::vector<ItemId> members = group_units(*this, ids, page);
    if (members.empty())
        return 0;
    const uint32_t gid = next_id++;
    wrap_in_group(*this, members, gid);
    std::vector<Item> &items = pages[page].items;
    auto in = [&](const Item &it) {
        return std::find(members.begin(), members.end(), it.id) != members.end();
    };
    /* Pull the members together below the topmost one, in stacking order */
    size_t top = 0;
    for (size_t i = 0; i < items.size(); ++i)
        if (in(items[i]))
            top = i;
    std::vector<Item> grouped, rest;
    size_t insert_at = 0;
    for (size_t i = 0; i < items.size(); ++i) {
        if (in(items[i])) {
            grouped.push_back(items[i]);
        } else {
            rest.push_back(items[i]);
            if (i < top)
                insert_at = rest.size();
        }
    }
    /* One group, one layer: the topmost member's */
    const LayerId layer = layer_of(grouped.back());
    for (Item &it : grouped)
        it.layer = layer;
    rest.insert(rest.begin() + (long) insert_at, grouped.begin(), grouped.end());
    items = std::move(rest);
    sort_by_layer();
    return gid;
}

void PageDoc::ungroup_items(const std::vector<ItemId> &ids) {
    std::vector<uint32_t> roots;
    for (ItemId id : ids)
        if (const Item *it = find_item(id); it && it->group)
            if (std::find(roots.begin(), roots.end(), it->root_group()) == roots.end())
                roots.push_back(it->root_group());
    for (Page &p : pages)
        for (Item &it : p.items) {
            if (!it.group || std::find(roots.begin(), roots.end(), it.root_group()) == roots.end())
                continue;
            if (!it.outer_groups.empty())
                it.outer_groups.pop_back();
            else
                it.group = 0;
        }
}

/* Drop group `g` from the item's chain (the level inside it moves up). */
static void leave_group(Item &it, uint32_t g) {
    if (it.group == g) {
        if (it.outer_groups.empty()) {
            it.group = 0;
        } else {
            it.group = it.outer_groups.front();
            it.outer_groups.erase(it.outer_groups.begin());
        }
        return;
    }
    it.outer_groups.erase(std::remove(it.outer_groups.begin(), it.outer_groups.end(), g),
                          it.outer_groups.end());
}

void PageDoc::tidy_groups() {
    /* A chain names each group once, and a group lives on one page (where
     * it is found first): an item elsewhere leaves it, and the groups
     * around it too */
    std::map<uint32_t, size_t> home;
    for (size_t pi = 0; pi < pages.size(); ++pi)
        for (Item &it : pages[pi].items) {
            if (!it.group) {
                it.outer_groups.clear();
                continue;
            }
            std::vector<uint32_t> chain{it.group};
            chain.insert(chain.end(), it.outer_groups.begin(), it.outer_groups.end());
            size_t keep = 0;
            for (; keep < chain.size(); ++keep) {
                const uint32_t g = chain[keep];
                if (!g || std::find(chain.begin(), chain.begin() + (long) keep, g) != chain.begin() + (long) keep)
                    break;                   // a zero or a repeat (a loop): stop there
                auto h = home.find(g);
                if (h == home.end())
                    home[g] = pi;
                else if (h->second != pi)
                    break;
            }
            chain.resize(keep);
            it.group = chain.empty() ? 0 : chain.front();
            it.outer_groups.assign(chain.size() > 1 ? chain.begin() + 1 : chain.end(), chain.end());
        }
    /* A group needs two parts directly inside it: items, or groups. One
     * left (or none) and the group goes; what was in it moves up a level.
     * Repeat, since that can leave the group around it short too. */
    for (int pass = 0; pass < 64; ++pass) {
        /* parts[g]: what sits directly inside g (an item id, or a group
         * id marked with the top bit) */
        std::map<uint32_t, std::set<uint64_t>> parts;
        for (const Page &p : pages)
            for (const Item &it : p.items) {
                if (!it.group)
                    continue;
                parts[it.group].insert(it.id);
                uint32_t inner = it.group;
                for (uint32_t g : it.outer_groups) {
                    parts[g].insert((1ull << 63) | inner);
                    inner = g;
                }
            }
        std::set<uint32_t> short_groups;
        for (const auto &kv : parts)
            if (kv.second.size() < 2)
                short_groups.insert(kv.first);
        if (short_groups.empty())
            break;
        for (Page &p : pages)
            for (Item &it : p.items)
                for (uint32_t g : short_groups)
                    if (it.in_group(g))
                        leave_group(it, g);
    }
}

size_t PageDoc::insert_page(size_t index) {
    end_linked_edit();                   // its page index is about to move
    if (index > pages.size())
        index = pages.size();
    Page page;
    if (!editing_master && find_master(default_master))
        page.master = default_master;
    pages.insert(pages.begin() + (long) index, std::move(page));
    return index;
}

bool PageDoc::remove_page(size_t index) {
    if (index >= pages.size() || pages.size() <= 1)
        return false;
    end_linked_edit();
    std::vector<ItemId> ids;
    for (const Item &it : pages[index].items)
        ids.push_back(it.id);
    for (ItemId id : ids)
        remove_item(id);
    if (index < pages.size())
        pages.erase(pages.begin() + (long) index);
    return true;
}

void PageDoc::move_page(size_t from, size_t to) {
    if (from >= pages.size() || to >= pages.size() || from == to)
        return;
    end_linked_edit();
    if (to > from)
        std::rotate(pages.begin() + (long) from, pages.begin() + (long) from + 1,
                    pages.begin() + (long) to + 1);
    else
        std::rotate(pages.begin() + (long) to, pages.begin() + (long) from,
                    pages.begin() + (long) from + 1);
}

size_t PageDoc::duplicate_pages(size_t first, size_t count) {
    if (first >= pages.size() || count == 0)
        return SIZE_MAX;
    end_linked_edit();
    count = std::min(count, pages.size() - first);
    std::map<ItemId, ItemId> new_id;
    std::map<uint32_t, uint32_t> new_group;
    std::vector<Page> copies;
    for (size_t p = first; p < first + count; ++p) {
        Page copy;                       // a fresh uid
        copy.hidden = pages[p].hidden;
        copy.guides = pages[p].guides;
        copy.master = pages[p].master;   // a section doesn't start again
        /* Master item ids (not page ids): the copy keeps the master items
         * the source let go of, or the next sync would bring them back. */
        copy.master_hidden = pages[p].master_hidden;
        for (const Item &o : pages[p].items) {
            Item it = o;
            it.id = next_id++;
            auto remap_group = [&](uint32_t g) {
                if (!g)
                    return 0u;
                auto found = new_group.find(g);
                if (found == new_group.end())
                    found = new_group.emplace(g, next_id++).first;
                return found->second;
            };
            it.group = remap_group(o.group);
            for (uint32_t &g : it.outer_groups)
                g = remap_group(g);
            new_id[o.id] = it.id;
            copy.items.push_back(std::move(it));
        }
        copies.push_back(std::move(copy));
    }
    const size_t at = first + count;
    pages.insert(pages.begin() + (long) at, std::make_move_iterator(copies.begin()),
                 std::make_move_iterator(copies.end()));
    /* Stories last: add_story may grow `stories` while we read it. */
    const size_t story_count = stories.size();
    for (size_t si = 0; si < story_count; ++si) {
        std::vector<ItemId> thread;
        for (ItemId f : stories[si].thread) {
            auto it = new_id.find(f);
            if (it != new_id.end())
                thread.push_back(it->second);
        }
        if (thread.empty())
            continue;
        Story story = stories[si].story;
        const StoryId sid = add_story(std::move(story));
        if (StoryEntry *e = find_story(sid))
            e->thread = std::move(thread);
    }
    return at;
}

PageDoc new_publication(PageSetup setup, int page_count) {
    PageDoc doc;
    doc.setup = setup;
    if (page_count < 1)
        page_count = 1;
    if (page_count > 999)
        page_count = 999;
    for (int i = 1; i < page_count; ++i)
        doc.insert_page(doc.pages.size());
    return doc;
}

void arrange_pages(const PageSetup &setup, size_t page_count, size_t current,
                   PageView view, std::vector<PageSlot> &slots,
                   float &width, float &height, float gap) {
    slots.clear();
    const float pw = setup.width > 1.f ? setup.width : 1.f;
    const float ph = setup.height > 1.f ? setup.height : 1.f;
    if (page_count == 0) {
        width = pw;
        height = ph;
        return;
    }
    if (current >= page_count)
        current = page_count - 1;

    if (view == PageView::One) {
        slots.push_back({current, 0.f, 0.f});
        width = pw;
        height = ph;
        return;
    }
    if (view == PageView::Stack) {
        if (!setup.facing || page_count == 1) {
            for (size_t i = 0; i < page_count; ++i)
                slots.push_back({i, 0.f, i * (ph + gap)});
            width = pw;
            height = page_count * ph + (page_count - 1) * gap;
            return;
        }
        /* A column of spreads, meeting at the spine: page 1 alone on the
         * right, then 2-3, 4-5, ... */
        for (size_t i = 0; i < page_count; ++i) {
            const size_t row = (i + 1) / 2;
            const bool verso = i % 2 == 1;
            slots.push_back({i, verso ? 0.f : pw, row * (ph + gap)});
        }
        const size_t rows = page_count / 2 + 1;
        width = pw * 2.f;
        height = rows * ph + (rows - 1) * gap;
        return;
    }

    size_t first = 0, n = 1;
    if (!setup.facing) {
        first = current - (current % 2);
        n = std::min<size_t>(2, page_count - first);
    } else if (current == 0) {
        first = 0;
        n = 1;
    } else {
        first = 1 + ((current - 1) / 2) * 2;
        n = std::min<size_t>(2, page_count - first);
    }
    /* Facing spreads meet at the spine; other pairs keep the gap. */
    const float split = setup.facing ? 0.f : gap;
    const bool pair = page_count > 1;
    width = pair ? pw * 2.f + split : pw;
    height = ph;
    if (n == 2) {
        slots.push_back({first, 0.f, 0.f});
        slots.push_back({first + 1, pw + split, 0.f});
    } else if (setup.facing && first == 0)
        slots.push_back({first, pair ? pw + split : 0.f, 0.f});
    else
        slots.push_back({first, 0.f, 0.f});
}

} // namespace pagemade
