/*
    src/toolpalette.cpp -- ToolPalette (see toolpalette.h)

    All rights reserved. Use of this source code is governed by a
    BSD-style license that can be found in the LICENSE.txt file.
*/

#include <nanogui/toolpalette.h>
#include <nanogui/icons.h>
#include <nanogui/opengl.h>
#include <nanogui/screen.h>
#include <nanogui/theme.h>

#include <algorithm>
#include <cmath>

NAMESPACE_BEGIN(nanogui)

namespace {
constexpr int kPad = 4;        // inner padding around the grid
constexpr int kGap = 2;        // between slots
constexpr int kRuleH = 9;      // separator row
constexpr int kDockSnap = 28;  // distance from an edge that docks
constexpr int kRowH = 30;      // flyout row
} // namespace

/* ------------------------------------------------------------------------ */
/* Flyout: the list of a slot's variants                                     */
/* ------------------------------------------------------------------------ */

class ToolFlyout : public Window {
public:
    ToolFlyout(Widget *parent, ToolPalette *pal) : Window(parent, "", false), m_pal(pal) {
        set_live(true);
        set_visible(false);
    }

    void show_for(int slot, const Vector2i &anchor_pos, const Vector2i &anchor_size, bool open_left) {
        m_slot = slot;
        m_hover = -1;
        NVGcontext *ctx = screen()->nvg_context();
        const auto &tools = m_pal->m_slots[slot].tools;
        nvgFontFace(ctx, "sans");
        nvgFontSize(ctx, 14.f);
        float name_w = 0;
        for (auto &t : tools)
            name_w = std::max(name_w, nvgTextBounds(ctx, 0, 0, t.name.c_str(), nullptr, nullptr));
        int w = 40 + (int)std::ceil(name_w) + 44;
        int h = (int)tools.size() * kRowH + 8;
        set_size(Vector2i(w, h));
        set_fixed_size(Vector2i(w, h));

        Vector2i ss = screen()->size();
        int x = open_left ? anchor_pos.x() - w - 4 : anchor_pos.x() + anchor_size.x() + 4;
        if (x + w > ss.x() - 2) x = anchor_pos.x() - w - 4;
        if (x < 2) x = anchor_pos.x() + anchor_size.x() + 4;
        int y = std::min(anchor_pos.y(), ss.y() - h - 2);
        set_position(Vector2i(x, std::max(2, y)));
        set_visible(true);
        screen()->move_window_to_front(this);
        request_focus();
    }

    int slot() const { return m_slot; }

    /// Row under an absolute (screen) position, or -1.
    int row_at(const Vector2i &abs) const {
        if (!visible()) return -1;
        Vector2i l = abs - absolute_position();
        if (l.x() < 0 || l.x() >= width() || l.y() < 4 || l.y() >= height() - 4) return -1;
        int r = (l.y() - 4) / kRowH;
        const auto &tools = m_pal->m_slots[m_slot].tools;
        if (r < 0 || r >= (int)tools.size() || !tools[r].enabled) return -1;
        return r;
    }

    void track(const Vector2i &abs) {
        int r = row_at(abs);
        if (r != m_hover) { m_hover = r; screen()->redraw(); }
    }

    Vector2i preferred_size(NVGcontext *) const override { return size(); }
    void perform_layout(NVGcontext *) override {}

