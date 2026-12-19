/*
    src/imagepanel.cpp -- Image panel widget which shows a number of
    square-shaped icons

    NanoGUI was developed by Wenzel Jakob <wenzel.jakob@epfl.ch>.
    The widget drawing code is based on the NanoVG demo application
    by Mikko Mononen.

    All rights reserved. Use of this source code is governed by a
    BSD-style license that can be found in the LICENSE.txt file.
*/

#include <nanogui/imagepanel.h>
#include <nanogui/opengl.h>
#include <nanogui/screen.h>
#include <nanogui/theme.h>
#include <GLFW/glfw3.h>

NAMESPACE_BEGIN(nanogui)

ImagePanel::ImagePanel(Widget *parent)
    : WidgetCRTP<ImagePanel>(parent), m_thumb_size(64), m_spacing(10), m_margin(10),
      m_mouse_index(-1) {
    DebugName = m_parent->DebugName + ",ImPan";
}

Vector2i ImagePanel::grid_size() const {
    int n_cols = 1 + std::max(0,
        (int) ((m_size.x() - 2 * m_margin - m_thumb_size) /
        (float) (m_thumb_size + m_spacing)));
    int n_rows = ((int) m_images.size() + n_cols - 1) / n_cols;
    return Vector2i(n_cols, n_rows);
}

int ImagePanel::index_for_position(const Vector2i &p) const {
    Vector2f pp = (Vector2f(p - m_pos) - Vector2f(m_margin)) /
                  (float)(m_thumb_size + m_spacing);
    float icon_region = m_thumb_size / (float)(m_thumb_size + m_spacing);
    bool over_image = pp.x() - std::floor(pp.x()) < icon_region &&
                      pp.y() - std::floor(pp.y()) < icon_region;
    Vector2i grid_pos(pp), grid = grid_size();
    over_image &= grid_pos.x() >= 0 && grid_pos.y() >= 0 && pp.x() >= 0 &&
                  pp.y() >= 0 && grid_pos.x() < grid.x() &&
                  grid_pos.y() < grid.y();
    return over_image ? (grid_pos.x() + grid_pos.y() * grid.x()) : -1;
}

bool ImagePanel::mouse_motion_event(const Vector2i &p, const Vector2i & /* rel */,
                                    int /* button */, int /* modifiers */) {
    const int index = index_for_position(p);
    if (index != m_mouse_index) {
        m_mouse_index = index;
        if (Screen *s = screen()) s->redraw();
    }
    return true;
}

bool ImagePanel::mouse_enter_event(const Vector2i &p, bool enter) {
    if (!enter && m_mouse_index != -1) {
        m_mouse_index = -1;
        if (Screen *s = screen()) s->redraw();
    }
    return Widget::mouse_enter_event(p, enter);
}

bool ImagePanel::mouse_button_event(const Vector2i &p, int button, bool down,
                                    int /* modifiers */) {
    if (button != GLFW_MOUSE_BUTTON_1 || !down)
        return true;
    if (!m_focused)
        request_focus();
    int index = index_for_position(p);
    if (index >= 0 && index < (int) m_images.size()) {
        m_cursor = index;
        ref<ImagePanel> self = this;   // the callback may close a popup holding us
        if (m_callback)
            m_callback(index);
    }
    return true;
}

bool ImagePanel::keyboard_event(int key, int scancode, int action, int modifiers) {
    Widget::keyboard_event(key, scancode, action, modifiers);   // repaint
    const int n = (int) m_images.size();
    if (n == 0 || (action != GLFW_PRESS && action != GLFW_REPEAT))
        return false;
    if (Screen *s = screen())
        if (s->m_focus_path.empty() || s->m_focus_path.front() != this)
            return false;

    const int cols = std::max(1, grid_size().x());
    const int rows_per_page = std::max(1, (m_size.y() - 2 * m_margin) / (m_thumb_size + m_spacing));
    int c = m_cursor;
    switch (key) {
        case GLFW_KEY_LEFT:      c = c < 0 ? 0 : c - 1; break;
        case GLFW_KEY_RIGHT:     c = c < 0 ? 0 : c + 1; break;
        case GLFW_KEY_UP:        c = c < 0 ? 0 : (c - cols >= 0 ? c - cols : c); break;
        case GLFW_KEY_DOWN:      c = c < 0 ? 0 : (c + cols < n ? c + cols : c); break;
        case GLFW_KEY_PAGE_UP:   c = std::max(0, (c < 0 ? 0 : c) - cols * rows_per_page); break;
        case GLFW_KEY_PAGE_DOWN: c = std::min(n - 1, (c < 0 ? 0 : c) + cols * rows_per_page); break;
        case GLFW_KEY_HOME:      c = 0; break;
        case GLFW_KEY_END:       c = n - 1; break;
        case GLFW_KEY_ENTER:
        case GLFW_KEY_KP_ENTER:
        case GLFW_KEY_SPACE:
            if (action == GLFW_PRESS && m_cursor >= 0 && m_cursor < n && m_callback) {
                ref<ImagePanel> self = this;
                m_callback(m_cursor);
            }
            return true;
        default:
            return false;
    }
    m_cursor = std::min(std::max(c, 0), n - 1);
    return true;
}

