/*
    nanogui/tabwidget.cpp -- Widget for organizing multiple
    sub-widgets into tabs

    NanoGUI was developed by Wenzel Jakob <wenzel.jakob@epfl.ch>.
    The widget drawing code is based on the NanoVG demo application
    by Mikko Mononen.

    All rights reserved. Use of this source code is governed by a
    BSD-style license that can be found in the LICENSE.txt file.
*/

#include <nanogui/tabwidget.h>
#include <nanogui/theme.h>
#include <nanogui/screen.h>
#include <nanogui/popup.h>
#include <nanogui/layout.h>
#include <nanogui/button.h>
#include <nanogui/opengl.h>
#include <nanogui/icons.h>
#include <algorithm>

NAMESPACE_BEGIN(nanogui)

TabWidgetBase::TabWidgetBase(Widget* parent, const std::string& font)
    : WidgetCRTP<TabWidgetBase>(parent), m_font(font), m_background_color(Color(0.f, 0.f)) {
    DebugName = m_parent->DebugName + ",Tab";
    m_tab_offsets.push_back(0);
}

void TabWidgetBase::remove_tab(int id) {
    int index = tab_index(id);
    bool close_active = index == m_active_tab;
    m_tab_captions.erase(m_tab_captions.begin() + index);
    m_tab_ids.erase(m_tab_ids.begin() + index);
    if (index <= m_active_tab)
        m_active_tab = std::max(0, m_active_tab - 1);
    TabWidgetBase::perform_layout(screen()->nvg_context());
    if (m_close_callback)
        m_close_callback(id);
    if (close_active && m_callback) {
        m_callback(selected_id());
        update_visibility();
    }
}

int TabWidgetBase::insert_tab(int index, const std::string& caption) {
    int id = m_tab_counter++;
    m_tab_captions.insert(m_tab_captions.begin() + index, caption);
    m_tab_ids.insert(m_tab_ids.begin() + index, id);
    TabWidgetBase::perform_layout(screen()->nvg_context());
    if (index < m_active_tab)
        m_active_tab++;
    if (m_tab_ids.size() == 1 && m_callback) {
        m_active_tab = 0;
        m_callback(id);
        update_visibility();
    }
    return id;
}

int TabWidgetBase::append_tab(const std::string& caption) {
    return insert_tab((int)m_tab_captions.size(), caption);
}

int TabWidgetBase::tab_index(int id) const {
    for (size_t i = 0; i < m_tab_ids.size(); ++i) {
        if (m_tab_ids[i] == id)
            return (int)i;
    }
    throw std::runtime_error("TabWidgetBase::tab_index(): not found!");
}

void TabWidgetBase::update_visibility() { /* No-op */ }

void TabWidgetBase::perform_layout(NVGcontext* ctx) {
    //  printf("TabWidgetBase::perform_layout pre. SIze = (%d, %d)\n", SizeDebugPointer->size().x(), SizeDebugPointer->size().y());
    m_tab_offsets.clear();
    nvgFontFace(ctx, m_font.c_str());
    nvgFontSize(ctx, font_size());
    nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);

    m_tab_offsets.clear();
    int width = 0;
    float unused[4];
    for (const std::string& label : m_tab_captions) {
        int label_width = nvgTextBounds(ctx, 0, 0, label.c_str(), nullptr, unused);
        m_tab_offsets.push_back(width);
        width += label_width + 2 * m_theme->m_tab_button_horizontal_padding;
        if (m_tabs_closeable)
            width += m_close_width;
    }
    m_tab_offsets.push_back(width);

    nvgFontFace(ctx, "icons");
    m_close_width =
        nvgTextBounds(ctx, 0, 0, utf8(FA_TIMES_CIRCLE).data(), nullptr, unused);
    //  printf("TabWidgetBase::perform_layout post. SIze = (%d, %d)\n", SizeDebugPointer->size().x(), SizeDebugPointer->size().y());
}

