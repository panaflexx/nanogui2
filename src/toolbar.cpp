/*
    src/toolbar.cpp -- Toolbar, ToolbarGroup and ToolbarButton (see toolbar.h)

    All rights reserved. Use of this source code is governed by a
    BSD-style license that can be found in the LICENSE.txt file.
*/

#include <nanogui/toolbar.h>
#include <nanogui/icons.h>
#include <nanogui/menu.h>
#include <nanogui/opengl.h>
#include <nanogui/screen.h>
#include <nanogui/theme.h>

#include <stb_image.h>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iterator>

NAMESPACE_BEGIN(nanogui)

namespace {

/* Spacers and separators are plain widgets the bar recognises by type. */
class ToolbarSpacer : public Widget {
public:
    enum Kind { Fixed, Flex, Rule };
    ToolbarSpacer(Widget *parent, Kind kind, int width, float grow)
        : Widget(parent), m_kind(kind), m_width(width), m_grow(grow) {}

    Kind kind() const { return m_kind; }
    float grow() const { return m_grow; }

    Vector2i preferred_size(NVGcontext *) const override {
        return Vector2i(m_kind == Flex ? 0 : m_width, 1);
    }

    void draw(NVGcontext *ctx) override {
        if (m_kind != Rule)
            return;
        float x = std::floor(m_pos.x() + m_size.x() * 0.5f) + 0.5f;
        float inset = m_size.y() * 0.22f;
        nvgBeginPath(ctx);
        nvgMoveTo(ctx, x, m_pos.y() + inset);
        nvgLineTo(ctx, x, m_pos.y() + m_size.y() - inset);
        nvgStrokeWidth(ctx, 1.f);
        nvgStrokeColor(ctx, m_theme->m_border_medium);
        nvgStroke(ctx);
    }

private:
    Kind m_kind;
    int m_width;
    float m_grow;
};

/* Simulated Space press + release: activates any kind of Button (normal,
   toggle, radio) through its own logic, callbacks included. */
void activate(Button *b) {
    if (!b || !b->enabled())
        return;
    ref<Button> guard = b;
    b->keyboard_event(GLFW_KEY_SPACE, 0, GLFW_PRESS, 0);
    b->keyboard_event(GLFW_KEY_SPACE, 0, GLFW_RELEASE, 0);
}

/* Preferred size, raised to the widget's minimum (set_min_width / fixed
   size), so e.g. a search box keeps the width its owner asked for.
   Uses the layout_* variants so animated widgets (SlideUp / SlideDown)
   are measured at their animated height, as BoxLayout / FlexLayout do. */
Vector2i measure(Widget *c, NVGcontext *ctx) {
    Vector2i p = c->layout_preferred_size(ctx);
    Vector2i m = c->layout_min_size();
    return Vector2i(std::max(p.x(), m.x()), std::max(p.y(), m.y()));
}

} // namespace

/* ------------------------------------------------------------------------ */
/* Overflow chevron                                                          */
/* ------------------------------------------------------------------------ */

class ToolbarOverflow : public Dropdown {
public:
    explicit ToolbarOverflow(Toolbar *bar)
        : Dropdown(bar, Dropdown::Menu, ""), m_bar(bar) {
        set_tooltip("More");
        set_fixed_size(Vector2i(0, 0));
        set_open_callback([this] { m_bar->rebuild_overflow_menu(); });
    }

    int edge() const {
        return std::max(24, m_bar->icon_size() + 10);
    }

    Vector2i preferred_size(NVGcontext *) const override {
        return Vector2i(edge(), edge());
    }