    bool mouse_motion_event(const Vector2i &p, const Vector2i &, int, int) override {
        track(p + parent()->absolute_position());
        return true;
    }
    bool mouse_drag_event(const Vector2i &p, const Vector2i &, int, int) override {
        track(p + parent()->absolute_position());
        return true;
    }
    bool mouse_button_event(const Vector2i &p, int button, bool down, int) override {
        if (button != GLFW_MOUSE_BUTTON_1) return true;
        if (!down) {
            int r = row_at(p + parent()->absolute_position());
            if (r >= 0) {
                ref<ToolFlyout> guard = this;
                m_pal->choose(m_slot, r, true);
                m_pal->close_flyout();
            }
        }
        return true;
    }
    bool keyboard_event(int key, int, int action, int) override {
        if (action == GLFW_RELEASE) return true;
        const auto &tools = m_pal->m_slots[m_slot].tools;
        int n = (int)tools.size();
        if (key == GLFW_KEY_ESCAPE) { m_pal->close_flyout(); return true; }
        if (key == GLFW_KEY_DOWN || key == GLFW_KEY_UP) {
            int d = key == GLFW_KEY_DOWN ? 1 : -1;
            int r = m_hover < 0 ? (d > 0 ? -1 : n) : m_hover;
            for (int i = 0; i < n; ++i) {
                r = (r + d + n) % n;
                if (tools[r].enabled) break;
            }
            m_hover = r;
            return true;
        }
        if ((key == GLFW_KEY_ENTER || key == GLFW_KEY_SPACE) && m_hover >= 0) {
            m_pal->choose(m_slot, m_hover, true);
            m_pal->close_flyout();
            return true;
        }
        return true;
    }
    bool focus_event(bool focused) override {
        Window::focus_event(focused);
        if (!focused && visible())
            m_pal->close_flyout();
        return true;
    }

    void draw(NVGcontext *ctx) override {
        float x = m_pos.x(), y = m_pos.y(), w = m_size.x(), h = m_size.y();
        float cr = 7.f;
        NVGpaint shadow = nvgBoxGradient(ctx, x, y + 3, w, h, cr * 2, 14,
                                         m_theme->m_drop_shadow, m_theme->m_transparent);
        nvgBeginPath(ctx);
        nvgRect(ctx, x - 16, y - 16, w + 32, h + 32);
        nvgRoundedRect(ctx, x, y, w, h, cr);
        nvgPathWinding(ctx, NVG_HOLE);
        nvgFillPaint(ctx, shadow);
        nvgFill(ctx);

        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, x, y, w, h, cr);
        nvgFillColor(ctx, m_theme->m_menu_popup_fill);
        nvgFill(ctx);
        nvgStrokeWidth(ctx, 1.f);
        nvgStrokeColor(ctx, m_theme->m_border_medium);
        nvgStroke(ctx);

        const auto &slot = m_pal->m_slots[m_slot];
        for (int i = 0; i < (int)slot.tools.size(); ++i) {
            const auto &t = slot.tools[i];
            float ry = y + 4 + i * kRowH;
            bool hot = i == m_hover;
            if (hot) {
                nvgBeginPath(ctx);
                nvgRoundedRect(ctx, x + 4, ry, w - 8, kRowH, 5.f);
                nvgFillColor(ctx, m_theme->m_menu_item_highlight_fill);
                nvgFill(ctx);
            }
            Color tc = !t.enabled ? m_theme->m_disabled_text_color
                     : hot ? m_theme->m_menu_item_highlight_text : m_theme->m_text_color;
            /* The variant the slot shows gets a small square, Photoshop style. */
            if (i == slot.shown) {
                nvgBeginPath(ctx);
                nvgRect(ctx, x + 9, ry + kRowH * 0.5f - 2.5f, 5, 5);
                nvgFillColor(ctx, tc);
                nvgFill(ctx);
            }
            m_pal->draw_icon(ctx, t, x + 28, ry + kRowH * 0.5f, 17.f, tc);
            nvgFontFace(ctx, t.id == m_pal->m_current ? "sans-bold" : "sans");
            nvgFontSize(ctx, 14.f);
            nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
            nvgFillColor(ctx, tc);
            nvgText(ctx, x + 44, ry + kRowH * 0.5f, t.name.c_str(), nullptr);
            if (t.shortcut > 0 && t.shortcut < 128) {
                char key[2] = {(char)t.shortcut, 0};
                nvgFontFace(ctx, "sans");
                nvgTextAlign(ctx, NVG_ALIGN_RIGHT | NVG_ALIGN_MIDDLE);
                Color sc = hot ? tc : m_theme->m_text_muted;
                nvgFillColor(ctx, sc);
                nvgText(ctx, x + w - 12, ry + kRowH * 0.5f, key, nullptr);
            }
        }
    }