Vector2i TabWidgetBase::preferred_size(NVGcontext* ctx) const {
    //   printf("TabWidgetBase::preferred_size pre. SIze = (%d, %d)\n", SizeDebugPointer->size().x(), SizeDebugPointer->size().y());
    nvgFontFace(ctx, m_font.c_str());
    nvgFontSize(ctx, font_size());
    nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);

    int width = 0;
    for (const std::string& label : m_tab_captions) {
        float unused[4];
        int label_width = nvgTextBounds(ctx, 0, 0, label.c_str(), nullptr, unused);
        width += label_width + 2 * m_theme->m_tab_button_horizontal_padding;
        if (m_tabs_closeable)
            width += m_close_width;
    }
    //   printf("TabWidgetBase::preferred_size post. SIze = (%d, %d)\n", SizeDebugPointer->size().x(), SizeDebugPointer->size().y());
    return Vector2i(width + 1,
        font_size() + 2 * m_theme->m_tab_button_vertical_padding + 2 * m_padding);
}

void TabWidgetBase::activate_tab(int index) {
    if (index < 0 || index >= tab_count() || index == m_active_tab)
        return;
    m_active_tab = index;
    update_visibility();
    if (m_callback)
        m_callback(selected_id());
    if (Screen *s = screen())
        s->redraw();
}

bool TabWidgetBase::strip_focused() const {
    const Screen *s = const_cast<TabWidgetBase *>(this)->screen();
    return m_focused && s && !s->m_focus_path.empty() && s->m_focus_path.front() == this;
}

bool TabWidgetBase::keyboard_event(int key, int scancode, int action, int modifiers) {
    if (action != GLFW_PRESS && action != GLFW_REPEAT)
        return Widget::keyboard_event(key, scancode, action, modifiers);
    const int n = tab_count();
    if (n == 0 || m_tab_drag_index != -1)
        return Widget::keyboard_event(key, scancode, action, modifiers);

    const bool ctrl = (modifiers & GLFW_MOD_CONTROL) != 0;
    const bool shift = (modifiers & GLFW_MOD_SHIFT) != 0;
    auto cycle = [&](int dir) { activate_tab(((m_active_tab + dir) % n + n) % n); };

    /* Anywhere inside: Ctrl+Tab family (keys reach ancestors first, so a
       widget on the page cannot take these) */
    if (ctrl && key == GLFW_KEY_TAB) { cycle(shift ? -1 : 1); return true; }
    if (ctrl && key == GLFW_KEY_PAGE_DOWN) { cycle(1); return true; }
    if (ctrl && key == GLFW_KEY_PAGE_UP) { cycle(-1); return true; }
    if (ctrl && key == GLFW_KEY_W && m_tabs_closeable && action == GLFW_PRESS) {
        remove_tab(selected_id());
        return true;
    }

    if (!strip_focused())
        return Widget::keyboard_event(key, scancode, action, modifiers);
    switch (key) {
        case GLFW_KEY_LEFT:  cycle(-1); return true;
        case GLFW_KEY_RIGHT: cycle(1); return true;
        case GLFW_KEY_HOME:  activate_tab(0); return true;
        case GLFW_KEY_END:   activate_tab(n - 1); return true;
        case GLFW_KEY_DELETE:
            if (m_tabs_closeable && action == GLFW_PRESS) {
                remove_tab(selected_id());
                return true;
            }
            break;
        case GLFW_KEY_DOWN:
            if (Widget *page = active_page()) {
                std::vector<Widget *> focusable;
                screen()->collect_focusable_widgets(page, focusable, nullptr);
                if (!focusable.empty()) {
                    focusable.front()->request_focus();
                    return true;
                }
            }
            break;
        default:
            break;
    }
    return Widget::keyboard_event(key, scancode, action, modifiers);
}