Vector2i ImagePanel::preferred_size(NVGcontext *) const {
    Vector2i grid = grid_size();
    return Vector2i(
        grid.x() * m_thumb_size + (grid.x() - 1) * m_spacing + 2*m_margin,
        grid.y() * m_thumb_size + (grid.y() - 1) * m_spacing + 2*m_margin
    );
}

void ImagePanel::draw(NVGcontext* ctx) {
    Vector2i grid = grid_size();

    for (size_t i = 0; i < m_images.size(); ++i) {
        Vector2i p = m_pos + Vector2i(m_margin) +
            Vector2i((int) i % grid.x(), (int) i / grid.x()) * (m_thumb_size + m_spacing);
        int imgw, imgh;

        nvgImageSize(ctx, m_images[i].first, &imgw, &imgh);
        float iw, ih, ix, iy;
        if (imgw < imgh) {
            iw = m_thumb_size;
            ih = iw * (float)imgh / (float)imgw;
            ix = 0;
            iy = -(ih - m_thumb_size) * 0.5f;
        } else {
            ih = m_thumb_size;
            iw = ih * (float)imgw / (float)imgh;
            ix = -(iw - m_thumb_size) * 0.5f;
            iy = 0;
        }

        NVGpaint img_paint = nvgImagePattern(
            ctx, p.x() + ix, p.y()+ iy, iw, ih, 0, m_images[i].first,
            (m_mouse_index == (int)i || (m_focused && m_cursor == (int)i)) ? 1.0 : 0.7);

        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, p.x(), p.y(), m_thumb_size, m_thumb_size, 5);
        nvgFillPaint(ctx, img_paint);
        nvgFill(ctx);

        NVGpaint shadow_paint =
            nvgBoxGradient(ctx, p.x() - 1, p.y(), m_thumb_size + 2, m_thumb_size + 2, 5, 3,
                           nvgRGBA(0, 0, 0, 128), nvgRGBA(0, 0, 0, 0));
        nvgBeginPath(ctx);
        nvgRect(ctx, p.x()-5,p.y()-5, m_thumb_size+10,m_thumb_size+10);
        nvgRoundedRect(ctx, p.x(),p.y(), m_thumb_size,m_thumb_size, 6);
        nvgPathWinding(ctx, NVG_HOLE);
        nvgFillPaint(ctx, shadow_paint);
        nvgFill(ctx);

        nvgBeginPath(ctx);
        nvgRoundedRect(ctx, p.x()+0.5f,p.y()+0.5f, m_thumb_size-1,m_thumb_size-1, 4-0.5f);
        nvgStrokeWidth(ctx, 1.0f);
        nvgStrokeColor(ctx, nvgRGBA(255,255,255,80));
        nvgStroke(ctx);
    }

    /* Keyboard cursor */
    if (m_focused && m_cursor >= 0 && m_cursor < (int) m_images.size()) {
        Screen *s = screen();
        if (!s || s->m_focus_path.empty() || s->m_focus_path.front() == this) {
            Vector2i p = m_pos + Vector2i(m_margin) +
                Vector2i(m_cursor % grid.x(), m_cursor / grid.x()) * (m_thumb_size + m_spacing);
            m_theme->draw_focus_ring(ctx, p.x(), p.y(), m_thumb_size, m_thumb_size, 5.f);
        }
    }
}

NAMESPACE_END(nanogui)