private:
    ToolPalette *m_pal;
    int m_slot = 0;
    int m_hover = -1;
};

/* ------------------------------------------------------------------------ */
/* ToolPalette                                                               */
/* ------------------------------------------------------------------------ */

ToolPalette::ToolPalette(Widget *parent, const std::string &title)
    : Window(parent, "", false) {
    set_id(title);
    set_live(true);           // the hold timer runs from draw()
    set_layout(nullptr);
    relayout();
}

ToolPalette::~ToolPalette() {
    if (m_flyout) {
        m_flyout->set_visible(false);
        if (m_flyout->parent())
            m_flyout->dispose();
    }
    if (m_image_ctx)
        for (auto &s : m_slots)
            for (auto &t : s.tools)
                if (t.image > 0) nvgDeleteImage(m_image_ctx, t.image);
}

int ToolPalette::add_tool(int id, const std::string &name, int glyph, int shortcut, int slot) {
    Tool t;
    t.id = id;
    t.name = name;
    t.glyph = glyph;
    t.shortcut = shortcut >= 'a' && shortcut <= 'z' ? shortcut - 32 : shortcut;
    if (slot < 0 || slot >= (int)m_slots.size()) {
        m_slots.push_back(Slot());
        slot = (int)m_slots.size() - 1;
    }
    m_slots[slot].tools.push_back(t);
    if (m_current == 0) m_current = id;
    relayout();
    return slot;
}

int ToolPalette::add_image_tool(int id, const std::string &name, const std::string &path,
                                int shortcut, int slot, ImageMode mode) {
    slot = add_tool(id, name, 0, shortcut, slot);
    Tool &t = m_slots[slot].tools.back();
    t.image_path = path;
    t.mode = mode;
    return slot;
}

void ToolPalette::add_separator() {
    m_breaks.push_back((int)m_slots.size());
    relayout();
}

void ToolPalette::clear() {
    close_flyout();
    if (m_image_ctx)
        for (auto &s : m_slots)
            for (auto &t : s.tools)
                if (t.image > 0) nvgDeleteImage(m_image_ctx, t.image);
    m_slots.clear();
    m_breaks.clear();
    m_current = 0;
    m_hover = -1;
    relayout();
}

void ToolPalette::find(int id, int &slot, int &variant) const {
    slot = variant = -1;
    for (int s = 0; s < (int)m_slots.size(); ++s)
        for (int v = 0; v < (int)m_slots[s].tools.size(); ++v)
            if (m_slots[s].tools[v].id == id) { slot = s; variant = v; return; }
}

const ToolPalette::Tool *ToolPalette::tool(int id) const {
    int s, v;
    find(id, s, v);
    return s < 0 ? nullptr : &m_slots[s].tools[v];
}

bool ToolPalette::select_tool(int id, bool notify) {
    int s, v;
    find(id, s, v);
    if (s < 0 || !m_slots[s].tools[v].enabled) return false;
    choose(s, v, notify);
    return true;
}

void ToolPalette::set_tool_enabled(int id, bool enabled) {
    int s, v;
    find(id, s, v);
    if (s >= 0) m_slots[s].tools[v].enabled = enabled;
}

void ToolPalette::choose(int slot, int variant, bool notify) {
    if (slot < 0 || slot >= (int)m_slots.size()) return;
    Slot &s = m_slots[slot];
    if (variant < 0 || variant >= (int)s.tools.size() || !s.tools[variant].enabled) return;
    s.shown = variant;
    int id = s.tools[variant].id;
    bool changed = id != m_current;
    m_current = id;
    update_tooltip(slot);
    if (screen()) screen()->redraw();
    if (notify && changed && m_callback)
        m_callback(id);
}