void TabWidgetBase::draw(NVGcontext* ctx) {
    if (m_tab_offsets.size() != m_tab_captions.size() + 1)
        throw std::runtime_error("Must run TabWidget::perform_layout() after adding/removing tabs!");

    int tab_height = font_size() + 2 * m_theme->m_tab_button_vertical_padding;
    float cr = (float)m_theme->m_button_corner_radius;

    if (m_background_color.w() != 0.f) {
        nvgFillColor(ctx, m_background_color);
        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, m_pos.x() + .5f, m_pos.y() + .5f + tab_height, m_size.x(),
            m_size.y() - tab_height - 2, cr);
        nvgFill(ctx);
    }

    Widget::draw(ctx);

    // macOS segmented-control style tabs: inactive are muted glass chips,
    // active sits on a brighter glass pill with accent underline.
    nvgSave(ctx);
    nvgIntersectScissor(ctx, m_pos.x(), m_pos.y(), m_size.x(), tab_height + 2);
    nvgFontSize(ctx, font_size());
    nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);

    float ring[5] = {0, 0, 0, 0, -1};   // active tab rect + radius, for the focus ring
    for (size_t i = 0; i < m_tab_captions.size(); ++i) {
        int x_pos = m_pos.x() + m_tab_offsets[i],
            y_pos = m_pos.y(),
            width = m_tab_offsets[i + 1] - m_tab_offsets[i];

        float pad = 2.f;
        float bx = x_pos + pad, by = y_pos + 2.f;
        float bw = width - 2.f * pad, bh = tab_height - 4.f;
        float tcr = std::min(cr, bh * 0.5f);

        if (i == (size_t)m_active_tab) {
            nvgBeginPath(ctx);
            nvgRoundedRect(ctx, bx, by, bw, bh, tcr);
            nvgFillColor(ctx, m_theme->m_button_gradient_top_focused);
            nvgFill(ctx);
            nvgBeginPath(ctx);
            nvgRoundedRect(ctx, bx + 0.5f, by + 0.5f, bw - 1.f, bh - 1.f, tcr - 0.5f);
            nvgStrokeWidth(ctx, 1.f);
            nvgStrokeColor(ctx, m_theme->m_glass_border);
            nvgStroke(ctx);
            // Accent underline bar under active tab
            nvgBeginPath(ctx);
            nvgRoundedRect(ctx, bx + 6.f, by + bh - 3.f, bw - 12.f, 2.5f, 1.25f);
            nvgFillColor(ctx, m_theme->m_accent_color);
            nvgFill(ctx);
            ring[0] = bx; ring[1] = by; ring[2] = bw; ring[3] = bh; ring[4] = tcr;
        } else if (m_mouse_focus) {
            // Subtle hover wash for inactive tabs is handled via full strip only
        }

        int tx = x_pos + m_theme->m_tab_button_horizontal_padding;
        int ty = y_pos + m_theme->m_tab_button_vertical_padding + 1;
        nvgFillColor(ctx, i == (size_t)m_active_tab
                              ? m_theme->m_text_color
                              : m_theme->m_text_secondary);
        nvgFontFace(ctx, m_font.c_str());
        nvgText(ctx, tx, ty, m_tab_captions[i].c_str(), nullptr);

        if (m_tabs_closeable) {
            tx = m_pos.x() + m_tab_offsets[i + 1] -
                m_theme->m_tab_button_horizontal_padding - m_close_width + 5;
            nvgFontFace(ctx, "icons");
            nvgFillColor(ctx, m_theme->m_text_muted);
            bool highlight = m_close_index == (int)i;
            auto icon = highlight ? FA_TIMES_CIRCLE : FA_TIMES;
            float fs = font_size() * (highlight ? 1.f : .70f),
                offset_x = highlight ? 0.f : (fs * .40f),
                offset_y = highlight ? 0.f : (fs * .21f);
            nvgFontSize(ctx, fs);
            nvgText(ctx, tx + offset_x, ty + offset_y + .5f, utf8(icon).data(), nullptr);
            nvgFontSize(ctx, font_size());
        }
    }
    if (!m_tab_drag_outside && m_tab_drag_index != -1 && m_tab_drag_start != m_tab_drag_end) {
        int x_pos = m_pos.x() + m_tab_drag_min + m_tab_drag_end - m_tab_drag_start;
        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, x_pos + 0.5f, m_pos.y() + 1.5f, m_tab_drag_max - m_tab_drag_min,
            tab_height - 2, cr);
        nvgFillColor(ctx, Color(255, 255, 255, 30));
        nvgFill(ctx);
    }
    nvgRestore(ctx);

    if (ring[4] >= 0.f && strip_focused())
        m_theme->draw_focus_ring(ctx, ring[0], ring[1], ring[2], ring[3], ring[4]);

    // Soft content separator under the tab strip
    nvgBeginPath(ctx);
    nvgMoveTo(ctx, m_pos.x() + 1.f, m_pos.y() + tab_height + 0.5f);
    nvgLineTo(ctx, m_pos.x() + m_size.x() - 1.f, m_pos.y() + tab_height + 0.5f);
    nvgStrokeWidth(ctx, 1.f);
    nvgStrokeColor(ctx, m_theme->m_border_medium);
    nvgStroke(ctx);
}