    void draw(NVGcontext *ctx) override {
        if (!m_popup || !m_bar) {
            Widget::draw(ctx);
            return;
        }
        /* Mirror the popup handling in Dropdown::draw() (Menu mode:
           align_open_scroll() is ComboBox-only, so there is nothing else
           to replicate), but do not call Dropdown::draw() itself: it
           would paint menubar chrome and the (empty) caption over the
           chevron chrome drawn below. */
        if (!m_popup->visible()) {
            if (m_pushed)
                set_pushed(false);
        } else {
            update_popup_geometry();
            m_popup->perform_layout(ctx);
            /* The chevron sits at the bar's right end: open leftwards. */
            int x = absolute_position().x() + width() - m_popup->width();
            x = std::max(2, x);
            if (m_popup->position().x() != x)
                m_popup->set_position(Vector2i(x, m_popup->position().y()));
        }
        if (!m_enabled && m_pushed)
            m_pushed = false;
        Widget::draw(ctx);

        float x = m_pos.x() + 0.5f, y = m_pos.y() + 0.5f;
        float w = m_size.x() - 1.f, h = m_size.y() - 1.f;
        float cr = std::min(6.f, h * 0.5f);
        if (m_pushed || (m_mouse_focus && m_enabled)) {
            Color fill = m_theme->m_text_color;
            fill.a() = m_pushed ? 0.16f : 0.08f;
            nvgBeginPath(ctx);
            nvgRoundedRect(ctx, x, y, w, h, cr);
            nvgFillColor(ctx, fill);
            nvgFill(ctx);
        }
        if (focused() && m_enabled && visible_recursive())
            m_theme->draw_focus_ring(ctx, x, y, w, h, cr);

        nvgFontFace(ctx, "icons");
        nvgFontSize(ctx, m_bar->icon_size() * 0.8f);
        nvgTextAlign(ctx, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        nvgFillColor(ctx, m_theme->m_icon_color);
        nvgText(ctx, m_pos.x() + m_size.x() * 0.5f, m_pos.y() + m_size.y() * 0.5f,
                utf8(FA_ANGLE_DOUBLE_RIGHT).data(), nullptr);
    }

private:
    Toolbar *m_bar;
};

/* ------------------------------------------------------------------------ */
/* ToolbarButton                                                                */
/* ------------------------------------------------------------------------ */

ToolbarButton::ToolbarButton(Widget *parent, int icon, const std::string &tooltip)
    : Button(parent, "", icon) {
    set_tooltip(tooltip);
    set_transparent(true);
}

ToolbarButton::ToolbarButton(Widget *parent, const std::string &image_path,
                       const std::string &tooltip, ImageMode mode)
    : Button(parent, "", 0) {
    set_tooltip(tooltip);
    set_transparent(true);
    set_image_path(image_path, mode);
}

ToolbarButton::~ToolbarButton() { release_owned_image(); }

void ToolbarButton::release_owned_image() {
    if (m_owns_image && m_image && m_image_ctx)
        nvgDeleteImage(m_image_ctx, m_image);
    m_owns_image = false;
    m_image = 0;
    m_image_ctx = nullptr;
}

void ToolbarButton::set_image_path(const std::string &path, ImageMode mode) {
    release_owned_image();
    m_icon = 0;
    m_image_path = path;
    m_image_mode = mode;
    m_load_failed = false;
    propagate_cache_dirty();
}

void ToolbarButton::set_image(int nvg_image, ImageMode mode) {
    release_owned_image();
    m_icon = 0;
    m_image_path.clear();
    m_image = nvg_image;
    m_image_mode = mode;
    /* A new source may succeed where the previous one failed; the sticky
       failure flag is per-source, so clear it on every source change. */
    m_load_failed = false;
    propagate_cache_dirty();
}

void ToolbarButton::set_glyph(int icon) {
    release_owned_image();
    m_image_path.clear();
    m_load_failed = false;
    set_icon(icon);
    /* set_icon() skips invalidation when the glyph is unchanged, but
       dropping an image still needs a redraw. */
    propagate_cache_dirty();
}

void ToolbarButton::set_icon_size(int px) {
    if (m_icon_size == px) return;
    m_icon_size = px;
    propagate_cache_dirty();
}

int ToolbarButton::icon_size() const {
    if (m_icon_size > 0) return m_icon_size;
    if (Toolbar *tb = toolbar()) {
        int s = tb->icon_size();
        if (s > 0) return s;
    }
    return 20;
}

void ToolbarButton::set_label(const std::string &label) {
    if (m_label == label) return;
    m_label = label;
    propagate_cache_dirty();
}

void ToolbarButton::set_icon_color(const Color &c) {
    m_icon_color = c;
    propagate_cache_dirty();
}

Toolbar *ToolbarButton::toolbar() const {
    for (const Widget *w = parent(); w; w = w->parent())
        if (auto *tb = dynamic_cast<const Toolbar *>(w))
            return const_cast<Toolbar *>(tb);
    return nullptr;
}

bool ToolbarButton::labels_shown() const {
    Toolbar *tb = toolbar();
    return tb && tb->show_labels();
}

std::string ToolbarButton::shown_label() const {
    return m_label.empty() ? m_tooltip : m_label;
}

int ToolbarButton::load_template_image(NVGcontext *ctx, const std::string &path) {
    std::ifstream f(path, std::ios::binary);
    if (!f)
        return 0;
    std::vector<unsigned char> blob((std::istreambuf_iterator<char>(f)),
                                    std::istreambuf_iterator<char>());
    int w = 0, h = 0, n = 0;
    unsigned char *px = stbi_load_from_memory(blob.data(), (int)blob.size(), &w, &h, &n, 4);
    if (!px)
        return 0;
    size_t count = (size_t)w * (size_t)h;
    bool has_alpha = false;
    for (size_t i = 0; i < count && !has_alpha; ++i)
        has_alpha = px[i * 4 + 3] < 250;
    for (size_t i = 0; i < count; ++i) {
        unsigned char *p = px + i * 4;
        if (!has_alpha) {
            /* Opaque art: darkness is the shape (black glyph on white). */
            float lum = 0.2126f * p[0] + 0.7152f * p[1] + 0.0722f * p[2];
            p[3] = (unsigned char)std::lround(255.f - lum);
        }
        p[0] = p[1] = p[2] = 255;
    }
    int img = nvgCreateImageRGBA(ctx, w, h, NVG_IMAGE_GENERATE_MIPMAPS, px);
    stbi_image_free(px);
    return img;
}

void ToolbarButton::ensure_image(NVGcontext *ctx) {
    if (m_image || m_image_path.empty() || m_load_failed || !ctx)
        return;
    int img = m_image_mode == ImageMode::Template
                  ? load_template_image(ctx, m_image_path)
                  : nvgCreateImage(ctx, m_image_path.c_str(), NVG_IMAGE_GENERATE_MIPMAPS);
    if (!img) {
        m_load_failed = true;
        fprintf(stderr, "ToolbarButton: could not load image \"%s\"\n", m_image_path.c_str());
        return;
    }
    m_image = img;
    m_image_ctx = ctx;
    m_owns_image = true;
}

bool ToolbarButton::mouse_button_event(const Vector2i &p, int button, bool down, int) {
    if (!m_enabled || button != GLFW_MOUSE_BUTTON_1)
        return false;
    return handle_event(down, contains(p));
}

Vector2i ToolbarButton::preferred_size(NVGcontext *ctx) const {
    const_cast<ToolbarButton *>(this)->ensure_image(ctx);
    int s = icon_size();
    int pad = std::max(4, (int)std::lround(s * 0.3f));
    int w = s + 2 * pad, h = s + 2 * pad;
    if (labels_shown()) {
        std::string text = shown_label();
        nvgFontFace(ctx, "sans");
        nvgFontSize(ctx, (float)m_theme->m_caption_font_size);
        float tw = nvgTextBounds(ctx, 0, 0, text.c_str(), nullptr, nullptr);
        w = std::max(w, (int)std::ceil(tw) + 12);
        h = s + m_theme->m_caption_font_size + pad + 6;
    }
    return Vector2i(w, h);
}

void ToolbarButton::draw(NVGcontext *ctx) {
    Widget::draw(ctx);
    ensure_image(ctx);

    const bool toggled = m_pushed && (m_flags & (ToggleButton | RadioButton));
    const bool pressed = m_pushed && !toggled;
    const bool hover = m_mouse_focus && m_enabled;

    float x = m_pos.x() + 0.5f, y = m_pos.y() + 0.5f;
    float w = m_size.x() - 1.f, h = m_size.y() - 1.f;
    float cr = std::min(7.f, h * 0.5f);

    /* Chrome: nothing at rest; a soft wash on hover, deeper when pressed,
       accent-tinted while toggled on. */
    if (toggled || pressed || hover) {
        Color fill;
        if (toggled) {
            fill = m_theme->m_accent_color;
            fill.a() = hover ? 0.24f : 0.18f;
        } else {
            fill = m_theme->m_text_color;
            fill.a() = pressed ? 0.16f : 0.08f;
        }
        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, x, y, w, h, cr);
        nvgFillColor(ctx, fill);
        nvgFill(ctx);
    }
    if (focused() && m_enabled && visible_recursive())
        m_theme->draw_focus_ring(ctx, x, y, w, h, cr);