bool ToolPalette::handle_shortcut(int key, int modifiers) {
    if (modifiers & (GLFW_MOD_CONTROL | GLFW_MOD_ALT | GLFW_MOD_SUPER)) return false;
    if (key <= 0) return false;
    std::vector<std::pair<int, int>> hits;
    for (int s = 0; s < (int)m_slots.size(); ++s)
        for (int v = 0; v < (int)m_slots[s].tools.size(); ++v)
            if (m_slots[s].tools[v].shortcut == key && m_slots[s].tools[v].enabled)
                hits.push_back({s, v});
    if (hits.empty()) return false;

    int cur_s, cur_v;
    find(m_current, cur_s, cur_v);
    if (modifiers & GLFW_MOD_SHIFT) {
        /* Shift+key cycles the variants that share the key. */
        size_t i = 0;
        for (; i < hits.size(); ++i)
            if (hits[i].first == cur_s && hits[i].second == cur_v) break;
        auto next = hits[i < hits.size() ? (i + 1) % hits.size() : 0];
        choose(next.first, next.second, true);
        return true;
    }
    /* Plain key: the variant its slot already shows, else the first. */
    for (auto &h : hits)
        if (m_slots[h.first].shown == h.second) {
            choose(h.first, h.second, true);
            return true;
        }
    choose(hits[0].first, hits[0].second, true);
    return true;
}

void ToolPalette::set_columns(int columns) {
    m_columns = std::max(1, std::min(2, columns));
    relayout();
}

void ToolPalette::set_cell_size(int px) {
    m_cell = std::max(20, px);
    relayout();
}

int ToolPalette::header_height() const { return 14; }

void ToolPalette::relayout() {
    m_cells.clear();
    const int x0 = kPad;
    int y = header_height();
    int col = 0;
    int full_w = m_columns * m_cell + (m_columns - 1) * kGap;
    for (int s = 0; s < (int)m_slots.size(); ++s) {
        if (s > 0 && std::find(m_breaks.begin(), m_breaks.end(), s) != m_breaks.end()) {
            if (col != 0) { y += m_cell + kGap; col = 0; }
            m_cells.push_back({-1, Vector2i(x0, y), Vector2i(full_w, kRuleH)});
            y += kRuleH;
        }
        m_cells.push_back({s, Vector2i(x0 + col * (m_cell + kGap), y), Vector2i(m_cell, m_cell)});
        if (++col == m_columns) { col = 0; y += m_cell + kGap; }
    }
    if (col != 0) y += m_cell + kGap;
    if (!m_slots.empty()) y -= kGap;
    m_content_size = Vector2i(full_w + 2 * kPad, y + kPad);
    set_fixed_size(m_content_size);
    set_size(m_content_size);
    set_min_size(m_content_size);
    if (m_dock != Dock::Floating && parent())
        set_position(docked_position(m_dock));
    propagate_cache_dirty();
}

Vector2i ToolPalette::preferred_size(NVGcontext *) const { return m_content_size; }

void ToolPalette::perform_layout(NVGcontext *) {
    set_size(m_content_size);
    if (m_dock != Dock::Floating)
        set_position(docked_position(m_dock));
}

int ToolPalette::slot_at(const Vector2i &l) const {
    for (const Cell &c : m_cells)
        if (c.slot >= 0 && l.x() >= c.pos.x() && l.y() >= c.pos.y() &&
            l.x() < c.pos.x() + c.size.x() && l.y() < c.pos.y() + c.size.y())
            return c.slot;
    return -1;
}

bool ToolPalette::over_chevron(const Vector2i &l) const {
    return l.y() >= 0 && l.y() < header_height() && l.x() >= width() - 16 && l.x() < width();
}

void ToolPalette::update_tooltip(int slot) {
    if (slot < 0 || slot >= (int)m_slots.size()) {
        set_tooltip("");
        return;
    }
    const Slot &s = m_slots[slot];
    const Tool &t = s.tools[s.shown];
    std::string tip = t.name;
    if (t.shortcut > 0 && t.shortcut < 128)
        tip += std::string(" (") + (char)t.shortcut + ")";
    if (s.tools.size() > 1)
        tip += " - hold for more";
    set_tooltip(tip);
}