std::pair<int, bool> TabWidgetBase::tab_at_position(const Vector2i& p, bool test_vertical) const {
    int tab_height = font_size() + 2 * m_theme->m_tab_button_vertical_padding;
    if (test_vertical && (p.y() <= m_pos.y() || p.y() > m_pos.y() + tab_height))
        return { -1, false };

    int x = p.x() - m_pos.x();
    for (size_t i = 0; i < m_tab_offsets.size() - 1; ++i) {
        if (x >= m_tab_offsets[i] && x < m_tab_offsets[i + 1]) {
            int r = m_tab_offsets[i + 1] - x;
            return {
                (int)i, m_tabs_closeable &&
                   r < m_theme->m_tab_button_horizontal_padding + m_close_width - 4 &&
                   r > m_theme->m_tab_button_horizontal_padding - 4 &&
                   p.y() - m_pos.y() > m_theme->m_tab_button_vertical_padding &&
                   p.y() - m_pos.y() <= tab_height - m_theme->m_tab_button_vertical_padding
            };
        }
    }
    return { -1, false };
}

bool TabWidgetBase::mouse_button_event(const Vector2i& p, int button, bool down,
    int modifiers) {
    int index; bool close;
    std::tie(index, close) = tab_at_position(p);
    bool handled = false;

    Screen* screen = this->screen();
    if (m_popup) {
        m_popup->mouse_button_event(
            p - m_pos + absolute_position() - m_popup->absolute_position() + m_popup->position(),
            button, down, modifiers
        );
        screen->update_focus(this);
        screen->remove_child(m_popup);
        m_popup = nullptr;
        handled = true;
    }

    bool drag_in_progress = m_tab_drag_index != -1 && m_tab_drag_start != m_tab_drag_end;
    if (m_popup_callback && button == GLFW_MOUSE_BUTTON_2 && down && index != -1 &&
        !drag_in_progress) {
        m_popup = m_popup_callback(tab_id(index), screen);
        m_popup->set_position(p + Vector2i(8, -6));
        m_popup->set_anchor_offset(8);
        m_popup->set_anchor_size(8);
        if (m_popup->layout() == nullptr)
            m_popup->set_layout(new GroupLayout(5, 3));
        for (Widget* w : m_popup->children()) {
            Button* b = dynamic_cast<Button*>(w);
            if (!b)
                continue;
            b->set_icon_position(Button::IconPosition::Right);
            b->set_flags(Button::MenuButton);
        }
        NVGcontext* ctx = screen->nvg_context();
        m_popup->set_size(m_popup->preferred_size(ctx) + Vector2i(40, 0));
        m_popup->perform_layout(ctx);
        handled = true;
    }

    if (button == GLFW_MOUSE_BUTTON_1 && m_popup == nullptr) {
        if (index >= 0) {
            if (close && m_tab_drag_index == -1) {
                if (down) {
                    m_close_index_pushed = index;
                }
                else if (m_close_index == m_close_index_pushed) {
                    remove_tab(tab_id(index));
                    mouse_motion_event(p, Vector2i(0), 0, 0);
                }
            }
            else {
                if (down)
                    request_focus();   // the strip takes the keys
                if (down) {
                    bool tab_changed = m_active_tab != index;
                    m_active_tab = index;
                    m_tab_drag_index = m_tabs_draggable ? index : -1;
                    m_tab_drag_start = m_tab_drag_end = p.x();
                    m_tab_drag_min = m_tab_offsets[index];
                    m_tab_drag_max = m_tab_offsets[index + 1];
                    m_close_index_pushed = -1;
                    if (tab_changed && m_callback) m_callback(selected_id());
                    if (tab_changed)update_visibility();
                }
                else if (m_tab_drag_index != -1) {
                    finish_tab_drag(p, false);
                    mouse_motion_event(p, Vector2i(0), 0, 0);
                }
            }
            handled = true;
        }

        if (!down) {
            handled = m_close_index_pushed != -1 || m_tab_drag_index != -1;
            m_close_index_pushed = -1;
            finish_tab_drag(p, false);
        }

        handled = true;
    }

    handled |= Widget::mouse_button_event(p, button, down, modifiers);

    return handled;
}

bool TabWidgetBase::mouse_enter_event(const Vector2i&/* p */, bool /* enter */) {
    if (m_tabs_closeable && m_close_index >= 0) {
        m_close_index = -1;
        m_close_index_pushed = -1;
        return true;
    }
    return false;
}

bool TabWidgetBase::mouse_motion_event(const Vector2i& p, const Vector2i& rel,
    int button, int modifiers) {
    auto [index, close] = tab_at_position(p, false);

    if (m_tab_drag_index != -1)
        return true;

    if (!close)
        index = -1;

    if (index != m_close_index) {
        m_close_index = index;
        m_close_index_pushed = -1;
        return true;
    }

    return Widget::mouse_motion_event(p, rel, button, modifiers);
}

