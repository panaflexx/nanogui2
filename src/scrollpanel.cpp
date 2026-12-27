/*
    src/ScrollPanel.cpp -- Adds a vertical scrollbar around a widget
    that is too big to fit into a certain area

    NanoGUI was developed by Wenzel Jakob <wenzel.jakob@epfl.ch>.
    The widget drawing code is based on the NanoVG demo application
    by Mikko Mononen.

    All rights reserved. Use of this source code is governed by a
    BSD-style license that can be found in the LICENSE.txt file.
*/

#include <nanogui/scrollpanel.h>
#include <nanogui/screen.h>
#include <nanogui/theme.h>
#include <nanogui/opengl.h>
#include <GLFW/glfw3.h>
#include <cmath>
#include <stdexcept>

NAMESPACE_BEGIN(nanogui)

namespace {
// Flick / momentum scrolling advances in draw(). Parent display lists that
// remain clean skip child draw(), freezing scroll and killing coasting.
// Uncache the ancestor chain so every frame re-enters live painting.
void uncache_scroll_ancestors(Widget* w) {
    for (; w != nullptr; w = w->parent()) {
        if (w->cached())
            w->set_cached(false);
    }
}
} // namespace

ScrollPanel::ScrollPanel(Widget* parent)
    : WidgetCRTP<ScrollPanel>(parent), m_child_preferred_size(Vector2i(0, 0)),
    m_scroll(0.f, 0.f), m_update_layout(false), m_scroll_type(ScrollTypes::Vertical) {
    DebugName = m_parent->DebugName + ",ScrlPnl";
    // Inertia and child offset change every frame; never bake this subtree.
    set_live(true);
    uncache_scroll_ancestors(m_parent);
}

ScrollPanel::ScrollPanel(Widget* parent, ScrollTypes scroll_type)
    : WidgetCRTP<ScrollPanel>(parent), m_child_preferred_size(Vector2i(0, 0)),
    m_scroll(0.f, 0.f), m_update_layout(false), m_scroll_type(scroll_type) {
    DebugName = m_parent->DebugName + ",ScrlPnl";
    set_live(true);
    uncache_scroll_ancestors(m_parent);
}


void ScrollPanel::perform_layout(NVGcontext* ctx) {
    if (m_children.empty())
        return;
    if (m_children.size() > 1)
        throw std::runtime_error("ScrollPanel should have one child.");

    // Honor Widget::set_fill_parent (grow with parent's content area).
    apply_fill_parent();

    Widget* child = m_children[0];
    Vector2i available = m_size;

    // FIRST: Give child the available space as a constraint
    child->set_size(available);
    child->perform_layout(ctx);

    // THEN: Get child's preferred size within that constraint
    Vector2i constrained_preferred = child->preferred_size(ctx);

    // Preserve the pixel scroll offset when the content size changes (e.g. an
    // incrementally populated view), so the viewport does not jump.  m_scroll
    // is a fraction of the scrollable excess; rescale it to the new excess.
    {
        float old_excess_x = (float) (m_child_preferred_size.x() - m_size.x());
        float old_excess_y = (float) (m_child_preferred_size.y() - m_size.y());
        float new_excess_x = (float) (constrained_preferred.x() - m_size.x());
        float new_excess_y = (float) (constrained_preferred.y() - m_size.y());
        if (old_excess_y > 0.f && new_excess_y > 0.f && new_excess_y != old_excess_y)
            m_scroll.y() = std::clamp(m_scroll.y() * old_excess_y / new_excess_y, 0.f, 1.f);
        if (old_excess_x > 0.f && new_excess_x > 0.f && new_excess_x != old_excess_x)
            m_scroll.x() = std::clamp(m_scroll.x() * old_excess_x / new_excess_x, 0.f, 1.f);
    }

    // Update stored preferred size for scrolling calculations
    m_child_preferred_size = constrained_preferred;

    // Grow the child only along axes that can actually scroll. A vertical-only
    // panel that adopts the child's unconstrained width lets HTML tables
    // become window-sized and, if a scissor is lost, paint over sibling panes.
    int child_height = available.y();
    int child_width = available.x();
    if (VScrollable() && constrained_preferred.y() > available.y())
        child_height = constrained_preferred.y();
    if (HScrollable() && constrained_preferred.x() > available.x())
        child_width = constrained_preferred.x();

    // Position child for scroll amount
    int offset_x = HScrollable() && constrained_preferred.x() > available.x()
        ? -(int)(m_scroll.x() * (constrained_preferred.x() - available.x()))
        : 0;
    int offset_y = VScrollable() && constrained_preferred.y() > available.y()
        ? -(int)(m_scroll.y() * (constrained_preferred.y() - available.y()))
        : 0;

    child->set_position(Vector2i(offset_x, offset_y));
    child->set_size(Vector2i(child_width, child_height));

    // Final layout with correct size and position
    child->perform_layout(ctx);
}