void ToolPalette::open_flyout(int slot) {
    if (slot < 0 || m_slots[slot].tools.size() < 2 || !screen()) return;
    if (!m_flyout) {
        m_flyout = new ToolFlyout(screen(), this);
        m_flyout->set_theme(m_theme);
    }
    Vector2i cpos(0, 0);
    for (const Cell &c : m_cells)
        if (c.slot == slot) cpos = c.pos;
    m_flyout_slot = slot;
    m_flyout->show_for(slot, absolute_position() + cpos, Vector2i(m_cell, m_cell),
                       m_dock == Dock::Right);
}

void ToolPalette::close_flyout() {
    m_flyout_slot = -1;
    m_hover = -1;
    if (m_flyout && m_flyout->visible()) {
        m_flyout->set_visible(false);
        if (screen()) screen()->redraw();
    }
}

/* ---- docking ----------------------------------------------------------- */

void ToolPalette::set_dock_insets(int left, int top, int right, int bottom) {
    m_inset_l = left; m_inset_t = top; m_inset_r = right; m_inset_b = bottom;
    if (m_dock != Dock::Floating && parent())
        set_position(docked_position(m_dock));
}

Vector2i ToolPalette::dock_area_pos() const { return Vector2i(m_inset_l, m_inset_t); }

Vector2i ToolPalette::dock_area_size() const {
    Vector2i ps = parent() ? parent()->size() : Vector2i(0, 0);
    return Vector2i(std::max(0, ps.x() - m_inset_l - m_inset_r),
                    std::max(0, ps.y() - m_inset_t - m_inset_b));
}

Vector2i ToolPalette::docked_position(Dock d) const {
    Vector2i ap = dock_area_pos(), as = dock_area_size();
    int x = d == Dock::Right ? ap.x() + as.x() - width() : ap.x();
    return Vector2i(x, ap.y());
}

ToolPalette::Dock ToolPalette::dock_candidate() const {
    if (!m_dockable) return Dock::Floating;
    Vector2i ap = dock_area_pos(), as = dock_area_size();
    if (std::abs(m_pos.x() - ap.x()) <= kDockSnap) return Dock::Left;
    if (std::abs(m_pos.x() + width() - (ap.x() + as.x())) <= kDockSnap) return Dock::Right;
    return Dock::Floating;
}

void ToolPalette::set_dock(Dock dock) {
    Dock old = m_dock;
    m_dock = dock;
    set_draw_shadow(dock == Dock::Floating);
    if (dock != Dock::Floating && parent())
        set_position(docked_position(dock));
    if (old != dock && m_dock_callback)
        m_dock_callback(dock);
}

/* ---- events ------------------------------------------------------------- */

bool ToolPalette::mouse_enter_event(const Vector2i &p, bool enter) {
    Widget::mouse_enter_event(p, enter);
    if (!enter) {
        m_hover = -1;
        m_hover_chevron = false;
    }
    return true;
}

bool ToolPalette::mouse_motion_event(const Vector2i &p, const Vector2i &, int, int) {
    Vector2i l = p - m_pos;
    int h = slot_at(l);
    bool ch = over_chevron(l);
    if (h != m_hover || ch != m_hover_chevron) {
        m_hover = h;
        m_hover_chevron = ch;
        if (ch) set_tooltip(m_columns == 1 ? "Two columns" : "One column");
        else if (h >= 0) update_tooltip(h);
        else set_tooltip(l.y() < header_height() ? "Drag to move; drop at an edge to dock" : "");
    }
    return true;
}