    Color tint = m_icon_color.w() > 0 ? m_icon_color : m_theme->m_icon_color;
    if (toggled && m_icon_color.w() == 0)
        tint = m_theme->m_accent_color;
    if (!m_enabled)
        tint = m_theme->m_disabled_icon_color;

    const bool labels = labels_shown();
    float s = (float)icon_size();
    float cx = m_pos.x() + m_size.x() * 0.5f;
    float icon_cy;
    if (labels) {
        float label_h = (float)m_theme->m_caption_font_size + 2.f;
        float block = s + 2.f + label_h;
        float top = m_pos.y() + (m_size.y() - block) * 0.5f;
        icon_cy = top + s * 0.5f;
    } else {
        icon_cy = m_pos.y() + m_size.y() * 0.5f;
    }
    /* A pressed (not toggled) button nudges its icon down a pixel. */
    if (pressed)
        icon_cy += 1.f;

    if (m_image) {
        int iw = 0, ih = 0;
        nvgImageSize(ctx, m_image, &iw, &ih);
        if (iw > 0 && ih > 0) {
            float scale = s / (float)std::max(iw, ih);
            float dw = iw * scale, dh = ih * scale;
            float dx = std::round(cx - dw * 0.5f), dy = std::round(icon_cy - dh * 0.5f);
            NVGpaint paint;
            if (m_image_mode == ImageMode::Template) {
                paint = nvgImagePattern(ctx, dx, dy, dw, dh, 0, m_image, 1.f);
                paint.innerColor = paint.outerColor = tint;
            } else {
                paint = nvgImagePattern(ctx, dx, dy, dw, dh, 0, m_image,
                                        m_enabled ? 1.f : 0.35f);
            }
            nvgBeginPath(ctx);
            nvgRect(ctx, dx, dy, dw, dh);
            nvgFillPaint(ctx, paint);
            nvgFill(ctx);
        }
    } else if (m_icon) {
        nvgFontFace(ctx, "icons");
        nvgFontSize(ctx, s);
        nvgTextAlign(ctx, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        nvgFillColor(ctx, tint);
        nvgText(ctx, cx, icon_cy, utf8(m_icon).data(), nullptr);
    }

    if (labels) {
        std::string text = shown_label();
        Color tc = m_enabled ? (toggled ? m_theme->m_accent_color : m_theme->m_text_secondary)
                             : m_theme->m_disabled_text_color;
        nvgFontFace(ctx, "sans");
        nvgFontSize(ctx, (float)m_theme->m_caption_font_size);
        nvgTextAlign(ctx, NVG_ALIGN_CENTER | NVG_ALIGN_TOP);
        nvgFillColor(ctx, tc);
        nvgText(ctx, cx, icon_cy + s * 0.5f + 3.f, text.c_str(), nullptr);
    }
}

/* ------------------------------------------------------------------------ */
/* ToolbarGroup                                                              */
/* ------------------------------------------------------------------------ */

ToolbarGroup::ToolbarGroup(Widget *parent) : Widget(parent) {}

ToolbarButton *ToolbarGroup::add_button(int icon, const std::string &tooltip) {
    auto *b = new ToolbarButton(this, icon, tooltip);
    if (m_exclusive) b->set_flags(Button::RadioButton);
    return b;
}

ToolbarButton *ToolbarGroup::add_button(const std::string &image_path, const std::string &tooltip,
                                     ToolbarButton::ImageMode mode) {
    auto *b = new ToolbarButton(this, image_path, tooltip, mode);
    if (m_exclusive) b->set_flags(Button::RadioButton);
    return b;
}

ToolbarButton *ToolbarGroup::add_image_button(int nvg_image, const std::string &tooltip,
                                           ToolbarButton::ImageMode mode) {
    auto *b = new ToolbarButton(this, 0, tooltip);
    b->set_image(nvg_image, mode);
    if (m_exclusive) b->set_flags(Button::RadioButton);
    return b;
}

void ToolbarGroup::set_exclusive(bool exclusive) {
    m_exclusive = exclusive;
    constexpr int kind_flags = Button::NormalButton | Button::RadioButton |
                               Button::ToggleButton | Button::PopupButton |
                               Button::MenuButton;
    for (Widget *c : children()) {
        auto *b = dynamic_cast<Button *>(c);
        if (!b) continue;
        int flags = b->flags();
        if (exclusive) {
            /* Radio implies toggle-like behaviour in handle_event(), so
               Toggle must go; preserve any non-kind flags. */
            flags = (flags & ~kind_flags) | Button::RadioButton;
        } else {
            flags &= ~Button::RadioButton;
            /* Restore Normal only if no other kind flag survived --
               a Toggle/Popup/Menu button must not become Normal. */
            if (!(flags & kind_flags))
                flags |= Button::NormalButton;
        }
        b->set_flags(flags);
    }
    /* Button::set_flags() does not invalidate, and the toggled look
       depends on the flags, so redraw explicitly. */
    propagate_cache_dirty();
}

void ToolbarGroup::set_spacing(int spacing) {
    m_spacing = spacing;
    propagate_cache_dirty();
}

Vector2i ToolbarGroup::preferred_size(NVGcontext *ctx) const {
    int w = 0, h = 0, n = 0;
    for (Widget *c : children()) {
        if (!c->visible()) continue;
        Vector2i p = measure(c, ctx);
        w += p.x() + (n++ ? m_spacing : 0);
        h = std::max(h, p.y());
    }
    return Vector2i(w, h);
}

void ToolbarGroup::perform_layout(NVGcontext *ctx) {
    int x = 0;
    for (Widget *c : children()) {
        if (!c->visible()) continue;
        Vector2i p = measure(c, ctx);
        int h = std::min(p.y(), height());
        c->set_position(Vector2i(x, (height() - h) / 2));
        c->set_size(Vector2i(p.x(), h));
        c->perform_layout(ctx);
        x += p.x() + m_spacing;
    }
}

/* ------------------------------------------------------------------------ */
/* Toolbar                                                                   */
/* ------------------------------------------------------------------------ */

Toolbar::Toolbar(Widget *parent, int height) : Widget(parent) {
    height = std::max(1, height);
    set_min_height(height);
    set_height(height);
    set_min_size(Vector2i(0, height));
    set_height_flex(SizeMode::Fixed);
}

ToolbarGroup *Toolbar::add_group() { return new ToolbarGroup(this); }

Widget *Toolbar::add_spacer(int width) {
    return new ToolbarSpacer(this, ToolbarSpacer::Fixed, std::max(0, width), 0.f);
}

Widget *Toolbar::add_flex_spacer(float grow) {
    return new ToolbarSpacer(this, ToolbarSpacer::Flex, 0, std::max(0.f, grow));
}

Widget *Toolbar::add_separator() {
    return new ToolbarSpacer(this, ToolbarSpacer::Rule, 9, 0.f);
}

void Toolbar::set_gap(int gap) { m_gap = std::max(0, gap); propagate_cache_dirty(); }

void Toolbar::set_padding(int pad_x, int pad_y) {
    m_pad_x = std::max(0, pad_x);
    m_pad_y = std::max(0, pad_y);
    propagate_cache_dirty();
}

void Toolbar::set_icon_size(int px) { m_icon_size = std::max(1, px); propagate_cache_dirty(); }
void Toolbar::set_show_labels(bool show) { m_show_labels = show; propagate_cache_dirty(); }
void Toolbar::set_draw_background(bool draw) { m_draw_background = draw; propagate_cache_dirty(); }
void Toolbar::set_draw_separator(bool draw) { m_draw_separator = draw; propagate_cache_dirty(); }
void Toolbar::set_overflow_menu(bool enabled) { m_overflow_enabled = enabled; propagate_cache_dirty(); }

Vector2i Toolbar::preferred_size(NVGcontext *ctx) const {
    /* Width: with an overflow menu the bar can shrink to its non-group
       items plus the chevron, so report that floor (a window sizes its
       floor from this), not the full content width. Height is always
       content-based, so enabling labels grows the bar without the caller
       having to raise its height by hand. */
    int w = 2 * m_pad_x, n = 0, h = 0;
    bool any_group = false;
    for (Widget *c : children()) {
        if (c == (Widget *)m_overflow) continue;
        bool overflowed = std::find(m_overflowed.begin(), m_overflowed.end(), c) != m_overflowed.end();
        if (!c->visible() && !overflowed) continue;
        Vector2i p = measure(c, ctx);
        h = std::max(h, p.y());
        if (dynamic_cast<ToolbarGroup *>(c)) {
            any_group = true;
            if (m_overflow_enabled) continue;
        }
        w += p.x() + (n++ ? m_gap : 0);
    }
    if (m_overflow_enabled && any_group)
        w += std::max(24, m_icon_size + 10) + (n ? m_gap : 0);
    return Vector2i(w, std::max({h + 2 * m_pad_y, height(), min_size().y()}));
}

void Toolbar::perform_layout(NVGcontext *ctx) {
    /* The overflow chevron needs a Screen, so make it on first layout. */
    if (!m_overflow && m_overflow_enabled && screen()) {
        m_overflow = new ToolbarOverflow(this);
        m_overflow->set_visible(false);
    }

    /* Groups hidden by the last pass come back before measuring.
       Known limitation: Widget::set_visible() is not virtual, so a
       group the user hides while it is overflow-hidden is
       indistinguishable from one the bar hid itself, and the next
       layout resurrects it. Hiding overflowed groups directly is
       unsupported; hide them before they overflow instead. */
    for (Widget *w : m_overflowed)
        w->set_visible(true);
    m_overflowed.clear();

    struct Item { Widget *w; Vector2i pref; int eff_w; float grow; bool group; bool shown; };
    std::vector<Item> items;
    for (Widget *c : children()) {
        if (c == (Widget *)m_overflow || !c->visible()) continue;
        auto *sp = dynamic_cast<ToolbarSpacer *>(c);
        float grow = sp && sp->kind() == ToolbarSpacer::Flex ? sp->grow() : 0.f;
        Vector2i pref = measure(c, ctx);
        items.push_back({c, pref, pref.x(), grow,
                         dynamic_cast<ToolbarGroup *>(c) != nullptr, true});
    }

    const int inner_w = std::max(0, width() - 2 * m_pad_x);
    const int inner_h = std::max(0, height() - 2 * m_pad_y);
    int item_gap = m_gap;
    auto total_width = [&] {
        int w = 0, n = 0;
        for (auto &it : items)
            if (it.shown) w += it.eff_w + (n++ ? item_gap : 0);
        return w;
    };

    int avail = inner_w;
    bool need_chevron = false;
    if (m_overflow_enabled && m_overflow && total_width() > inner_w) {
        avail = std::max(0, inner_w - m_overflow->edge() - m_gap);
        /* Hide trailing groups until the rest fits beside the chevron.
           The chevron is only needed if a group actually moved: with
           no groups to hide, shrink the remaining items below instead
           of showing a chevron with an empty menu. */
        bool any_group_hidden = false;
        for (auto it = items.rbegin(); it != items.rend() && total_width() > avail; ++it)
            if (it->group && it->shown) {
                it->shown = false;
                any_group_hidden = true;
            }
        need_chevron = any_group_hidden;
        if (!need_chevron)
            avail = inner_w;
    }

    /* A rule or fixed gap left with no shown group after it (before the
       next flex spacer) would dangle beside the chevron: drop it too. */
    if (need_chevron) {
        bool group_after = false;
        for (auto it = items.rbegin(); it != items.rend(); ++it) {
            auto *sp = dynamic_cast<ToolbarSpacer *>(it->w);
            if (sp && sp->kind() == ToolbarSpacer::Flex) group_after = false;
            else if (sp && !group_after) it->shown = false;
            else if (!sp && it->shown) group_after = true;
        }
    }

    /* Shrink non-group items to fit `avail`. Groups are never shrunk
       here (ToolbarGroup lays its buttons out at preferred width); they
       are hidden above instead, so a shrink only ever runs when no
       group remains to hide. First pass respects each item's minimum
       (spacers may shrink to 0); a second pass goes below the minimum
       to 0 rather than letting items run under the chevron. Excess is
       shared in proportion to each item's shrinkable width. */
    if (total_width() > avail) {
        int excess = total_width() - avail;
        for (int pass = 0; pass < 2 && excess > 0; ++pass) {
            int shrinkable_total = 0;
            for (auto &it : items) {
                if (!it.shown || it.group) continue;
                auto *sp = dynamic_cast<ToolbarSpacer *>(it.w);
                if (sp && sp->kind() == ToolbarSpacer::Flex) continue;
                int floor = pass == 0 ? (sp ? 0 : std::max(0, it.w->min_size().x())) : 0;
                shrinkable_total += std::max(0, it.eff_w - floor);
            }
            if (shrinkable_total <= 0) continue;
            int to_shrink = std::min(excess, shrinkable_total);
            float carry = 0.f;
            for (auto &it : items) {
                if (!it.shown || it.group) continue;
                auto *sp = dynamic_cast<ToolbarSpacer *>(it.w);
                if (sp && sp->kind() == ToolbarSpacer::Flex) continue;
                int floor = pass == 0 ? (sp ? 0 : std::max(0, it.w->min_size().x())) : 0;
                int shrinkable = std::max(0, it.eff_w - floor);
                if (!shrinkable) continue;
                float share = (float)to_shrink * shrinkable / shrinkable_total + carry;
                int cut = std::min((int)share, shrinkable);
                carry = share - cut;
                it.eff_w -= cut;
                excess -= cut;
            }
        }
    }

    /* Once item widths reach zero, only the gaps may still exceed `avail`.
       Compress them uniformly; the chevron keeps its normal separation. */
    if (total_width() > avail) {
        int shown_count = 0, item_width = 0;
        for (auto &it : items) {
            if (!it.shown) continue;
            ++shown_count;
            item_width += it.eff_w;
        }
        int gap_count = shown_count - 1;
        if (gap_count > 0) {
            int gap_budget = std::max(0, avail - item_width);
            item_gap = std::min(item_gap, gap_budget / gap_count);
        }
    }

    float grow_sum = 0.f;
    for (auto &it : items)
        if (it.shown) grow_sum += it.grow;
    int free_w = std::max(0, avail - total_width());

    int x = m_pad_x;
    float carry = 0.f;
    for (auto &it : items) {
        if (!it.shown) {
            it.w->set_visible(false);
            m_overflowed.push_back(it.w);
            continue;
        }
        int w = it.eff_w;
        if (it.grow > 0.f && grow_sum > 0.f) {
            float share = free_w * it.grow / grow_sum + carry;
            int add = (int)share;
            carry = share - add;
            w += add;
        }
        bool spacer = dynamic_cast<ToolbarSpacer *>(it.w) != nullptr;
        int h = spacer ? inner_h : std::min(it.pref.y(), inner_h);
        it.w->set_position(Vector2i(x, m_pad_y + (inner_h - h) / 2));
        it.w->set_size(Vector2i(w, h));
        it.w->perform_layout(ctx);
        x += w + item_gap;
    }

    if (m_overflow) {
        m_overflow->set_visible(need_chevron);
        if (need_chevron) {
            int e = m_overflow->edge();
            int h = std::min(e, inner_h);
            m_overflow->set_fixed_size(Vector2i(e, h));
            m_overflow->set_size(Vector2i(e, h));
            m_overflow->set_position(Vector2i(width() - m_pad_x - e, m_pad_y + (inner_h - h) / 2));
        }
    }
}

void Toolbar::rebuild_overflow_menu() {
    if (!m_overflow) return;
    m_overflow->clear_items();
    for (Widget *w : m_overflowed) {
        auto *g = dynamic_cast<ToolbarGroup *>(w);
        if (!g) continue;
        for (Widget *c : g->children()) {
            auto *b = dynamic_cast<ToolbarButton *>(c);
            if (!b || !b->visible()) continue;
            std::string text = b->label().empty() ? b->tooltip() : b->label();
            if (text.empty()) text = "Button";
            /* A toggle that is on shows a check in place of its icon. */
            int glyph = b->image() ? 0 : b->icon();
            if ((b->flags() & (Button::ToggleButton | Button::RadioButton)) && b->pushed())
                glyph = FA_CHECK;
            ref<ToolbarButton> keep = b;
            MenuItem *item = m_overflow->add_item({text, ""}, glyph, [keep, b] { activate(b); }, {});
            item->set_enabled(b->enabled());
        }
    }
}

void Toolbar::draw(NVGcontext *ctx) {
    float x = (float)m_pos.x(), y = (float)m_pos.y();
    float w = (float)m_size.x(), h = (float)m_size.y();

    if (m_draw_background) {
        nvgBeginPath(ctx);
        nvgRect(ctx, x, y, w, h);
        nvgFillColor(ctx, m_theme->m_menubar_fill);
        nvgFill(ctx);
    }
    if (m_draw_separator) {
        nvgBeginPath(ctx);
        nvgMoveTo(ctx, x, y + h - 0.5f);
        nvgLineTo(ctx, x + w, y + h - 0.5f);
        nvgStrokeWidth(ctx, 1.f);
        nvgStrokeColor(ctx, m_theme->m_border_dark);
        nvgStroke(ctx);
    }
    Widget::draw(ctx);
}

NAMESPACE_END(nanogui)