// FIXME: Need to be able to capture side-scroll events DOES NOT WORK WITH TEXTBOX (focus problem)
bool ScrollPanel::keyboard_event(int key, int scancode, int action, int modifiers) {
    if (m_children.empty() || !m_children[0])
        return Widget::keyboard_event(key, scancode, action, modifiers);
    Widget *child = m_children[0];

    const bool vertical = key == GLFW_KEY_UP || key == GLFW_KEY_DOWN ||
                          key == GLFW_KEY_PAGE_UP || key == GLFW_KEY_PAGE_DOWN ||
                          key == GLFW_KEY_HOME || key == GLFW_KEY_END;
    const bool horizontal = key == GLFW_KEY_LEFT || key == GLFW_KEY_RIGHT;
    const bool plain = (modifiers & (GLFW_MOD_CONTROL | GLFW_MOD_ALT | GLFW_MOD_SUPER)) == 0;
    if (!(vertical || horizontal) || !plain ||
        (action != GLFW_PRESS && action != GLFW_REPEAT))
        /* Not a scroll key: hand it on, as this panel always has */
        return child->keyboard_event(key, scancode, action, modifiers);

    /* Keys reach ancestors before the focused widget. Offer a scroll key to
       the focused widget inside first, so lists and editors keep it. */
    if (Screen *scr = screen(); scr && !scr->m_focus_path.empty()) {
        Widget *leaf = scr->m_focus_path.front();
        bool inside = false;
        for (Widget *w = leaf ? leaf->parent() : nullptr; w; w = w->parent())
            if (w == this) { inside = true; break; }
        if (inside && leaf->focused() &&
            leaf->keyboard_event(key, scancode, action, modifiers)) {
            leaf->propagate_cache_dirty();
            return true;
        }
    }

    const float range_y = (float) (m_child_preferred_size.y() - m_size.y());
    const float range_x = (float) (m_child_preferred_size.x() - m_size.x());
    const float line = 40.0f;
    /* Inertia covers v / 8 pixels before it stops (draw()'s decay), so a
       velocity of 8 * d glides exactly d. */
    auto glide_y = [&](float d) { m_vel_y = 8.0f * d; };
    auto glide_x = [&](float d) { m_vel_x = 8.0f * d; };

    if (vertical) {
        if (!VScrollable() || range_y <= 0.f)
            return false;
        const float cur = m_scroll.y() * range_y;
        switch (key) {
            case GLFW_KEY_UP:        glide_y(-line); break;
            case GLFW_KEY_DOWN:      glide_y(line); break;
            case GLFW_KEY_PAGE_UP:   glide_y(-(float) m_size.y() * 0.9f); break;
            case GLFW_KEY_PAGE_DOWN: glide_y((float) m_size.y() * 0.9f); break;
            case GLFW_KEY_HOME:      glide_y(-cur); break;
            case GLFW_KEY_END:       glide_y(range_y - cur); break;
        }
    } else {
        if (!HScrollable() || range_x <= 0.f)
            return false;
        glide_x(key == GLFW_KEY_LEFT ? -line : line);
    }
    propagate_cache_dirty();
    if (Screen *scr = screen())
        scr->redraw();
    return true;
}