bool ToolPalette::mouse_button_event(const Vector2i &p, int button, bool down, int modifiers) {
    ref<ToolPalette> guard = this;
    Vector2i l = p - m_pos;
    if (down && screen()) screen()->move_window_to_front(this);

    if (button == GLFW_MOUSE_BUTTON_2) {
        int s = slot_at(l);
        if (down && s >= 0) open_flyout(s);
        return true;
    }
    if (button != GLFW_MOUSE_BUTTON_1) return true;

    if (down) {
        m_hold_pending = false;
        m_moving = false;
        m_press_slot = -1;
        bool flyout_was_open = m_flyout && m_flyout->visible();
        int open_slot = m_flyout_slot;
        close_flyout();
        if (over_chevron(l)) {
            set_columns(m_columns == 1 ? 2 : 1);
            if (m_dock != Dock::Floating) set_position(docked_position(m_dock));
            return true;
        }
        int s = slot_at(l);
        if (s >= 0) {
            if ((modifiers & GLFW_MOD_ALT) && m_slots[s].tools.size() > 1) {
                /* Alt+click cycles the slot's variants. */
                Slot &sl = m_slots[s];
                int n = (int)sl.tools.size(), v = sl.shown;
                for (int i = 0; i < n; ++i) {
                    v = (v + 1) % n;
                    if (sl.tools[v].enabled) break;
                }
                choose(s, v, true);
                return true;
            }
            m_press_slot = s;
            /* A second press on the slot whose flyout was open just closes it. */
            if (!(flyout_was_open && open_slot == s) && m_slots[s].tools.size() > 1) {
                m_hold_pending = true;
                m_press_time = glfwGetTime();
            }
            return true;
        }
        /* Header or padding: drag the palette. */
        m_moving = true;
        m_move_offset = l;
        return true;
    }

    /* Release */
    if (m_moving) {
        m_moving = false;
        set_dock(dock_candidate());
        if (screen()) screen()->redraw();
        return true;
    }
    m_hold_pending = false;
    if (m_flyout && m_flyout->visible()) {
        /* Press-hold-drag-release onto a variant picks it. Released over
           the slot itself, the flyout stays open for a click. */
        int r = m_flyout->row_at(p + parent()->absolute_position());
        if (r >= 0) {
            choose(m_flyout->slot(), r, true);
            close_flyout();
        }
        m_press_slot = -1;
        return true;
    }
    if (m_press_slot >= 0 && slot_at(l) == m_press_slot)
        choose(m_press_slot, m_slots[m_press_slot].shown, true);
    m_press_slot = -1;
    return true;
}

bool ToolPalette::mouse_drag_event(const Vector2i &p, const Vector2i &, int button, int) {
    if (!(button & (1 << GLFW_MOUSE_BUTTON_1))) return true;
    if (m_moving) {
        Vector2i np = p - m_move_offset;
        Vector2i ps = parent() ? parent()->size() : Vector2i(10000, 10000);
        np.x() = std::max(0, std::min(np.x(), ps.x() - width()));
        np.y() = std::max(0, std::min(np.y(), ps.y() - height()));
        set_position(np);
        if (m_dock != Dock::Floating) {
            /* Pulled away from its edge: float again. */
            m_dock = Dock::Floating;
            set_draw_shadow(true);
            if (m_dock_callback) m_dock_callback(m_dock);
        }
        if (screen()) screen()->redraw();
        return true;
    }
    if (m_flyout && m_flyout->visible()) {
        m_flyout->track(p + parent()->absolute_position());
        return true;
    }
    /* Dragging off the slot opens the flyout at once (Illustrator). */
    if (m_hold_pending && slot_at(p - m_pos) != m_press_slot) {
        m_hold_pending = false;
        open_flyout(m_press_slot);
    }
    return true;
}

bool ToolPalette::keyboard_event(int key, int, int action, int modifiers) {
    if (action == GLFW_RELEASE) return false;
    return handle_shortcut(key, modifiers);
}

/* ---- drawing ------------------------------------------------------------ */