int TabWidgetBase::tab_index_at(const Vector2i &p) const {
    return tab_at_position(p, true).first;
}

void TabWidgetBase::drag_reorder(const Vector2i &p) {
    auto [index, close] = tab_at_position(p, false);
    (void) close;
    m_tab_drag_end = p.x();
    if (index == -1 || m_tab_drag_index == index || m_tab_offsets.size() < 2)
        return;
    int i0 = std::min(m_tab_drag_index, index),
        i1 = std::max(m_tab_drag_index, index);
    int mid = (m_tab_offsets[i0] + m_tab_offsets[i1 + 1]) / 2;
    /* Left as it has always been: x compared against the widget's y. */
    if ((m_tab_drag_index < index && p.x() - m_pos.y() > mid) ||
        (m_tab_drag_index > index && p.x() - m_pos.y() < mid)) {
        std::swap(m_tab_captions[index], m_tab_captions[m_tab_drag_index]);
        std::swap(m_tab_ids[index], m_tab_ids[m_tab_drag_index]);
        if (Screen *s = screen())
            if (NVGcontext *ctx = s->nvg_context())
                TabWidgetBase::perform_layout(ctx);
        m_tab_drag_index = index;
        m_active_tab = index;
    }
}

void TabWidgetBase::finish_tab_drag(const Vector2i &p, bool cancel) {
    if (m_tab_drag_index < 0)
        return;
    const int id = (m_tab_drag_index < (int) m_tab_ids.size()) ? tab_id(m_tab_drag_index) : -1;
    const bool torn = m_tab_drag_outside;
    m_tab_drag_index = -1;
    m_tab_drag_outside = false;
    m_tab_drag_start = m_tab_drag_end = -1;
    if (Screen *s = screen())
        s->set_tab_drag_ghost("");
    if (torn && id >= 0 && m_tab_drag_callback) {
        const Vector2i origin = parent() ? parent()->absolute_position() : Vector2i(0);
        m_tab_drag_callback(id, p + origin, cancel ? TabDragPhase::Cancel : TabDragPhase::Release);
    }
}

bool TabWidgetBase::mouse_drag_event(const Vector2i &p, const Vector2i &rel,
                                     int button, int modifiers) {
    if (m_tab_drag_index < 0 || (button & (1 << GLFW_MOUSE_BUTTON_1)) == 0)
        return Widget::mouse_drag_event(p, rel, button, modifiers);

    const int tab_height = m_theme
        ? font_size() + 2 * m_theme->m_tab_button_vertical_padding
        : font_size() + 8;
    const int slop = 12;
    const bool near = p.y() > m_pos.y() - slop && p.y() <= m_pos.y() + tab_height + slop
        && p.x() >= m_pos.x() - slop && p.x() < m_pos.x() + m_size.x() + slop;
    if (!m_tab_drag_outside && near) {
        drag_reorder(p);
    } else {
        m_tab_drag_outside = true;
        m_tab_drag_end = p.x();
        if (Screen *s = screen())
            s->set_tab_drag_ghost(m_tab_captions[m_tab_drag_index]);
        if (m_tab_drag_callback && m_tab_drag_index < (int) m_tab_ids.size()) {
            const Vector2i origin = parent() ? parent()->absolute_position() : Vector2i(0);
            m_tab_drag_callback(tab_id(m_tab_drag_index), p + origin, TabDragPhase::Move);
        }
    }
    (void) rel;
    (void) modifiers;
    return true;
}

bool TabWidgetBase::consumes_external_drag_release() const {
    return m_tab_drag_index != -1;
}

void TabWidgetBase::drag_cancel_event() {
    Vector2i p(0);
    if (Screen *s = screen())
        p = parent() ? s->mouse_pos() - parent()->absolute_position() : s->mouse_pos();
    finish_tab_drag(p, true);
}

TabWidget::TabWidget(Widget* parent, const std::string& font)
    : TabWidgetBase(parent, font) { }