Vector2i ScrollPanel::preferred_size(NVGcontext* ctx) const {
    if (m_children.empty())
        return Vector2i(0);
    return m_children[0]->preferred_size(ctx) + Vector2i(12, 0);
}

bool ScrollPanel::drag_motion_event(const Vector2i& p, DragEvent& e) {
    const int edge = 24;
    const float speed = 800.0f;     // px/s at the edge
    int y = p.y() - m_pos.y();
    int dir = y < edge ? -1 : (y > m_size.y() - edge ? 1 : 0);
    float range = (float) (m_child_preferred_size.y() - m_size.y());
    if (dir != 0 && VScrollable() && range > 0.f &&
        !(dir < 0 && m_scroll.y() <= 0.f) && !(dir > 0 && m_scroll.y() >= 1.f)) {
        double now = glfwGetTime();
        float dt = m_autoscroll_t > 0.0 ? std::min((float) (now - m_autoscroll_t), 0.05f) : 0.f;
        m_autoscroll_t = now;
        m_scroll.y() = std::clamp(m_scroll.y() + dir * speed * dt / range, 0.f, 1.f);
        propagate_cache_dirty();
        e.autoscroll = true;
    } else {
        m_autoscroll_t = 0.0;
    }
    return Widget::drag_motion_event(p, e);
}

bool ScrollPanel::mouse_drag_event(const Vector2i& p, const Vector2i& rel, int button, int modifiers) {
    if (m_scrolling_y) m_vel_y = 0.0f;
    if (m_scrolling_x) m_vel_x = 0.0f;

    if ((m_scrolling_y || m_scrolling_x) && !m_children.empty() && (m_child_preferred_size.y() > m_size.y() || m_child_preferred_size.x() > m_size.x())) {
        if (m_scrolling_y && m_child_preferred_size.y() > m_size.y() && VScrollable())
        {
            float scrollh = height() * std::min(1.f, height() / (float)m_child_preferred_size.y());
            m_scroll.y() = std::max(0.f, std::min(1.f, m_scroll.y() + rel.y() / (m_size.y() - 8.f - scrollh)));
        }
        if (m_scrolling_x && m_child_preferred_size.x() > m_size.x() && HScrollable())
        {
            float scrollw = width() * std::min(1.f, width() / (float)m_child_preferred_size.x());
            m_scroll.x() = std::max(0.f, std::min(1.f, m_scroll.x() + rel.x() / (m_size.x() - 8.f - scrollw)));
        }
        m_update_layout = true;
        return true;
    }
    return Widget::mouse_drag_event(p, rel, button, modifiers);
}