void ToolPalette::load_images(NVGcontext *ctx) {
    for (auto &s : m_slots)
        for (auto &t : s.tools) {
            if (t.image != 0 || t.image_path.empty()) continue;
            int img = t.mode == ImageMode::Template
                          ? ToolbarButton::load_template_image(ctx, t.image_path)
                          : nvgCreateImage(ctx, t.image_path.c_str(), NVG_IMAGE_GENERATE_MIPMAPS);
            if (!img) {
                fprintf(stderr, "ToolPalette: could not load image \"%s\"\n", t.image_path.c_str());
                t.image = -1;
                continue;
            }
            t.image = img;
            m_image_ctx = ctx;
        }
}

void ToolPalette::draw_icon(NVGcontext *ctx, const Tool &t, float cx, float cy, float s,
                            const Color &tint) const {
    if (t.image > 0) {
        int iw = 0, ih = 0;
        nvgImageSize(ctx, t.image, &iw, &ih);
        if (iw <= 0 || ih <= 0) return;
        float k = s / (float)std::max(iw, ih);
        float dw = iw * k, dh = ih * k;
        float dx = std::round(cx - dw * 0.5f), dy = std::round(cy - dh * 0.5f);
        NVGpaint paint = nvgImagePattern(ctx, dx, dy, dw, dh, 0, t.image,
                                         t.enabled ? 1.f : 0.35f);
        if (t.mode == ImageMode::Template)
            paint.innerColor = paint.outerColor = tint;
        nvgBeginPath(ctx);
        nvgRect(ctx, dx, dy, dw, dh);
        nvgFillPaint(ctx, paint);
        nvgFill(ctx);
    } else if (t.glyph) {
        nvgFontFace(ctx, "icons");
        nvgFontSize(ctx, s);
        nvgTextAlign(ctx, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        nvgFillColor(ctx, tint);
        nvgText(ctx, cx, cy, utf8(t.glyph).data(), nullptr);
    }
}

void ToolPalette::draw(NVGcontext *ctx) {
    load_images(ctx);

    /* Hold-to-open runs off the frame clock while a press is pending. */
    if (m_hold_pending) {
        if (glfwGetTime() - m_press_time >= m_hold_delay) {
            m_hold_pending = false;
            open_flyout(m_press_slot);
        } else if (screen()) {
            screen()->redraw();
        }
    }
    /* Docked palettes follow their edge when the screen resizes. */
    if (m_dock != Dock::Floating && !m_moving) {
        Vector2i want = docked_position(m_dock);
        if (want != m_pos) set_position(want);
    }

    float x = m_pos.x(), y = m_pos.y(), w = m_size.x(), h = m_size.y();
    const bool floating = m_dock == Dock::Floating;
    float cr = floating ? 8.f : 0.f;

    /* Dock preview while dragging near an edge. */
    if (m_moving) {
        Dock d = dock_candidate();
        if (d != Dock::Floating) {
            Vector2i dp = docked_position(d);
            Color c = m_theme->m_accent_color;
            c.a() = 0.25f;
            nvgSave(ctx);
            nvgResetScissor(ctx);
            nvgBeginPath(ctx);
            nvgRoundedRect(ctx, dp.x() + 1.f, dp.y() + 1.f, w - 2.f, h - 2.f, 4.f);
            nvgFillColor(ctx, c);
            nvgFill(ctx);
            c.a() = 0.8f;
            nvgStrokeColor(ctx, c);
            nvgStrokeWidth(ctx, 2.f);
            nvgStroke(ctx);
            nvgRestore(ctx);
        }
    }

    if (floating) {
        NVGpaint shadow = nvgBoxGradient(ctx, x, y + 3, w, h, cr * 2, 16,
                                         m_theme->m_drop_shadow, m_theme->m_transparent);
        nvgBeginPath(ctx);
        nvgRect(ctx, x - 20, y - 20, w + 40, h + 40);
        nvgRoundedRect(ctx, x, y, w, h, cr);
        nvgPathWinding(ctx, NVG_HOLE);
        nvgFillPaint(ctx, shadow);
        nvgFill(ctx);
    }

    nvgBeginPath(ctx);
    nvgRoundedRect(ctx, x, y, w, h, cr);
    nvgFillColor(ctx, m_theme->m_window_fill_focused);
    nvgFill(ctx);
    nvgStrokeWidth(ctx, 1.f);
    nvgStrokeColor(ctx, m_theme->m_border_medium);
    nvgStroke(ctx);

    /* Header: grip lines + column chevron. */
    {
        float hh = (float)header_height();
        Color gc = m_theme->m_text_muted;
        float gx = x + kPad + 2, gw = w - 2 * kPad - 20;
        nvgBeginPath(ctx);
        for (int i = 0; i < 2; ++i) {
            float gy = std::floor(y + hh * 0.5f - 2 + i * 3) + 0.5f;
            nvgMoveTo(ctx, gx, gy);
            nvgLineTo(ctx, gx + gw, gy);
        }
        nvgStrokeWidth(ctx, 1.f);
        nvgStrokeColor(ctx, gc);
        nvgStroke(ctx);

        nvgFontFace(ctx, "icons");
        nvgFontSize(ctx, 11.f);
        nvgTextAlign(ctx, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
        nvgFillColor(ctx, m_hover_chevron ? m_theme->m_accent_color : gc);
        nvgText(ctx, x + w - 9, y + hh * 0.5f + 1,
                utf8(m_columns == 1 ? FA_ANGLE_DOUBLE_RIGHT : FA_ANGLE_DOUBLE_LEFT).data(),
                nullptr);
    }

    float icon = std::round(m_cell * 0.5f);
    for (const Cell &c : m_cells) {
        float cx = x + c.pos.x(), cy = y + c.pos.y();
        if (c.slot < 0) {
            float ly = std::floor(cy + kRuleH * 0.5f) + 0.5f;
            nvgBeginPath(ctx);
            nvgMoveTo(ctx, cx + 4, ly);
            nvgLineTo(ctx, cx + c.size.x() - 4, ly);
            nvgStrokeColor(ctx, m_theme->m_border_medium);
            nvgStroke(ctx);
            continue;
        }
        const Slot &s = m_slots[c.slot];
        const Tool &t = s.tools[s.shown];
        bool selected = false;
        for (auto &v : s.tools) selected |= v.id == m_current;
        bool hot = c.slot == m_hover || c.slot == m_flyout_slot;
        bool pressed = c.slot == m_press_slot && !m_moving;

        if (selected || hot || pressed) {
            Color fill;
            if (selected) {
                fill = m_theme->m_accent_color;
                fill.a() = hot ? 0.28f : 0.2f;
            } else {
                fill = m_theme->m_text_color;
                fill.a() = pressed ? 0.16f : 0.08f;
            }
            nvgBeginPath(ctx);
            nvgRoundedRect(ctx, cx + 0.5f, cy + 0.5f, m_cell - 1.f, m_cell - 1.f, 5.f);
            nvgFillColor(ctx, fill);
            nvgFill(ctx);
        }
        Color tint = !t.enabled ? m_theme->m_disabled_icon_color
                   : selected ? m_theme->m_accent_color : m_theme->m_icon_color;
        draw_icon(ctx, t, cx + m_cell * 0.5f, cy + m_cell * 0.5f, icon, tint);

        if (s.tools.size() > 1) {
            /* Corner triangle: this slot has more tools. */
            float r = cx + m_cell - 3.f, b = cy + m_cell - 3.f;
            nvgBeginPath(ctx);
            nvgMoveTo(ctx, r, b - 5.f);
            nvgLineTo(ctx, r, b);
            nvgLineTo(ctx, r - 5.f, b);
            nvgClosePath(ctx);
            nvgFillColor(ctx, selected ? m_theme->m_accent_color : m_theme->m_text_muted);
            nvgFill(ctx);
        }
    }
}

NAMESPACE_END(nanogui)