void TabWidget::perform_layout(NVGcontext* ctx) {
    //  printf("TabWidget::perform_layout pre. SIze = (%d, %d)\n", SizeDebugPointer->size().x(), SizeDebugPointer->size().y());
    TabWidgetBase::perform_layout(ctx);

    int tab_height = font_size() + 2 * m_theme->m_tab_button_vertical_padding;

    for (Widget* child : m_children) {
        child->set_position(Vector2i(m_padding, m_padding + tab_height + 1));
        child->set_size(m_size - Vector2i(2 * m_padding, 2 * m_padding + tab_height + 1));
        child->perform_layout(ctx);
    }
    //  printf("TabWidget::perform_layout post. SIze = (%d, %d)\n", SizeDebugPointer->size().x(), SizeDebugPointer->size().y());
}

Widget *TabWidget::active_page() const {
    if (tab_count() == 0)
        return nullptr;
    auto it = m_widgets.find(selected_id());
    return it != m_widgets.end() ? it->second : nullptr;
}

void TabWidget::update_visibility() {
    if (tab_count() == 0)
        return;
    for (Widget* child : m_children)
        child->set_visible(false);
    auto it = m_widgets.find(selected_id());
    if (it != m_widgets.end())
        it->second->set_visible(true);
}

Vector2i TabWidget::preferred_size(NVGcontext* ctx) const {
    // Strip height + content height (not max — see perform_layout).
    //
    // Content width/height must be *intrinsic*, not the size last assigned by
    // perform_layout. perform_layout stretches every page to the tab body; empty
    // placeholder pages (e.g. the "+" tab) have no layout, so Widget::preferred_size
    // returns m_size. Maxing over those made preferred size track the current
    // stretched width → Window::m_min_size ratcheted up and blocked horizontal shrink.
    Vector2i base_size = TabWidgetBase::preferred_size(ctx);
    Vector2i content_size(0);

    for (const auto &kv : m_widgets) {
        Widget *page = kv.second;
        if (!page)
            continue;
        // Skip empty placeholders (no layout and no children) — they only exist
        // as tab targets and must not dictate the window floor.
        if (!page->layout() && page->child_count() == 0)
            continue;
        content_size = max(content_size, page->preferred_size(ctx));
    }

    int tab_height = font_size() + 2 * m_theme->m_tab_button_vertical_padding;
    return Vector2i(
        std::max(base_size.x(), content_size.x() + 2 * m_padding),
        tab_height + 1 + content_size.y() + 2 * m_padding
    );
}

int TabWidget::insert_tab(int index, const std::string& caption, Widget* widget) {
    int id = TabWidgetBase::insert_tab(index, caption);
    m_widgets[id] = widget;
    update_visibility();
    return id;
}

int TabWidget::append_tab(const std::string& caption, Widget* widget) {
    widget->set_visible(false);
    int id = TabWidgetBase::append_tab(caption);
    m_widgets[id] = widget;
    update_visibility();
    return id;
}

void TabWidget::remove_tab(int id) {
    TabWidgetBase::remove_tab(id);
    Widget* widget = m_widgets[id];
    m_widgets.erase(id);
    if (m_remove_children)
        remove_child(widget);
}

Widget *TabWidget::tab_contents(int id) const {
    auto it = m_widgets.find(id);
    return it == m_widgets.end() ? nullptr : it->second;
}

int TabWidget::transfer_tab(int id, TabWidget *dest, int index) {
    if (!dest || dest == this)
        return -1;
    auto it = m_widgets.find(id);
    if (it == m_widgets.end() || !it->second)
        return -1;
    Widget *page = it->second;
    const int idx = tab_index(id);
    const bool was_active = idx == m_active_tab;
    const std::string caption = m_tab_captions[idx];

    m_tab_captions.erase(m_tab_captions.begin() + idx);
    m_tab_ids.erase(m_tab_ids.begin() + idx);
    if (idx <= m_active_tab)
        m_active_tab = std::max(0, m_active_tab - 1);
    if (m_tab_ids.empty())
        m_active_tab = 0;
    m_widgets.erase(it);

    page->reparent(dest);
    if (index < 0 || index > dest->tab_count())
        index = dest->tab_count();
    const int nid = dest->insert_tab(index, caption, page);

    update_visibility();
    if (was_active && m_callback && tab_count() > 0)
        m_callback(selected_id());

    auto lay = [](Widget *w) {
        if (Screen *s = w->screen())
            if (NVGcontext *ctx = s->nvg_context())
                w->perform_layout(ctx);
        w->propagate_cache_dirty();
    };
    lay(this);
    lay(dest);
    return nid;
}

NAMESPACE_END(nanogui)