bool ScrollPanel::mouse_button_event(const Vector2i& p, int button, bool down, int modifiers) {

    bool OverVertical = m_child_preferred_size.y() > m_size.y() &&
        p.x() > m_pos.x() + m_size.x() - 13 &&
        p.x() < m_pos.x() + m_size.x() - 4;
    bool OverHorizontal = m_child_preferred_size.x() > m_size.x() &&
        p.y() > m_pos.y() + m_size.y() - 13 &&
        p.y() < m_pos.y() + m_size.y() - 4;
    if (down && button == GLFW_MOUSE_BUTTON_1 && !m_children.empty() && VScrollable() && OverVertical) {

        m_scrolling_y = true;
        m_vel_y = 0.0f; m_vel_x = 0.0f;

        int scrollh = (int)(height() *
            std::min(1.f, height() / (float)m_child_preferred_size.y()));
        int start = (int)(m_pos.y() + 4 + 1 + (m_size.y() - 8 - scrollh) * m_scroll.y());

        float delta = 0.f;

        if (p.y() < start)
            delta = -m_size.y() / (float)m_child_preferred_size.y();
        else if (p.y() > start + scrollh)
            delta = m_size.y() / (float)m_child_preferred_size.y();

        m_scroll.y() = std::max(0.f, std::min(1.f, m_scroll.y() + delta * 0.98f));

        m_children[0]->set_position(
            Vector2i(0, -m_scroll.y() * (m_child_preferred_size.y() - m_size.y())));
        m_update_layout = true;
        return true;
    }
    else m_scrolling_y = false;
    if (down && button == GLFW_MOUSE_BUTTON_1 && !m_children.empty() && HScrollable() && OverHorizontal) {

        m_scrolling_x = true;
        m_vel_y = 0.0f; m_vel_x = 0.0f;
        int scrollw = (int)(width() *
            std::min(1.f, width() / (float)m_child_preferred_size.x()));
        int start = (int)(m_pos.x() + 4 + 1 + (m_size.x() - 8 - scrollw) * m_scroll.x());

        float delta = 0.f;

        if (p.x() < start)
            delta = -m_size.x() / (float)m_child_preferred_size.x();
        else if (p.x() > start + scrollw)
            delta = m_size.x() / (float)m_child_preferred_size.x();

        m_scroll.x() = std::max(0.f, std::min(1.f, m_scroll.x() + delta * 0.98f));

        m_children[0]->set_position(
            Vector2i(0, -m_scroll.x() * (m_child_preferred_size.x() - m_size.x())));
        m_update_layout = true;
        return true;
    }
    else m_scrolling_x = false;
    if (OverVertical || OverHorizontal)//if mouse is on scrollbar, dont check the other widgets

        return true;
    if (Widget::mouse_button_event(p, button, down, modifiers))
        return true;

    return false;
}

bool ScrollPanel::scroll_event(const Vector2i& p, const Vector2f& rel) {
    /* A focused widget under the pointer (a number field being edited)
     * takes the wheel before the panel scrolls. */
    if (Widget *w = find_widget(p); w && w != this && w->focused() &&
        Widget::scroll_event(p, rel))
        return true;
    bool used = false;
    if (!m_children.empty() && m_child_preferred_size.y() > m_size.y() && VScrollable() && rel.y() != 0.f) {
        m_vel_y = std::clamp(m_vel_y - rel.y() * (float)m_size.y() * 0.6f, -3500.f, 3500.f);
        used = true;
    }
    if (!m_children.empty() && m_child_preferred_size.x() > m_size.x() && HScrollable() && rel.y() != 0.f) {
        m_vel_x = std::clamp(m_vel_x - rel.y() * (float)m_size.x() * 0.6f, -3500.f, 3500.f);
        used = true;
    }
    if (!m_children.empty() && m_child_preferred_size.x() > m_size.x() && HScrollable() && rel.x() != 0.f) {
        m_vel_x = std::clamp(m_vel_x - rel.x() * (float)m_size.x() * 0.6f, -3500.f, 3500.f);
        used = true;
    }
    if (used) {
        propagate_cache_dirty();
        screen()->redraw();
        return true;
    }
    return Widget::scroll_event(p, rel);
}

void ScrollPanel::draw(NVGcontext* ctx) {
    if (m_children.empty())
        return;
    Widget* child = m_children[0];

    // ---- Inertia integration ----
    {
        double now = glfwGetTime();
        float dt = (m_last_t > 0.0) ? std::min((float)(now - m_last_t), 0.05f) : 0.0f;
        m_last_t = now;
        bool moving = false;

        if (std::abs(m_vel_y) > 0.5f && VScrollable() && m_child_preferred_size.y() > m_size.y()) {
            float range = (float)(m_child_preferred_size.y() - m_size.y());
            float cur   = m_scroll.y() * range + m_vel_y * dt;
            cur = std::clamp(cur, 0.f, range);
            m_scroll.y() = cur / range;
            if (cur <= 0.f || cur >= range) m_vel_y = 0.f;
            else {
                m_vel_y *= std::exp(-8.0f * dt);
                if (std::abs(m_vel_y) < 0.5f) m_vel_y = 0.f;
            }
            moving = true;
        }
        if (std::abs(m_vel_x) > 0.5f && HScrollable() && m_child_preferred_size.x() > m_size.x()) {
            float range = (float)(m_child_preferred_size.x() - m_size.x());
            float cur   = m_scroll.x() * range + m_vel_x * dt;
            cur = std::clamp(cur, 0.f, range);
            m_scroll.x() = cur / range;
            if (cur <= 0.f || cur >= range) m_vel_x = 0.f;
            else {
                m_vel_x *= std::exp(-8.0f * dt);
                if (std::abs(m_vel_x) < 0.5f) m_vel_x = 0.f;
            }
            moving = true;
        }
        if (moving) {
            m_update_layout = true;
            propagate_cache_dirty();
            screen()->redraw();
        }
    }

    // Scroll only moves the child; do not re-run layout (would thrash display lists).
    // Full layout runs from ScrollPanel::perform_layout when the panel size changes.
    m_update_layout = false;

    int yoffset = 0, xoffset = 0;
    if (m_child_preferred_size.y() > m_size.y() && VScrollable())
        yoffset = -(int)(m_scroll.y() * (m_child_preferred_size.y() - m_size.y()));
    if (m_child_preferred_size.x() > m_size.x() && HScrollable())
        xoffset = -(int)(m_scroll.x() * (m_child_preferred_size.x() - m_size.x()));

    child->set_position(Vector2i(xoffset, yoffset));

    // Draw child, clipped to full panel area (scrollbar overlays)
    nvgSave(ctx);
    nvgTranslate(ctx, m_pos.x(), m_pos.y());
    nvgIntersectScissor(ctx, 0, 0, (float)m_size.x(), (float)m_size.y());
    if (child->visible() &&
        !(child->live() && nvgIsRecordingDisplayList(ctx)))
        child->draw(ctx);
    nvgRestore(ctx);

    // ---- macOS overlay pill scrollbar (no track drawn) ----
    constexpr float SB_W      = 5.0f;
    constexpr float SB_MARGIN = 3.0f;
    constexpr float SB_MIN    = 28.0f;
    Color thumb_idle   = m_theme ? m_theme->m_scrollbar_thumb        : Color(150, 180);
    Color thumb_active = m_theme ? m_theme->m_scrollbar_thumb_active : Color(100, 230);

    if (m_child_preferred_size.y() > m_size.y() && VScrollable()) {
        float vis   = (float)m_size.y() / (float)m_child_preferred_size.y();
        float th    = std::max(SB_MIN, (float)m_size.y() * vis);
        float track = (float)m_size.y() - th;
        float ty    = m_pos.y() + m_scroll.y() * track;
        float tx    = m_pos.x() + (float)m_size.x() - SB_W - SB_MARGIN;
        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, tx, ty + 3.f, SB_W, th - 6.f, SB_W * 0.5f);
        nvgFillColor(ctx, m_scrolling_y ? thumb_active : thumb_idle);
        nvgFill(ctx);
    }
    if (m_child_preferred_size.x() > m_size.x() && HScrollable()) {
        float vis   = (float)m_size.x() / (float)m_child_preferred_size.x();
        float tw    = std::max(SB_MIN, (float)m_size.x() * vis);
        float track = (float)m_size.x() - tw;
        float tx    = m_pos.x() + m_scroll.x() * track;
        float ty    = m_pos.y() + (float)m_size.y() - SB_W - SB_MARGIN;
        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, tx + 3.f, ty, tw - 6.f, SB_W, SB_W * 0.5f);
        nvgFillColor(ctx, m_scrolling_x ? thumb_active : thumb_idle);
        nvgFill(ctx);
    }
}

NAMESPACE_END(nanogui)
