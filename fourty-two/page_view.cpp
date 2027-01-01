/*
 * fourty-two/page_view.cpp — DomDocument -> NanoGUI widget tree builder,
 * viewport-culled painter, HTML forms, and event dispatch.
 */
#include "page_view.h"
#include "url.h"

#include <nanogui/button.h>
#include <nanogui/checkbox.h>
#include <nanogui/layout.h>
#include <nanogui/menu.h>
#include <nanogui/screen.h>
#include <nanogui/scrollpanel.h>
#include <nanogui/textbox.h>
#include <nanogui/zoomscrollpanel.h>
#include <GLFW/glfw3.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace ft {

using namespace nanogui;

static Vector2i visual_screen_pos(const Widget *w, const Vector2i &logical_abs) {
    const ZoomScrollPanel *zsp = nullptr;
    for (const Widget *p = w; p && !zsp; p = p->parent())
        zsp = dynamic_cast<const ZoomScrollPanel *>(p);
    if (!zsp) return logical_abs;
    Vector2i zsp_abs = zsp->absolute_position();
    Vector2i rel = logical_abs - zsp_abs;
    double z = zsp->zoom();
    auto pan = zsp->pan_offset();
    return zsp_abs + Vector2i(
        (int)std::lround(pan.x() + rel.x() * z),
        (int)std::lround(pan.y() + rel.y() * z));
}

class PageBlock;
static std::string ancestor_block_link(const Widget *from);
static bool ancestor_block_pointer(const Widget *from);

// ---------------------------------------------------------------------------
// ContentEditableBox: TextBox subclass for contenteditable="true" (e.g. CM6)
// Dispatches Enter/Escape KeyboardEvents cleanly after syncing text to JS.
// ---------------------------------------------------------------------------
class ContentEditableBox : public TextBox {
public:
    ContentEditableBox(Widget *parent, const std::string &value, const std::string &placeholder)
        : TextBox(parent, value, placeholder) {}

    DomNode *m_dom = nullptr;
    std::function<void(const std::string &)> on_sync;
    std::function<void(const std::string &)> on_live_text;
    std::function<bool(const std::string &type, const std::string &key,
                       bool shift, bool ctrl, bool meta, bool alt)> on_key;
    std::function<void(const Vector2i &p_in_parent, bool down, int mods)> on_pointer;

    bool mouse_button_event(const Vector2i &p, int button, bool down, int modifiers) override {
        if (button == GLFW_MOUSE_BUTTON_LEFT && on_pointer)
            on_pointer(p, down, modifiers);
        return TextBox::mouse_button_event(p, button, down, modifiers);
    }

    bool keyboard_event(int key, int scancode, int action, int modifiers) override {
        if (m_editable && focused() && action == GLFW_PRESS &&
            (key == GLFW_KEY_ENTER || key == GLFW_KEY_KP_ENTER)) {
            bool shift = (modifiers & GLFW_MOD_SHIFT) != 0;
            bool ctrl  = (modifiers & GLFW_MOD_CONTROL) != 0;
            bool meta  = (modifiers & GLFW_MOD_SUPER) != 0;
            bool alt   = (modifiers & GLFW_MOD_ALT) != 0;
            if (m_valid_format)
                m_value = m_value_temp;
            m_committed = true;
            if (on_sync) on_sync(m_value);
            if (on_key) on_key("keydown", "Enter", shift, ctrl, meta, alt);
            propagate_cache_dirty();
            return true;
        }
        if (m_editable && focused() && action == GLFW_PRESS && key == GLFW_KEY_ESCAPE) {
            if (on_key) on_key("keydown", "Escape", false, false, false, false);
        }
        bool handled = TextBox::keyboard_event(key, scancode, action, modifiers);
        if (handled && focused() && on_live_text)
            on_live_text(m_value_temp);
        return handled;
    }

    bool keyboard_character_event(unsigned int codepoint) override {
        bool handled = TextBox::keyboard_character_event(codepoint);
        if (handled && focused() && on_live_text)
            on_live_text(m_value_temp);
        return handled;
    }
};

// ---------------------------------------------------------------------------
// StyledInputBox: TextBox subclass for HTML <input> with CSS border, live
// keystroke sync (for React/Svelte controlled inputs), and focus preservation.
// ---------------------------------------------------------------------------
class StyledInputBox : public TextBox {
public:
    StyledInputBox(Widget *parent, const std::string &value, const std::string &placeholder)
        : TextBox(parent, value, placeholder) {}

    DomNode *m_dom = nullptr;
    bool m_has_border = false;
    float m_border_w = 1.0f;
    float m_border_r = 8.0f;
    NVGcolor m_border_col = nvgRGBA(0, 0, 0, 0);
    std::function<void(const std::string &)> on_live_text;
    std::function<void(const std::string &)> on_enter;
    std::function<void(bool)>                on_focus;

    int saved_cursor_pos() const { return m_cursor_pos; }
    void restore_cursor_pos(int pos) {
        m_cursor_pos = (pos < 0) ? kCursorEnd : pos;
        m_selection_pos = kNoCursor;
    }

    bool focus_event(bool focused) override {
        bool was = m_focused;
        bool handled = TextBox::focus_event(focused);
        if (focused && m_cursor_pos == kNoCursor)
            m_cursor_pos = kCursorEnd;
        if (was != m_focused && on_focus)
            on_focus(m_focused);
        return handled;
    }

    bool mouse_button_event(const Vector2i &p, int button, bool down, int modifiers) override {
        bool handled = TextBox::mouse_button_event(p, button, down, modifiers);
        if (button == GLFW_MOUSE_BUTTON_1 && m_editable)
            return true;
        return handled;
    }

    bool keyboard_event(int key, int scancode, int action, int modifiers) override {
        if (m_editable && focused() && action == GLFW_PRESS &&
            (key == GLFW_KEY_ENTER || key == GLFW_KEY_KP_ENTER)) {
            if (m_valid_format)
                m_value = m_value_temp;
            m_committed = true;
            if (on_enter) on_enter(m_value);
            propagate_cache_dirty();
            return true;
        }
        std::string prev = m_value_temp;
        bool handled = TextBox::keyboard_event(key, scancode, action, modifiers);
        if (handled && focused() && m_value_temp != prev && on_live_text)
            on_live_text(m_value_temp);
        return handled;
    }

    bool keyboard_character_event(unsigned int codepoint) override {
        std::string prev = m_value_temp;
        bool handled = TextBox::keyboard_character_event(codepoint);
        if (handled && focused() && m_value_temp != prev && on_live_text)
            on_live_text(m_value_temp);
        return handled;
    }

    void draw(NVGcontext *ctx) override {
        TextBox::draw(ctx);
        if (m_has_border && m_border_col.a > 0.01f && !focused()) {
            float fx = (float)m_pos.x() + 0.5f, fy = (float)m_pos.y() + 0.5f;
            float fw = (float)m_size.x() - 1.f, fh = (float)m_size.y() - 1.f;
            float cr = std::min(m_border_r > 0.f ? m_border_r : 8.f, fh * 0.5f);
            nvgBeginPath(ctx);
            nvgRoundedRect(ctx, fx, fy, fw, fh, cr);
            nvgStrokeWidth(ctx, std::clamp(m_border_w, 1.f, 3.f));
            nvgStrokeColor(ctx, m_border_col);
            nvgStroke(ctx);
        }
    }
};

// ---------------------------------------------------------------------------
// PageText: renders a nanogui::Document (paragraphs, styled runs, links, imgs)
// ---------------------------------------------------------------------------
class PageText : public Widget {
public:
    Document    m_doc;
    NVGcolor    m_bg = nvgRGBA(0, 0, 0, 0);
    int         m_measured_w = -1;
    int         m_measured_h = 0;
    int         m_natural_w  = -1;
    float       m_img_max_w  = 0.0f;
    float       m_img_max_h  = 0.0f;
    std::unordered_map<std::string, DomNode *> m_link_nodes;

    PageText(Widget *parent, Document &&doc, NVGcolor bg = nvgRGBA(0, 0, 0, 0))
        : Widget(parent), m_doc(std::move(doc)), m_bg(bg) {
        set_live(true);
    }

    PageView *owner() const {
        for (const Widget *p = parent(); p; p = p->parent())
            if (auto *pv = dynamic_cast<const PageView *>(p))
                return const_cast<PageView *>(pv);
        return nullptr;
    }

    void measure(NVGcontext *ctx, int w) {
        w = std::max(w, 16);
        if (w == m_measured_w && m_measured_h > 0 && !m_doc.layoutDirty())
            return;
        m_doc.contentWidth = (float)w;
        m_doc.markLayoutDirty();
        m_doc.layout_only = true;
        m_doc.draw(ctx, 0.f, 0.f);
        m_doc.layout_only = false;
        m_measured_h = (int)std::ceil(m_doc.last_drawn_height);
        m_measured_w = w;
    }

    int parent_content_w() const {
        const Widget *p = parent();
        if (!p || p->size().x() <= 0) return 0;
        int cw = p->size().x();
        if (auto *fl = dynamic_cast<const FlexLayout *>(p->layout()))
            cw -= 2 * fl->margin() + fl->padding_x() + fl->padding_right();
        return std::max(cw, 16);
    }

    Vector2i preferred_size(NVGcontext *ctx) const override {
        return preferred_size_for_width(ctx, parent_content_w());
    }

    Vector2i preferred_size_for_width(NVGcontext *ctx, int avail_w) const override {
        int cap = avail_w > 16 ? avail_w : 760;
        PageText *self = const_cast<PageText *>(this);
        if (self->m_natural_w < 0) {
            int n = ctx ? (int)std::ceil(self->m_doc.measure_natural_width(ctx)) : 0;
            if (n > 0) n += 4;
            self->m_natural_w = std::max(n, 1);
        }
        bool stretch_col = false;
        if (parent()) {
            if (auto *fl = dynamic_cast<const FlexLayout *>(parent()->layout())) {
                FlexDirection d = fl->direction();
                stretch_col = (d == FlexDirection::Column || d == FlexDirection::ColumnReverse) &&
                              fl->align_items() == AlignItems::Stretch;
            }
        }
        int w = (stretch_col && avail_w > 16)
                    ? cap
                    : std::min(std::max(self->m_natural_w, 16), cap);
        self->measure(ctx, w);
        return Vector2i(std::min(self->m_natural_w, cap), std::max(m_measured_h, 1));
    }

    virtual void draw_culled(NVGcontext *ctx, int vis_y0, int vis_y1, bool cull) {
        if (nvgIsRecordingDisplayList(ctx)) return;
        float x = (float)m_pos.x(), y = (float)m_pos.y();
        if (m_bg.a > 0.f) {
            nvgBeginPath(ctx);
            nvgRect(ctx, x, y, (float)m_size.x(), (float)m_size.y());
            nvgFillColor(ctx, m_bg);
            nvgFill(ctx);
        }
        int w = std::max(m_size.x(), 16);
        if (w != m_measured_w || m_doc.layoutDirty() || m_doc.m_rich_layout.empty()) {
            nvgSave(ctx);
            nvgResetTransform(ctx);
            measure(ctx, w);
            nvgRestore(ctx);
        }
        m_doc.contentWidth = (float)w;
        m_doc.clip_y_min = cull ? (float)(vis_y0 - 32) : -1e9f;
        m_doc.clip_y_max = cull ? (float)(vis_y1 + 32) :  1e9f;
        m_doc.draw(ctx, x, y);

        int h = (int)std::ceil(m_doc.last_drawn_height);
        if (w != m_measured_w || h != m_measured_h) {
            m_measured_w = w;
            m_measured_h = h;
            if (PageView *pv = owner()) pv->request_reflow();
        }
    }

    void draw(NVGcontext *ctx) override {
        draw_culled(ctx, 0, 0, false);
    }

    std::string hit_url(const Vector2i &p) const {
        if (m_doc.m_rich_layout.empty()) return {};
        float x = (float)p.x() - (float)m_pos.x() + m_doc.m_layout_origin_x;
        float y = (float)p.y() - (float)m_pos.y() + m_doc.m_layout_origin_y;
        for (const auto &rl : m_doc.m_rich_layout) {
            if (y >= rl.y_top - 2 && y < rl.y_bottom + 2) {
                if (rl.para_idx < m_doc.paragraphs.size()) {
                    const auto &para = m_doc.paragraphs[rl.para_idx];
                    if (para->isImage && !para->linkUrl.empty())
                        return para->linkUrl;
                }
                for (const auto &w : rl.words) {
                    if (!w.linkUrl.empty() && x >= w.x - 2 && x < w.x + w.advance + 2)
                        return w.linkUrl;
                }
                break;
            }
        }
        return {};
    }

    std::string hit_image(const Vector2i &p) const {
        if (m_doc.m_rich_layout.empty()) return {};
        float x = (float)p.x() - (float)m_pos.x() + m_doc.m_layout_origin_x;
        float y = (float)p.y() - (float)m_pos.y() + m_doc.m_layout_origin_y;
        for (const auto &rl : m_doc.m_rich_layout) {
            if (y >= rl.y_top - 2 && y < rl.y_bottom + 2) {
                if (rl.para_idx < m_doc.paragraphs.size()) {
                    const auto &para = m_doc.paragraphs[rl.para_idx];
                    if (para->isImage && !para->image_src.empty())
                        return para->image_src;
                    // Inline image run?
                    for (const auto &w : rl.words) {
                        if (w.image > 0 && x >= w.x - 2 && x < w.x + w.advance + 2) {
                            for (const auto &r : para->runs) {
                                if (r.isImageRun && r.image == w.image && !r.image_src.empty())
                                    return r.image_src;
                            }
                        }
                    }
                }
                break;
            }
        }
        return {};
    }

    bool focus_event(bool) override { return false; }

    bool mouse_motion_event(const Vector2i &p, const Vector2i &rel, int b, int m) override {
        std::string u = hit_url(p);
        if (u.empty()) u = ancestor_block_link(parent());
        bool ptr = !u.empty() || ancestor_block_pointer(parent());
        set_cursor(ptr ? Cursor::Hand : Cursor::Arrow);
        if (PageView *pv = owner()) pv->notify_hover(u);
        return ptr || Widget::mouse_motion_event(p, rel, b, m);
    }

    bool mouse_enter_event(const Vector2i &p, bool enter) override {
        if (!enter) {
            set_cursor(Cursor::Arrow);
            if (PageView *pv = owner()) pv->notify_hover("");
        } else {
            std::string u = hit_url(p);
            if (u.empty()) u = ancestor_block_link(parent());
            bool ptr = !u.empty() || ancestor_block_pointer(parent());
            set_cursor(ptr ? Cursor::Hand : Cursor::Arrow);
            if (PageView *pv = owner()) pv->notify_hover(u);
        }
        return Widget::mouse_enter_event(p, enter);
    }

    bool mouse_button_event(const Vector2i &p, int button, bool down, int mods) override {
        if (down && button == GLFW_MOUSE_BUTTON_RIGHT) {
            if (PageView *pv = owner()) {
                ContextHit hit;
                hit.image_url = hit_image(p);
                hit.link_url = hit_url(p);
                if (hit.link_url.empty()) hit.link_url = ancestor_block_link(parent());
                Vector2i logical_abs = (parent() ? parent()->absolute_position() : Vector2i(0, 0)) + p;
                hit.screen_pos = visual_screen_pos(this, logical_abs);
                pv->notify_context_menu(hit);
                return true;
            }
        }
        if (down && button == GLFW_MOUSE_BUTTON_LEFT) {
            // Let enclosing PageBlock handle <label> click-to-focus without blurring first
            return false;
        }
        if (!down && (button == GLFW_MOUSE_BUTTON_LEFT || button == GLFW_MOUSE_BUTTON_MIDDLE)) {
            std::string u = hit_url(p);
            if (!u.empty()) {
                if (PageView *pv = owner()) {
                    bool new_tab = (button == GLFW_MOUSE_BUTTON_MIDDLE) ||
                                   ((mods & SYSTEM_COMMAND_MOD) != 0);
                    DomNode *an = nullptr;
                    auto it = m_link_nodes.find(u);
                    if (it != m_link_nodes.end()) an = it->second;
                    pv->handle_link_click(an, u, new_tab);
                    return true;
                }
            }
        }
        return false;
    }
};

static uint64_t g_page_layout_epoch = 1;

// ---------------------------------------------------------------------------
// PageBlock: CSS box container (bg, border, radius, margin, clip, link/click)
// ---------------------------------------------------------------------------
class PageBlock : public Widget {
public:
    DomNode    *m_dom = nullptr;
    NVGcolor    m_bg = nvgRGBA(0, 0, 0, 0);
    float       m_radius = 0.0f;
    float       m_border_t = 0, m_border_r = 0, m_border_b = 0, m_border_l = 0;
    NVGcolor    m_border_color = nvgRGBA(0, 0, 0, 0);
    int         m_bg_image = 0;
    std::string m_bg_image_src;
    bool        m_bg_cover = false;
    bool        m_bg_auto_aspect = false;
    bool        m_bg_pos_top = false;
    bool        m_bg_pos_right = false;
    bool        m_has_shadow = false;
    float       m_shadow_x = 0.0f, m_shadow_y = 0.0f, m_shadow_blur = 0.0f;
    NVGcolor    m_shadow_color = nvgRGBA(0, 0, 0, 0);
    std::string m_link_url;
    bool        m_clip = false;
    bool        m_is_button = false;
    bool        m_is_submit = false;
    bool        m_cursor_pointer = false;
    bool        m_is_menu_item = false;
    bool        m_elevated = false;
    bool        m_hovered = false;
    int         m_mar_t = 0, m_mar_r = 0, m_mar_b = 0, m_mar_l = 0;
    mutable uint64_t m_pref_epoch = 0;
    mutable int      m_pref_w[4]  = { -1, -1, -1, -1 };
    mutable Vector2i m_pref_v[4]  = {};
    mutable uint8_t  m_pref_count = 0;

    explicit PageBlock(Widget *parent, DomNode *dom = nullptr)
        : Widget(parent), m_dom(dom) {
        set_live(true);
    }

    PageView *owner() const {
        for (const Widget *p = parent(); p; p = p->parent())
            if (auto *pv = dynamic_cast<const PageView *>(p))
                return const_cast<PageView *>(pv);
        return nullptr;
    }

    Vector2i preferred_size(NVGcontext *ctx) const override {
        return preferred_size_for_width(ctx, m_size.x() > 0 ? m_size.x() : 0);
    }

    Vector2i preferred_size_for_width(NVGcontext *ctx, int avail_w) const override {
        int cap = avail_w;
        if (m_max_size.x() > 0)
            cap = (cap > 0) ? std::min(cap, m_max_size.x()) : m_max_size.x();
        if (ctx && m_layout && cap > 0) {
            if (m_pref_epoch != g_page_layout_epoch) {
                m_pref_epoch = g_page_layout_epoch;
                m_pref_count = 0;
            } else {
                for (uint8_t i = 0; i < m_pref_count; ++i) {
                    if (m_pref_w[i] == cap)
                        return m_pref_v[i];
                }
            }
        }
        Vector2i p = (cap > 0 && m_layout)
            ? Widget::preferred_size_for_width(ctx, cap)
            : Widget::preferred_size(ctx);
        if (m_min_size.x() > 0) p.x() = std::max(p.x(), m_min_size.x());
        if (m_min_size.y() > 0) p.y() = std::max(p.y(), m_min_size.y());
        if (m_max_size.x() > 0) p.x() = std::min(p.x(), m_max_size.x());
        if (m_max_size.y() > 0) p.y() = std::min(p.y(), m_max_size.y());
        if (ctx && m_layout && cap > 0) {
            uint8_t idx = (m_pref_count < 4) ? m_pref_count++ : 3;
            m_pref_w[idx] = cap;
            m_pref_v[idx] = p;
        }
        return p;
    }

    void draw_box_bg(NVGcontext *ctx) {
        float x = (float)m_pos.x(), y = (float)m_pos.y();
        float w = (float)m_size.x(), h = (float)m_size.y();
        if (w <= 0 || h <= 0) return;

        float r = (m_radius > 0.f) ? std::min(m_radius, std::min(w, h) * 0.5f) : 0.f;
        if (m_has_shadow && m_shadow_color.a > 0.01f) {
            float blur = std::clamp(m_shadow_blur, 4.f, 40.f);
            NVGpaint sh = nvgBoxGradient(ctx, x + m_shadow_x, y + m_shadow_y, w, h, r, blur,
                                         m_shadow_color, nvgRGBA(0, 0, 0, 0));
            nvgBeginPath(ctx);
            nvgRect(ctx, x + m_shadow_x - blur, y + m_shadow_y - blur,
                    w + blur * 2.f, h + blur * 2.f);
            nvgFillPaint(ctx, sh);
            nvgFill(ctx);
        } else if (m_elevated && m_bg.a > 0.01f) {
            NVGpaint sh = nvgBoxGradient(ctx, x, y + 3.f, w, h, r, 14.f,
                                         nvgRGBA(0, 0, 0, 52), nvgRGBA(0, 0, 0, 0));
            nvgBeginPath(ctx);
            nvgRect(ctx, x - 16.f, y - 10.f, w + 32.f, h + 32.f);
            nvgFillPaint(ctx, sh);
            nvgFill(ctx);
        }
        if (m_bg.a > 0.f) {
            nvgBeginPath(ctx);
            if (r > 0.f) nvgRoundedRect(ctx, x, y, w, h, r);
            else         nvgRect(ctx, x, y, w, h);
            nvgFillColor(ctx, m_bg);
            nvgFill(ctx);
        }
        if (m_hovered && m_is_menu_item) {
            float hr = r > 0.f ? r : 6.f;
            nvgBeginPath(ctx);
            nvgRoundedRect(ctx, x, y, w, h, hr);
            nvgFillColor(ctx, nvgRGBA(128, 128, 128, 38));
            nvgFill(ctx);
        }
        if (m_bg_image > 0) {
            int iw = 0, ih = 0;
            nvgImageSize(ctx, m_bg_image, &iw, &ih);
            if (iw > 0 && ih > 0) {
                float sx = w / (float)iw, sy = h / (float)ih;
                float sc = m_bg_cover ? std::max(sx, sy) : std::min(sx, sy);
                float dw = iw * sc, dh = ih * sc;
                float ix = m_bg_cover
                    ? (m_bg_pos_right ? (x + w - dw) : (x + (w - dw) * 0.5f))
                    : (x + (w - dw) * 0.5f);
                float iy = m_bg_cover
                    ? (m_bg_pos_top ? y : (y + (h - dh) * 0.5f))
                    : (y + (h - dh) * 0.5f);
                NVGpaint img = nvgImagePattern(ctx, ix, iy, dw, dh, 0.f, m_bg_image, 1.f);
                nvgBeginPath(ctx);
                if (r > 0.f) nvgRoundedRect(ctx, x, y, w, h, r);
                else         nvgRect(ctx, x, y, w, h);
                nvgFillPaint(ctx, img);
                nvgFill(ctx);
            }
        }
        if (m_border_color.a > 0.f) {
            bool uniform = (m_border_t > 0 && m_border_t == m_border_r &&
                            m_border_t == m_border_b && m_border_t == m_border_l);
            if (uniform) {
                float bw = m_border_t;
                nvgBeginPath(ctx);
                if (r > 0.f)
                    nvgRoundedRect(ctx, x + bw * 0.5f, y + bw * 0.5f,
                                   std::max(0.f, w - bw), std::max(0.f, h - bw), r);
                else
                    nvgRect(ctx, x + bw * 0.5f, y + bw * 0.5f,
                            std::max(0.f, w - bw), std::max(0.f, h - bw));
                nvgStrokeWidth(ctx, bw);
                nvgStrokeColor(ctx, m_border_color);
                nvgStroke(ctx);
            } else {
                auto stroke_side = [&](float x0, float y0, float x1, float y1, float bw) {
                    if (bw <= 0.f) return;
                    nvgBeginPath(ctx);
                    nvgMoveTo(ctx, x0, y0);
                    nvgLineTo(ctx, x1, y1);
                    nvgStrokeWidth(ctx, bw);
                    nvgStrokeColor(ctx, m_border_color);
                    nvgStroke(ctx);
                };
                stroke_side(x, y + m_border_t * 0.5f, x + w, y + m_border_t * 0.5f, m_border_t);
                stroke_side(x, y + h - m_border_b * 0.5f, x + w, y + h - m_border_b * 0.5f, m_border_b);
                stroke_side(x + m_border_l * 0.5f, y, x + m_border_l * 0.5f, y + h, m_border_l);
                stroke_side(x + w - m_border_r * 0.5f, y, x + w - m_border_r * 0.5f, y + h, m_border_r);
            }
        }
    }

    virtual void draw_culled(NVGcontext *ctx, int vis_y0, int vis_y1, bool cull) {
        if (!m_visible) return;
        draw_box_bg(ctx);
        if (m_children.empty()) return;

        nvgSave(ctx);
        if (m_clip)
            nvgIntersectScissor(ctx, (float)m_pos.x(), (float)m_pos.y(),
                                (float)m_size.x(), (float)m_size.y());
        nvgTranslate(ctx, (float)m_pos.x(), (float)m_pos.y());
        int c_y0 = vis_y0 - m_pos.y();
        int c_y1 = vis_y1 - m_pos.y();
        for (Widget *child : m_children) {
            if (!child->visible()) continue;
            if (cull) {
                int cy0 = child->position().y();
                int cy1 = cy0 + child->size().y();
                if (cy1 < c_y0 || cy0 > c_y1) continue;
            }
            if (auto *pb = dynamic_cast<PageBlock *>(child))
                pb->draw_culled(ctx, c_y0, c_y1, cull);
            else if (auto *pt = dynamic_cast<PageText *>(child))
                pt->draw_culled(ctx, c_y0, c_y1, cull);
            else
                child->draw(ctx);
        }
        nvgRestore(ctx);
    }

    void draw(NVGcontext *ctx) override {
        draw_culled(ctx, 0, 0, false);
    }

    bool mouse_enter_event(const Vector2i &p, bool enter) override {
        if (m_is_menu_item && m_hovered != enter) {
            m_hovered = enter;
            if (Screen *s = screen()) s->redraw();
        }
        if (m_dom) {
            if (PageView *pv = owner()) {
                Vector2f vp = pv->to_viewport_coords(this, p);
                pv->dispatch_pointer_event(m_dom, enter ? "mouseenter" : "mouseleave",
                                           vp.x(), vp.y(), 0, 0, 0);
            }
        }
        return Widget::mouse_enter_event(p, enter);
    }

    bool mouse_motion_event(const Vector2i &p, const Vector2i &rel, int b, int m) override {
        bool handled = Widget::mouse_motion_event(p, rel, b, m);
        if (!handled && (!m_link_url.empty() || m_is_button || m_cursor_pointer || m_is_menu_item)) {
            set_cursor(Cursor::Hand);
            if (!m_link_url.empty()) {
                if (PageView *pv = owner()) pv->notify_hover(m_link_url);
            }
            return true;
        }
        return handled;
    }

    bool focus_event(bool) override { return false; }

    bool mouse_button_event(const Vector2i &p, int button, bool down, int mods) override {
        // Ignore stray external drag-release callbacks when mouse-up happened outside this block
        if (!down && !contains(p))
            return false;

        // Dispatch to children directly without calling Widget::mouse_button_event(),
        // which would request_focus() on non-interactive PageBlocks and draw a focus square.
        for (auto it = m_children.rbegin(); it != m_children.rend(); ++it) {
            Widget *child = *it;
            if (child->visible() && child->contains(p - m_pos)) {
                if (child->mouse_button_event(p - m_pos, button, down, mods))
                    return true;
            }
        }
        if (down && button == GLFW_MOUSE_BUTTON_RIGHT) {
            if (PageView *pv = owner()) {
                ContextHit hit;
                if (!m_bg_image_src.empty() && m_bg_image_src.rfind("mask:#", 0) != 0)
                    hit.image_url = m_bg_image_src;
                hit.link_url = !m_link_url.empty() ? m_link_url : ancestor_block_link(parent());
                Vector2i logical_abs = (parent() ? parent()->absolute_position() : Vector2i(0, 0)) + p;
                hit.screen_pos = visual_screen_pos(this, logical_abs);
                pv->notify_context_menu(hit);
                return true;
            }
        }

        // Locate nearest DOM target and any enclosing button / anchor block
        DomNode *target_dom = m_dom;
        const PageBlock *btn_blk = nullptr;
        const PageBlock *link_blk = nullptr;
        for (const Widget *w = this; w && !dynamic_cast<const PageView *>(w); w = w->parent()) {
            if (auto *pb = dynamic_cast<const PageBlock *>(w)) {
                if (!target_dom && pb->m_dom) target_dom = pb->m_dom;
                if (!btn_blk && pb->m_is_button) btn_blk = pb;
                if (!link_blk && !pb->m_link_url.empty()) link_blk = pb;
            }
        }
        bool shift = (mods & GLFW_MOD_SHIFT) != 0;
        bool ctrl  = (mods & GLFW_MOD_CONTROL) != 0;
        bool meta  = (mods & GLFW_MOD_SUPER) != 0;
        bool alt   = (mods & GLFW_MOD_ALT) != 0;
        auto is_disabled_btn = [&]() {
            if (!btn_blk || !btn_blk->m_dom) return false;
            const std::string *dv = btn_blk->m_dom->find_attr("disabled");
            return dv != nullptr && *dv != "false";
        };

        if (down && button == GLFW_MOUSE_BUTTON_LEFT) {
            // HTML <label> click-to-focus: clicking a <label> (or text/padding inside it)
            // focuses its associated <input>/<textarea> control instead of blurring.
            if (PageView *pv = owner()) {
                DomNode *lbl = nullptr;
                for (DomNode *cur = target_dom; cur; cur = cur->parent) {
                    if (cur->is_element() && cur->tag == "label") { lbl = cur; break; }
                }
                if (lbl) {
                    DomNode *ctrl = nullptr;
                    std::string for_id = lbl->get_attr("for");
                    if (!for_id.empty() && pv->document())
                        ctrl = pv->document()->get_element_by_id(for_id);
                    if (!ctrl) {
                        std::function<DomNode *(DomNode *, int)> find_ctrl = [&](DomNode *n, int d) -> DomNode * {
                            if (!n || d > 8) return nullptr;
                            for (const auto &c : n->children) {
                                if (!c->is_element()) continue;
                                if (c->tag == "input" && c->get_attr("type") != "hidden") return c.get();
                                if (c->tag == "textarea") return c.get();
                                if (DomNode *r = find_ctrl(c.get(), d + 1)) return r;
                            }
                            return nullptr;
                        };
                        ctrl = find_ctrl(lbl, 0);
                    }
                    if (ctrl) {
                        std::string ct = ctrl->get_attr("type");
                        for (char &ch : ct) ch = (char)std::tolower((unsigned char)ch);
                        if (ctrl->tag == "input" && (ct == "checkbox" || ct == "radio")) {
                            ctrl->form_checked = (ct == "radio") ? true : !ctrl->current_checked();
                            ctrl->form_checked_dirty = true;
                            pv->dispatch_dom_event(ctrl, "input");
                            pv->dispatch_dom_event(ctrl, "change");
                            return true;
                        }
                        if (pv->focus_dom_node(ctrl))
                            return true;
                    }
                }
            }
            // Blur focused ContentEditableBox FIRST so it syncs pending text into JS
            // and clears `disabled` on submit buttons before we check disabled state!
            if (Screen *s = screen()) s->update_focus(nullptr);
            if (is_disabled_btn()) return true;
            if (PageView *pv = owner()) {
                if (target_dom) {
                    Vector2f vp = pv->to_viewport_coords(this, p);
                    pv->dispatch_pointer_event(target_dom, "pointerdown", vp.x(), vp.y(),
                                               0, 1, 1, shift, ctrl, meta, alt);
                    pv->dispatch_pointer_event(target_dom, "mousedown", vp.x(), vp.y(),
                                               0, 1, 1, shift, ctrl, meta, alt);
                    return true; // Leaf dispatched; JS event already bubbled to ancestors & document
                }
            }
            return btn_blk != nullptr;
        }
        if (!down && (button == GLFW_MOUSE_BUTTON_LEFT || button == GLFW_MOUSE_BUTTON_MIDDLE)) {
            if (is_disabled_btn()) return true;
            if (PageView *pv = owner()) {
                int js_btn = (button == GLFW_MOUSE_BUTTON_MIDDLE) ? 1 : 0;
                Vector2f vp = pv->to_viewport_coords(this, p);
                std::string link_url = link_blk ? link_blk->m_link_url : std::string{};
                bool is_submit_btn = (btn_blk && btn_blk->m_is_submit);
                DomNode *btn_dom = btn_blk ? btn_blk->m_dom : nullptr;
                bool had_hit = (target_dom != nullptr || !link_url.empty() || btn_blk != nullptr);
                if (target_dom) {
                    pv->dispatch_pointer_event(target_dom, "pointerup", vp.x(), vp.y(),
                                               js_btn, 0, 1, shift, ctrl, meta, alt);
                    pv->dispatch_pointer_event(target_dom, "mouseup", vp.x(), vp.y(),
                                               js_btn, 0, 1, shift, ctrl, meta, alt);
                }
                if (button == GLFW_MOUSE_BUTTON_LEFT) {
                    bool prevented = target_dom
                        ? pv->dispatch_pointer_event(target_dom, "click", vp.x(), vp.y(),
                                                     0, 0, 1, shift, ctrl, meta, alt)
                        : false;
                    if (!prevented) {
                        if (!link_url.empty()) {
                            bool new_tab = (mods & SYSTEM_COMMAND_MOD) != 0;
                            if (pv->on_link_click) pv->on_link_click(link_url, new_tab);
                        } else if (is_submit_btn && btn_dom) {
                            if (DomNode *form = btn_dom->closest_tag("form"))
                                pv->submit_form(form);
                        }
                    }
                } else if (button == GLFW_MOUSE_BUTTON_MIDDLE && !link_url.empty()) {
                    if (pv->on_link_click) pv->on_link_click(link_url, true);
                }
                return had_hit;
            }
        }
        return false;
    }
};

// ---------------------------------------------------------------------------
// PageVideoWidget: live HTML5 <video> surface backed by SafeWatch GPU YUV
// textures (nvg_image) with optional native HTML5 `controls` overlay.
// ---------------------------------------------------------------------------
class PageVideoWidget : public PageBlock {
public:
    PageVideoWidget(Widget *parent, DomNode *dom) : PageBlock(parent) {
        m_dom = dom;
        set_live(true);
    }

    int         m_poster_img = 0;
    std::string m_poster_src;
    bool        m_controls = true;
    bool        m_dragging_scrub = false;
    float       m_scrub_x = 32.f;
    float       m_scrub_w = 100.f;

    Vector2i preferred_size(NVGcontext *) const override {
        return (m_min_size.x() > 0 && m_min_size.y() > 0) ? m_min_size : m_size;
    }
    Vector2i preferred_size_for_width(NVGcontext *, int) const override {
        return (m_min_size.x() > 0 && m_min_size.y() > 0) ? m_min_size : m_size;
    }

    static std::string fmt_time(double sec) {
        if (!std::isfinite(sec) || sec < 0.0) sec = 0.0;
        int total = (int)std::floor(sec);
        int m = total / 60;
        int s = total % 60;
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%d:%02d", m, s);
        return buf;
    }

    void draw_culled(NVGcontext *ctx, int, int, bool) override {
        if (m_visible) draw(ctx);
    }

    void draw(NVGcontext *ctx) override {
        PageView *pv = owner();
        VideoInfo vi;
        if (pv && pv->video_resolver && m_dom)
            vi = pv->video_resolver(m_dom);
        if (m_poster_img <= 0 && !m_poster_src.empty() && pv && pv->image_resolver) {
            ImageInfo pi = pv->image_resolver(m_poster_src);
            if (pi.id > 0) m_poster_img = pi.id;
        }

        float x = (float)m_pos.x(), y = (float)m_pos.y();
        float w = (float)m_size.x(), h = (float)m_size.y();
        float r = std::min(m_radius, std::min(w, h) * 0.5f);

        nvgSave(ctx);
        nvgBeginPath(ctx);
        if (r > 0.5f) nvgRoundedRect(ctx, x, y, w, h, r);
        else nvgRect(ctx, x, y, w, h);
        nvgFillColor(ctx, nvgRGBA(12, 12, 16, 255));
        nvgFill(ctx);

        int tex = (vi.id > 0) ? vi.id : m_poster_img;
        if (tex > 0) {
            int iw = 0, ih = 0;
            nvgImageSize(ctx, tex, &iw, &ih);
            if (iw > 0 && ih > 0 && w > 0.f && h > 0.f) {
                float sx = w / (float)iw;
                float sy = h / (float)ih;
                float sc = std::min(sx, sy);
                float dw = (float)iw * sc;
                float dh = (float)ih * sc;
                float ix = x + (w - dw) * 0.5f;
                float iy = y + (h - dh) * 0.5f;
                NVGpaint img = nvgImagePattern(ctx, ix, iy, dw, dh, 0.f, tex, 1.f);
                nvgBeginPath(ctx);
                if (r > 0.5f) nvgRoundedRect(ctx, x, y, w, h, r);
                else nvgRect(ctx, x, y, w, h);
                nvgFillPaint(ctx, img);
                nvgFill(ctx);
            }
        }

        if (m_controls && w >= 80.f && h >= 48.f) {
            // Centered play button when paused
            if (!vi.playing) {
                float cx = x + w * 0.5f, cy = y + h * 0.5f;
                float cr = std::min(26.f, std::min(w, h) * 0.16f);
                nvgBeginPath(ctx);
                nvgCircle(ctx, cx, cy, cr);
                nvgFillColor(ctx, nvgRGBA(0, 0, 0, 160));
                nvgFill(ctx);
                nvgBeginPath(ctx);
                nvgMoveTo(ctx, cx - cr * 0.28f, cy - cr * 0.42f);
                nvgLineTo(ctx, cx + cr * 0.48f, cy);
                nvgLineTo(ctx, cx - cr * 0.28f, cy + cr * 0.42f);
                nvgClosePath(ctx);
                nvgFillColor(ctx, nvgRGBA(255, 255, 255, 240));
                nvgFill(ctx);
            }

            // Bottom control strip
            float bar_h = 34.f;
            float by = y + h - bar_h;
            nvgBeginPath(ctx);
            nvgRect(ctx, x, by, w, bar_h);
            nvgFillColor(ctx, nvgRGBA(0, 0, 0, 175));
            nvgFill(ctx);

            // Play/Pause glyph (left)
            float px = x + 16.f, py = by + bar_h * 0.5f;
            nvgFillColor(ctx, nvgRGBA(245, 245, 250, 245));
            if (vi.playing) {
                nvgBeginPath(ctx);
                nvgRect(ctx, px - 5.f, py - 6.f, 3.5f, 12.f);
                nvgRect(ctx, px + 1.5f, py - 6.f, 3.5f, 12.f);
                nvgFill(ctx);
            } else {
                nvgBeginPath(ctx);
                nvgMoveTo(ctx, px - 4.f, py - 6.f);
                nvgLineTo(ctx, px + 6.f, py);
                nvgLineTo(ctx, px - 4.f, py + 6.f);
                nvgClosePath(ctx);
                nvgFill(ctx);
            }

            // Timestamp text (e.g. "0:05 / 0:32")
            std::string time_str = fmt_time(vi.current_time);
            if (vi.duration > 0.01)
                time_str += " / " + fmt_time(vi.duration);
            nvgFontFace(ctx, "sans");
            nvgFontSize(ctx, 11.5f);
            nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
            nvgFillColor(ctx, nvgRGBA(235, 238, 245, 235));
            float time_x = x + 32.f;
            float time_w = 0.f;
            if (w >= 200.f) {
                nvgText(ctx, time_x, py, time_str.c_str(), nullptr);
                time_w = nvgTextBounds(ctx, 0, 0, time_str.c_str(), nullptr, nullptr) + 10.f;
            }

            // Mute label (right)
            nvgFontFace(ctx, "sans-bold");
            nvgFontSize(ctx, 11.f);
            nvgTextAlign(ctx, NVG_ALIGN_RIGHT | NVG_ALIGN_MIDDLE);
            nvgFillColor(ctx, vi.muted ? nvgRGBA(248, 113, 113, 245) : nvgRGBA(240, 240, 248, 235));
            nvgText(ctx, x + w - 10.f, py, vi.muted ? "MUTE" : "SND", nullptr);

            // Scrubber bar + thumb
            float scrub_x = time_x + time_w;
            float scrub_r = x + w - 50.f;
            float scrub_w = scrub_r - scrub_x;
            m_scrub_x = scrub_x - x;
            m_scrub_w = std::max(24.f, scrub_w);
            if (scrub_w >= 24.f) {
                nvgBeginPath(ctx);
                nvgRoundedRect(ctx, scrub_x, py - 2.5f, scrub_w, 5.f, 2.5f);
                nvgFillColor(ctx, nvgRGBA(255, 255, 255, 75));
                nvgFill(ctx);
                if (vi.duration > 0.01) {
                    float frac = (float)std::clamp(vi.current_time / vi.duration, 0.0, 1.0);
                    float fill_w = scrub_w * frac;
                    nvgBeginPath(ctx);
                    nvgRoundedRect(ctx, scrub_x, py - 2.5f, fill_w, 5.f, 2.5f);
                    nvgFillColor(ctx, nvgRGBA(59, 130, 246, 255));
                    nvgFill(ctx);
                    nvgBeginPath(ctx);
                    nvgCircle(ctx, scrub_x + fill_w, py, 5.5f);
                    nvgFillColor(ctx, nvgRGBA(255, 255, 255, 245));
                    nvgFill(ctx);
                }
            }
        }
        nvgRestore(ctx);
    }

    void seek_at_local_x(PageView *pv, int local_x) {
        if (!pv || !pv->on_video_control || !m_dom) return;
        VideoInfo vi = pv->video_resolver ? pv->video_resolver(m_dom) : VideoInfo{};
        if (vi.duration <= 0.01) return;
        double frac = std::clamp(((double)local_x - (double)m_scrub_x) / std::max(24.0, (double)m_scrub_w), 0.0, 1.0);
        double target = frac * std::max(0.0, vi.duration - 0.15);
        pv->on_video_control(m_dom, "seek", target);
        if (Screen *s = screen()) s->redraw();
    }

    bool mouse_button_event(const Vector2i &p, int button, bool down, int mods) override {
        if (m_controls && button == GLFW_MOUSE_BUTTON_LEFT) {
            if (!down) {
                if (m_dragging_scrub) {
                    m_dragging_scrub = false;
                    return true;
                }
                return true;
            }
            if (PageView *pv = owner()) {
                if (pv->on_video_control && m_dom) {
                    Vector2i local = p - m_pos;
                    float w = (float)m_size.x(), h = (float)m_size.y();
                    if (local.y() >= (int)(h - 34.f) && w >= 80.f) {
                        if (local.x() <= 32) {
                            pv->on_video_control(m_dom, "toggle_play", 0.0);
                            return true;
                        }
                        if (local.x() >= (int)(w - 48.f)) {
                            pv->on_video_control(m_dom, "toggle_mute", 0.0);
                            return true;
                        }
                        if (local.x() >= (int)(m_scrub_x - 6.f)) {
                            m_dragging_scrub = true;
                            seek_at_local_x(pv, local.x());
                        }
                        return true;
                    }
                    pv->on_video_control(m_dom, "toggle_play", 0.0);
                    return true;
                }
            }
        }
        return PageBlock::mouse_button_event(p, button, down, mods);
    }

    bool mouse_drag_event(const Vector2i &p, const Vector2i &rel, int button, int mods) override {
        if (m_dragging_scrub && m_controls) {
            if (PageView *pv = owner()) {
                seek_at_local_x(pv, p.x() - m_pos.x());
                return true;
            }
        }
        return PageBlock::mouse_drag_event(p, rel, button, mods);
    }
};

static std::string ancestor_block_link(const Widget *from) {
    for (const Widget *w = from; w; w = w->parent()) {
        if (dynamic_cast<const PageView *>(w)) break;
        if (auto *pb = dynamic_cast<const PageBlock *>(w))
            if (!pb->m_link_url.empty()) return pb->m_link_url;
    }
    return {};
}

static bool ancestor_block_pointer(const Widget *from) {
    for (const Widget *w = from; w; w = w->parent()) {
        if (dynamic_cast<const PageView *>(w)) break;
        if (auto *pb = dynamic_cast<const PageBlock *>(w))
            if (pb->m_is_button || pb->m_cursor_pointer || pb->m_is_menu_item || !pb->m_link_url.empty())
                return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Inline flow accumulator (builds one Document / PageText leaf)
// ---------------------------------------------------------------------------
struct InlineFlow {
    Document  doc;
    Paragraph *cur = nullptr;
    bool      cur_has_text = false;
    bool      pre = false;
    TextAlignment align = TextAlignment::Left;
    int       header_level = 0;
    bool      pending_br = false;
    std::unordered_map<std::string, DomNode *> link_nodes;

    InlineFlow() {
        doc.paragraphSpacing = 0.0f;
        doc.lineSpacing = 1.0f;
    }

    Paragraph *para() {
        if (!cur) {
            cur = doc.addParagraph();
            cur->alignment = align;
            cur->headerLevel = header_level;
            cur->softBreak = pending_br;
            cur_has_text = false;
            pending_br = false;
        }
        return cur;
    }

    void brk() { cur = nullptr; cur_has_text = false; pending_br = false; }

    void line_break(const Style &st) {
        if (!cur && !pending_br) return;
        if (!cur) para()->addText(Text("", st));
        brk();
        pending_br = true;
    }

    void emit_text(const std::string &raw, const Style &st, DomNode *link_node = nullptr) {
        std::string t;
        if (pre || st.whiteSpace == WhiteSpace::Pre || st.whiteSpace == WhiteSpace::PreWrap) {
            t = raw;
        } else {
            t.reserve(raw.size());
            bool ws = false;
            for (char c : raw) {
                if (std::isspace((unsigned char)c)) {
                    if (!ws) t += ' ';
                    ws = true;
                } else {
                    t += c;
                    ws = false;
                }
            }
            if (!cur_has_text && !t.empty() && t.front() == ' ')
                t.erase(0, 1);
        }
        if (t.empty()) return;
        if (st.allCaps)
            for (char &c : t) c = (char)std::toupper((unsigned char)c);
        // Allow wrapping before '[' in adjacent citation chains like "snow.[1][2][page needed]"
        if (cur && !cur->runs.empty() && !t.empty() && t[0] == '[') {
            const std::string &prev = cur->runs.back().content;
            if (!prev.empty() && !std::isspace((unsigned char)prev.back())) {
                Text sp(" ", st);
                sp.style.fontSize = std::min(st.fontSize * 0.25f, 3.f);
                cur->addText(sp);
            }
        }
        Text run(t, st);
        if (!st.linkUrl.empty()) {
            run.linkUrl = st.linkUrl;
            if (link_node) link_nodes[st.linkUrl] = link_node;
        }
        para()->addText(run);
        cur_has_text = true;
    }

    void emit_inline_image(int img_id, float w, float h, const std::string &src,
                           const std::string &link_url, DomNode *link_node) {
        Text run;
        run.isImageRun = true;
        run.image = img_id;
        run.image_w = w;
        run.image_h = h;
        run.image_src = src;
        if (!link_url.empty()) {
            run.linkUrl = link_url;
            if (link_node) link_nodes[link_url] = link_node;
        }
        para()->addText(run);
        cur_has_text = true;
    }

    bool has_content() const {
        for (const auto &p : doc.paragraphs) {
            if (p->isRule || p->isImage) return true;
            for (const auto &r : p->runs) {
                if (r.isImageRun) return true;
                for (char c : r.content)
                    if (!std::isspace((unsigned char)c)) return true;
            }
        }
        return false;
    }
};

// ---------------------------------------------------------------------------
// Builder context
// ---------------------------------------------------------------------------
struct BuildCtx {
    PageView          *view = nullptr;
    DomDocument       *doc = nullptr;
    const Stylesheet  *sheet = nullptr;
    float              viewport_w = 1000.0f;
    float              fixed_offset_x = 0.0f;
    bool               dark = false;
    bool               in_overlay = false;
    bool               in_fixed_modal = false;
    std::string        base_url;
    NVGcolor           code_bg;
    NVGcolor           hr_color;
    int                widget_count = 0;
    int               *style_calls = nullptr;
    int               *style_cache_hits = nullptr;
    double            *style_ms = nullptr;
    double            *svg_ms = nullptr;
    mutable bool       id_index_built = false;
    mutable std::unordered_map<std::string, const DomNode *> id_index;
    static constexpr int kMaxWidgets = 12000;
};

static FlexDirection to_nvg_dir(FlexDir d) {
    switch (d) {
        case FlexDir::Column: return FlexDirection::Column;
        case FlexDir::RowReverse: return FlexDirection::RowReverse;
        case FlexDir::ColumnReverse: return FlexDirection::ColumnReverse;
        default: return FlexDirection::Row;
    }
}

static JustifyContent to_nvg_justify(FlexJustify j) {
    switch (j) {
        case FlexJustify::Center: return JustifyContent::Center;
        case FlexJustify::FlexEnd: return JustifyContent::FlexEnd;
        case FlexJustify::SpaceBetween: return JustifyContent::SpaceBetween;
        case FlexJustify::SpaceAround: return JustifyContent::SpaceAround;
        default: return JustifyContent::FlexStart;
    }
}

static AlignItems to_nvg_align(FlexAlign a) {
    switch (a) {
        case FlexAlign::FlexStart: return AlignItems::FlexStart;
        case FlexAlign::Center: return AlignItems::Center;
        case FlexAlign::FlexEnd: return AlignItems::FlexEnd;
        default: return AlignItems::Stretch;
    }
}

static PageBlock *make_block(Widget *parent, DomNode *dom,
                             FlexDirection dir = FlexDirection::Column,
                             JustifyContent justify = JustifyContent::FlexStart,
                             AlignItems align = AlignItems::Stretch,
                             int gap = 0) {
    auto *b = new PageBlock(parent, dom);
    b->set_layout(new FlexLayout(dir, justify, align, 0, gap));
    return b;
}

static void add_vspacer(Widget *parent, int px) {
    if (px <= 0) return;
    int h = std::min(px, 200);
    auto *sp = new Widget(parent);
    sp->set_min_height(h);
    sp->set_max_height(h);
    sp->set_height(h);
    sp->set_live(true);
}

static void add_hspacer(Widget *parent, int px) {
    if (px <= 0) return;
    int w = std::min(px, 200);
    auto *sp = new Widget(parent);
    sp->set_min_width(w);
    sp->set_max_width(w);
    sp->set_width(w);
    sp->set_live(true);
}

static bool is_visually_hidden(const ComputedStyle &cs, const DomNode *node = nullptr) {
    if (cs.display == Display::None) return true;
    if (cs.text.opacity <= 0.01f) return true;
    if (cs.clip_sr_only) return true;
    if (cs.offscreen_hidden && (cs.position == Position::Fixed || cs.position == Position::Absolute))
        return true;
    // Fixed under-layer panels (z-index: 0 or negative, e.g. collapsed mobile reveal sidebars behind main view)
    if (cs.position == Position::Fixed && cs.has_z_index && cs.z_index <= 0) {
        if (!(node && node->tag == "aside" && node->has_class("is-expanded")))
            return true;
    }
    if (cs.overflow_hidden &&
        ((cs.width_zero && cs.height_zero) ||
         (cs.width_px > 0.f && cs.width_px <= 1.5f &&
          cs.height_px > 0.f && cs.height_px <= 1.5f)))
        return true;
    if (cs.visibility_hidden &&
        (cs.position == Position::Absolute || cs.position == Position::Fixed || cs.height_zero))
        return true;
    return false;
}

static std::string color_to_hex(NVGcolor c) {
    auto b = [](float v) { return (unsigned)std::clamp(std::lround(v * 255.f), 0L, 255L); };
    char buf[16];
    std::snprintf(buf, sizeof(buf), "#%02x%02x%02x", b(c.r), b(c.g), b(c.b));
    return buf;
}

static void index_dom_ids_rec(const DomNode *n, std::unordered_map<std::string, const DomNode *> &out) {
    if (!n) return;
    if (n->is_element()) {
        if (const std::string *id = n->find_attr("id")) {
            if (!id->empty())
                out.emplace(*id, n);
        }
    }
    for (const auto &c : n->children)
        index_dom_ids_rec(c.get(), out);
}

static const DomNode *find_svg_ref_target(const BuildCtx &B, const std::string &id) {
    if (id.empty() || !B.doc) return nullptr;
    if (!B.id_index_built) {
        B.id_index_built = true;
        index_dom_ids_rec(B.doc->root().get(), B.id_index);
    }
    auto it = B.id_index.find(id);
    return it != B.id_index.end() ? it->second : nullptr;
}

static const char *svg_xml_tag_name(const std::string &tag) {
    if (tag == "lineargradient") return "linearGradient";
    if (tag == "radialgradient") return "radialGradient";
    if (tag == "clippath")       return "clipPath";
    if (tag == "textpath")       return "textPath";
    if (tag == "foreignobject")  return "foreignObject";
    return tag.c_str();
}

static const char *svg_xml_attr_name(const std::string &k) {
    if (k == "viewbox")             return "viewBox";
    if (k == "preserveaspectratio") return "preserveAspectRatio";
    if (k == "gradientunits")       return "gradientUnits";
    if (k == "gradienttransform")   return "gradientTransform";
    if (k == "spreadmethod")        return "spreadMethod";
    if (k == "patternunits")        return "patternUnits";
    if (k == "clippathunits")       return "clipPathUnits";
    if (k == "maskunits")           return "maskUnits";
    if (k == "stddeviation")        return "stdDeviation";
    return k.c_str();
}

static void append_xml_attr(std::string &out, const char *name, const std::string &val) {
    out += ' ';
    out += name;
    out += "=\"";
    for (char ch : val) {
        if (ch == '"') out += "&quot;";
        else if (ch == '&') out += "&amp;";
        else if (ch == '<') out += "&lt;";
        else out += ch;
    }
    out += '"';
}

static void serialize_svg_rec(const DomNode *n, const ComputedStyle &el_cs,
                              const BuildCtx &B, bool is_root_svg, std::string &out,
                              int use_depth = 0) {
    if (!n) return;
    if (n->is_text()) {
        out += n->text;
        return;
    }
    if (!n->is_element()) return;
    std::string cur_hex = color_to_hex(el_cs.text.fgColor);
    std::string svg_fill_hex;
    if (el_cs.has_svg_fill)
        svg_fill_hex = (el_cs.svg_fill.a <= 0.01f) ? "none" : color_to_hex(el_cs.svg_fill);

    // Inline <use href="#id"> / <use xlink:href="#id"> by expanding the referenced
    // <symbol> or SVG element from the document DOM (works across hidden sprite sheets).
    if (n->tag == "use" && use_depth < 8) {
        const std::string *href_ptr = n->find_attr("href");
        if (!href_ptr || href_ptr->empty())
            href_ptr = n->find_attr("xlink:href");
        if (href_ptr) {
            std::string href = *href_ptr;
            size_t a = 0;
            while (a < href.size() && std::isspace((unsigned char)href[a])) ++a;
            size_t b = href.size();
            while (b > a && std::isspace((unsigned char)href[b - 1])) --b;
            href = href.substr(a, b - a);
            if (href.size() > 1 && href[0] == '#') {
                const DomNode *target = find_svg_ref_target(B, href.substr(1));
                if (target && target != n) {
                    ComputedStyle child_cs = el_cs;
                    child_cs.svg_fill_own = false;
                    auto resolve_attr_val = [&](const std::string &k, const std::string &raw) {
                        std::string low = raw;
                        for (char &ch : low) ch = (char)std::tolower((unsigned char)ch);
                        if (low == "currentcolor") return cur_hex;
                        if (k == "fill" && low == "current")
                            return (!svg_fill_hex.empty() && svg_fill_hex != "none") ? svg_fill_hex : cur_hex;
                        return raw;
                    };
                    if (target->tag == "symbol") {
                        out += "<svg";
                        bool has_w = false, has_h = false;
                        std::unordered_set<std::string> emitted;
                        for (const auto &kv : n->attrs) {
                            const std::string &k = kv.first;
                            if (k == "href" || k == "xlink:href" || k == "id" ||
                                k == "class" || k == "style" ||
                                k.rfind("data-", 0) == 0 || k.rfind("aria-", 0) == 0)
                                continue;
                            if (k == "width") has_w = true;
                            if (k == "height") has_h = true;
                            emitted.insert(k);
                            append_xml_attr(out, svg_xml_attr_name(k), resolve_attr_val(k, kv.second));
                        }
                        for (const auto &kv : target->attrs) {
                            const std::string &k = kv.first;
                            if (k == "id" || k == "class" || k == "style" ||
                                k.rfind("data-", 0) == 0 || k.rfind("aria-", 0) == 0)
                                continue;
                            if (emitted.count(k)) continue;
                            if (k == "width") has_w = true;
                            if (k == "height") has_h = true;
                            append_xml_attr(out, svg_xml_attr_name(k), resolve_attr_val(k, kv.second));
                        }
                        if (!has_w) out += " width=\"100%\"";
                        if (!has_h) out += " height=\"100%\"";
                        out += '>';
                        for (const auto &c : target->children) {
                            if (c->is_element() && B.sheet &&
                                (c->has_attr("style") || c->has_attr("hidden"))) {
                                ComputedStyle ccs = compute_style(c.get(), el_cs, *B.sheet, B.viewport_w, B.dark, B.base_url);
                                if (ccs.display == Display::None) continue;
                                serialize_svg_rec(c.get(), ccs, B, false, out, use_depth + 1);
                            } else {
                                serialize_svg_rec(c.get(), child_cs, B, false, out, use_depth + 1);
                            }
                        }
                        out += "</svg>";
                        return;
                    } else {
                        out += "<g";
                        std::string tx = n->get_attr("x"), ty = n->get_attr("y");
                        std::string xf = n->get_attr("transform");
                        if (!tx.empty() || !ty.empty()) {
                            std::string tr = "translate(" + (tx.empty() ? "0" : tx) + "," +
                                             (ty.empty() ? "0" : ty) + ")";
                            xf = xf.empty() ? tr : (tr + " " + xf);
                        }
                        if (!xf.empty())
                            append_xml_attr(out, "transform", xf);
                        for (const auto &kv : n->attrs) {
                            const std::string &k = kv.first;
                            if (k == "href" || k == "xlink:href" || k == "id" ||
                                k == "x" || k == "y" || k == "width" || k == "height" ||
                                k == "transform" || k == "class" || k == "style" ||
                                k.rfind("data-", 0) == 0 || k.rfind("aria-", 0) == 0)
                                continue;
                            append_xml_attr(out, svg_xml_attr_name(k), resolve_attr_val(k, kv.second));
                        }
                        out += '>';
                        serialize_svg_rec(target, child_cs, B, false, out, use_depth + 1);
                        out += "</g>";
                        return;
                    }
                }
            }
        }
    }

    // Do not apply CSS fill override onto <defs>/<clipPath>/<mask> metadata subtrees
    bool is_meta = (n->tag == "defs" || n->tag == "clippath" || n->tag == "mask" ||
                    n->tag == "lineargradient" || n->tag == "radialgradient" || n->tag == "stop");
    bool override_fill = !is_meta && !svg_fill_hex.empty() &&
                         (is_root_svg || n->tag == "path" || n->tag == "rect" ||
                          n->tag == "circle" || n->tag == "ellipse" || n->tag == "polygon" ||
                          n->tag == "polyline" || n->tag == "g");

    const char *xml_tag = svg_xml_tag_name(n->tag);
    out += '<';
    out += xml_tag;
    bool has_xmlns = false;
    bool has_fill = false;
    for (const auto &kv : n->attrs) {
        if (kv.first == "class" || kv.first == "style" || kv.first.rfind("data-", 0) == 0 ||
            kv.first.rfind("aria-", 0) == 0)
            continue;
        if (kv.first == "xmlns") has_xmlns = true;
        if (kv.first == "fill") {
            // CSS `fill` on root <svg> or directly on this child overrides presentation attribute
            if ((is_root_svg || el_cs.svg_fill_own) && !svg_fill_hex.empty())
                continue;
            has_fill = true;
        }
        std::string val = kv.second;
        // Replace currentColor / non-standard `current` with resolved CSS fill or color
        std::string low = val;
        for (char &ch : low) ch = (char)std::tolower((unsigned char)ch);
        if (low == "currentcolor")
            val = cur_hex;
        else if (kv.first == "fill" && low == "current")
            val = (!svg_fill_hex.empty() && svg_fill_hex != "none") ? svg_fill_hex : cur_hex;
        append_xml_attr(out, svg_xml_attr_name(kv.first), val);
    }
    if (is_root_svg && !has_xmlns)
        out += " xmlns=\"http://www.w3.org/2000/svg\"";
    if (override_fill && (is_root_svg || el_cs.svg_fill_own || !has_fill)) {
        out += " fill=\"" + svg_fill_hex + "\"";
    } else if (is_root_svg && !has_fill) {
        out += " fill=\"" + cur_hex + "\"";
    }
    if (n->children.empty()) {
        out += "/>";
        return;
    }
    out += '>';
    bool need_child_style = !is_meta && B.sheet != nullptr;
    for (const auto &c : n->children) {
        if (need_child_style && c->is_element() &&
            (B.sheet->has_fill_rules || c->has_attr("class") || c->has_attr("style") || c->has_attr("hidden"))) {
            ComputedStyle ccs = compute_style(c.get(), el_cs, *B.sheet, B.viewport_w, B.dark, B.base_url);
            if (ccs.display == Display::None) continue;
            serialize_svg_rec(c.get(), ccs, B, false, out, use_depth);
        } else {
            ComputedStyle child_cs = el_cs;
            child_cs.svg_fill_own = false;
            serialize_svg_rec(c.get(), child_cs, B, false, out, use_depth);
        }
    }
    out += "</";
    out += xml_tag;
    out += '>';
}

std::string serialize_inline_svg(const DomDocument &doc, const DomNode *svg_node,
                                 const ComputedStyle &cs, const Stylesheet *sheet,
                                 float viewport_w, bool dark) {
    if (!svg_node) return {};
    BuildCtx B;
    B.doc = const_cast<DomDocument *>(&doc);
    B.sheet = sheet;
    B.viewport_w = viewport_w;
    B.dark = dark;
    B.base_url = doc.url;
    if (sheet) sheet->build_index();
    std::string out;
    serialize_svg_rec(svg_node, cs, B, true, out);
    return out;
}

static bool has_descendant_tag(const DomNode *n, const char *tag, int depth = 0) {
    if (!n || depth > 6) return false;
    for (const auto &c : n->children) {
        if (c->is_element()) {
            if (c->tag == tag) return true;
            if (has_descendant_tag(c.get(), tag, depth + 1)) return true;
        }
    }
    return false;
}

static std::string make_mask_key(NVGcolor c, const std::string &url) {
    auto b = [](float v) { return (unsigned)std::clamp(std::lround(v * 255.f), 0L, 255L); };
    char prefix[32];
    std::snprintf(prefix, sizeof(prefix), "mask:#%02x%02x%02x%02x|",
                  b(c.r), b(c.g), b(c.b), b(c.a));
    return std::string(prefix) + url;
}

static bool is_form_control_tag(const std::string &t) {
    return t == "input" || t == "button" || t == "textarea" || t == "select";
}

static bool is_inline_tag(const std::string &t) {
    return t == "span" || t == "a" || t == "b" || t == "strong" || t == "i" ||
           t == "em" || t == "u" || t == "s" || t == "strike" || t == "del" ||
           t == "ins" || t == "code" || t == "kbd" || t == "samp" || t == "tt" ||
           t == "small" || t == "big" || t == "sub" || t == "sup" || t == "mark" ||
           t == "abbr" || t == "cite" || t == "q" || t == "time" || t == "font" ||
           t == "label" || t == "br" || t == "wbr" || t == "img";
}

static bool contains_block_or_form(const DomNode *n, int depth = 0) {
    if (!n || depth > 8) return false;
    for (const auto &c : n->children) {
        if (!c->is_element()) continue;
        if (is_form_control_tag(c->tag) || !is_inline_tag(c->tag))
            return true;
        if (contains_block_or_form(c.get(), depth + 1))
            return true;
    }
    return false;
}

static void apply_block_decoration(PageBlock *blk, const ComputedStyle &cs, BuildCtx &B) {
    if (!cs.mask_image_url.empty()) {
        // CSS mask-image uses background-color as the icon tint, not a solid box fill
        blk->m_bg = nvgRGBA(0, 0, 0, 0);
        NVGcolor tint = cs.background_color.a > 0.f ? cs.background_color : cs.text.fgColor;
        std::string key = make_mask_key(tint, cs.mask_image_url);
        blk->m_bg_image_src = key;
        if (B.view->image_resolver) {
            ImageInfo info = B.view->image_resolver(key);
            if (info.id > 0) blk->m_bg_image = info.id;
        }
    } else {
        blk->m_bg = cs.background_color;
    }
    blk->m_radius = cs.border_radius;
    blk->m_border_t = cs.border_t;
    blk->m_border_r = cs.border_r;
    blk->m_border_b = cs.border_b;
    blk->m_border_l = cs.border_l;
    blk->m_border_color = cs.border_color;
    blk->m_clip = cs.overflow_hidden;
    blk->m_cursor_pointer = cs.cursor_pointer;
    blk->m_has_shadow = cs.has_box_shadow;
    blk->m_shadow_x = cs.shadow_x;
    blk->m_shadow_y = cs.shadow_y;
    blk->m_shadow_blur = cs.shadow_blur;
    blk->m_shadow_color = cs.shadow_color;
    if (blk->m_dom) {
        std::string role = blk->m_dom->get_attr("role");
        std::string slot = blk->m_dom->get_attr("data-slot");
        if (role == "menuitem" || role == "option" || slot == "dropdown-menu-item") {
            blk->m_is_menu_item = true;
            blk->m_cursor_pointer = true;
        }
        if (role == "menu" || role == "dialog" || role == "alertdialog" ||
            slot == "dropdown-menu-content" || slot == "popover-content" || slot == "dialog-content") {
            blk->m_elevated = true;
            if (blk->m_bg.a <= 0.01f)
                blk->m_bg = B.dark ? nvgRGBA(30, 32, 38, 252) : nvgRGBA(255, 255, 255, 252);
            if (blk->m_border_t <= 0.f && blk->m_border_l <= 0.f && blk->m_border_r <= 0.f && blk->m_border_b <= 0.f) {
                blk->m_border_t = blk->m_border_r = blk->m_border_b = blk->m_border_l = 1.f;
                blk->m_border_color = B.hr_color;
            }
            if (blk->m_radius <= 0.f) blk->m_radius = 8.f;
        }
    }
    if (cs.mask_image_url.empty() && !cs.background_image_url.empty() && B.view->image_resolver) {
        blk->m_bg_image_src = cs.background_image_url;
        blk->m_bg_cover = cs.bg_cover;
        blk->m_bg_pos_top = cs.bg_pos_top;
        blk->m_bg_pos_right = cs.bg_pos_right;
        ImageInfo info = B.view->image_resolver(cs.background_image_url);
        if (info.id > 0) blk->m_bg_image = info.id;
    }
    if (auto *fl = dynamic_cast<FlexLayout *>(blk->layout())) {
        int pl = (int)std::lround(cs.pad_l + cs.border_l);
        int pt = (int)std::lround(cs.pad_t + cs.border_t);
        int pr = (int)std::lround(cs.pad_r + cs.border_r);
        int pb = (int)std::lround(cs.pad_b + cs.border_b);
        if (pl || pt || pr || pb)
            fl->set_padding(std::min(pl, 240), std::min(pt, 240),
                            std::min(pr, 240), std::min(pb, 240));
    }
    if (cs.width_px > 0.f && cs.width_pct <= 0.f) {
        int w = std::clamp((int)std::lround(cs.width_px), 1, 2400);
        blk->set_min_size(Vector2i(w, blk->min_size().y()));
        blk->set_max_size(Vector2i(w, blk->max_size().y()));
    }
    if (cs.min_width_px > 0.f)
        blk->set_min_size(Vector2i(std::clamp((int)std::lround(cs.min_width_px), 1, 2400),
                                   blk->min_size().y()));
    if (cs.max_width_px > 0.f)
        blk->set_max_size(Vector2i(std::clamp((int)std::lround(cs.max_width_px), 1, 2400),
                                   blk->max_size().y()));
    if (cs.height_px > 0.f) {
        int ch = std::clamp((int)std::lround(cs.height_px), 1, 4000);
        blk->set_min_size(Vector2i(blk->min_size().x(), ch));
        if (ch <= 4 && blk->m_dom && blk->m_dom->children.empty())
            blk->set_max_size(Vector2i(blk->max_size().x(), ch));
    }
    if (cs.min_height_px > 0.f)
        blk->set_min_size(Vector2i(blk->min_size().x(),
                                   std::max(blk->min_size().y(),
                                            std::clamp((int)std::lround(cs.min_height_px), 1, 4000))));
    if (cs.max_height_px > 0.f)
        blk->set_max_size(Vector2i(blk->max_size().x(),
                                   std::clamp((int)std::lround(cs.max_height_px), 1, 4000)));
}

static void build_node(Widget *container, DomNode *node, const ComputedStyle &parent_cs,
                       BuildCtx &B, InlineFlow &flow, DomNode *active_link,
                       int list_depth, int ol_index, int depth,
                       const ComputedStyle *precomputed_cs = nullptr);

static void build_children_flow(Widget *container, const std::vector<DomNode::Ptr> &kids,
                                const ComputedStyle &parent_cs, BuildCtx &B,
                                InlineFlow &flow, DomNode *active_link,
                                int list_depth, bool is_ol, int depth);

static void flush_flow(Widget *container, InlineFlow &flow, BuildCtx &B) {
    if (!flow.has_content()) {
        flow.doc = Document{};
        flow.doc.paragraphSpacing = 0.0f;
        flow.doc.lineSpacing = 1.0f;
        flow.cur = nullptr;
        flow.cur_has_text = false;
        flow.pending_br = false;
        flow.link_nodes.clear();
        return;
    }
    auto *pt = new PageText(container, std::move(flow.doc));
    pt->m_link_nodes = std::move(flow.link_nodes);
    ++B.widget_count;
    flow.doc = Document{};
    flow.doc.paragraphSpacing = 0.0f;
    flow.doc.lineSpacing = 1.0f;
    flow.cur = nullptr;
    flow.cur_has_text = false;
    flow.pending_br = false;
    flow.link_nodes.clear();
}

static float estimate_form_control_width(const DomNode *el, const ComputedStyle &cs) {
    if (!el) return 0.f;
    const std::string &tag = el->tag;
    if (tag == "input") {
        std::string type = el->get_attr("type");
        for (char &c : type) c = (char)std::tolower((unsigned char)c);
        if (type.empty()) type = "text";
        if (type == "hidden") return 0.f;
        if (cs.width_px > 12.f) return cs.width_px;
        if (type == "checkbox" || type == "radio") return 24.f;
        if (type == "submit" || type == "button" || type == "reset") {
            std::string cap = el->current_value();
            if (cap.empty()) cap = (type == "reset") ? "Reset" : "Submit";
            return std::clamp((float)cap.size() * 9.0f + 28.0f, 64.0f, 280.0f);
        }
        if (el->has_attr("size")) {
            int sz = std::atoi(el->get_attr("size").c_str());
            if (sz > 0)
                return std::clamp((float)sz * 8.8f + 18.0f, 56.0f, 480.0f);
        }
        return 200.f;
    }
    if (tag == "textarea")
        return cs.width_px > 40.f ? cs.width_px : 340.f;
    if (tag == "select")
        return cs.width_px > 40.f ? cs.width_px : 160.f;
    if (tag == "button") {
        if (cs.width_px > 12.f) return cs.width_px;
        std::string cap = el->text_content();
        size_t a = 0; while (a < cap.size() && std::isspace((unsigned char)cap[a])) ++a;
        size_t b = cap.size(); while (b > a && std::isspace((unsigned char)cap[b - 1])) --b;
        size_t len = (b > a) ? (b - a) : 6;
        return std::clamp((float)len * 9.0f + 28.0f, 56.0f, 280.0f);
    }
    return 0.f;
}

static void align_inline_control(Widget *container, Widget *ctrl, const ComputedStyle &cs) {
    if (!container || !ctrl || cs.width_pct >= 99.f || cs.flex_grow > 0.f) return;
    if (auto *fl = dynamic_cast<FlexLayout *>(container->layout())) {
        if (fl->direction() == FlexDirection::Column ||
            fl->direction() == FlexDirection::ColumnReverse) {
            FlexLayout::FlexItem fi;
            fi.align_self = AlignItems::FlexStart;
            fl->set_flex_item(ctrl, fi);
        }
    }
}

static void build_form_control(Widget *container, DomNode *el,
                               const ComputedStyle &cs, BuildCtx &B) {
    const std::string &tag = el->tag;
    PageView *pv = B.view;

    if (tag == "input") {
        std::string type = el->get_attr("type");
        for (char &c : type) c = (char)std::tolower((unsigned char)c);
        if (type.empty()) type = "text";

        if (type == "hidden") return;

        if (type == "submit" || type == "button" || type == "reset") {
            std::string cap = el->current_value();
            if (cap.empty()) cap = (type == "reset") ? "Reset" : "Submit";
            auto *btn = new Button(container, cap);
            btn->set_font_size(15);
            btn->set_live(true);
            align_inline_control(container, btn, cs);
            btn->set_callback([pv, el, type]() {
                bool prevented = pv->dispatch_dom_event(el, "click");
                if (!prevented && type == "submit") {
                    if (DomNode *form = el->closest_tag("form"))
                        pv->submit_form(form);
                }
            });
            ++B.widget_count;
            return;
        }

        if (type == "checkbox" || type == "radio") {
            auto *cb = new CheckBox(container, "");
            cb->set_checked(el->current_checked());
            cb->set_live(true);
            align_inline_control(container, cb, cs);
            cb->set_callback([pv, el](bool checked) {
                el->form_checked = checked;
                el->form_checked_dirty = true;
                pv->dispatch_dom_event(el, "change");
                pv->dispatch_dom_event(el, "input");
            });
            ++B.widget_count;
            return;
        }

        // Text / search / email / url / password / number
        std::string ph = el->get_attr("placeholder");
        auto is_blank_str = [](const std::string &s) {
            for (char c : s) if (!std::isspace((unsigned char)c)) return false;
            return true;
        };
        bool used_floating_label = false;
        if (is_blank_str(ph) && el->parent) {
            for (const auto &sib : el->parent->children) {
                if (sib.get() == el || !sib->is_element()) continue;
                ComputedStyle scs = compute_style(sib.get(), cs, *B.sheet, B.viewport_w, B.dark, B.base_url);
                if (scs.position == Position::Absolute && scs.pointer_events_none && !scs.visibility_hidden) {
                    std::string txt = sib->text_content();
                    size_t a = 0; while (a < txt.size() && std::isspace((unsigned char)txt[a])) ++a;
                    size_t b = txt.size(); while (b > a && std::isspace((unsigned char)txt[b - 1])) --b;
                    if (b > a) {
                        ph = txt.substr(a, b - a);
                        used_floating_label = true;
                        break;
                    }
                }
            }
        }
        auto *tb = new StyledInputBox(container, el->current_value(), ph);
        tb->m_dom = el;
        tb->set_editable(true);
        if (type == "password")
            tb->set_password_mode(true);
        tb->set_alignment(TextBox::Alignment::Left);
        tb->set_font_size(cs.text.fontSize > 10.f ? std::clamp((int)std::lround(cs.text.fontSize * 0.9f), 13, 20) : 15);
        bool in_bordered_wrapper = false;
        {
            const Widget *anc = container;
            for (int up = 0; up < 3 && anc; ++up, anc = anc->parent()) {
                if (auto *pb = dynamic_cast<const PageBlock *>(anc)) {
                    if ((pb->m_border_t > 0.f || pb->m_border_b > 0.f) && pb->m_border_color.a > 0.01f) {
                        in_bordered_wrapper = true;
                        break;
                    }
                }
            }
        }
        if (cs.border_t > 0.f && cs.border_color.a > 0.01f) {
            tb->m_has_border = true;
            tb->m_border_w = cs.border_t;
            tb->m_border_r = cs.border_radius;
            tb->m_border_col = cs.border_color;
        } else if (in_bordered_wrapper && cs.border_t <= 0.f && cs.border_b <= 0.f &&
                   cs.background_color.a <= 0.01f) {
            if (Screen *scr = container->screen()) {
                if (Theme *nt = B.view->get_ce_theme(scr->nvg_context(), cs.text.fgColor))
                    tb->set_theme(nt);
            }
        } else if (!in_bordered_wrapper && cs.background_color.a <= 0.01f) {
            tb->m_has_border = true;
            tb->m_border_w = 1.0f;
            tb->m_border_r = 4.0f;
            tb->m_border_col = B.dark ? nvgRGBA(100, 116, 139, 180) : nvgRGBA(148, 163, 184, 220);
        }
        bool stretched_in_col = false;
        if (auto *fl = dynamic_cast<FlexLayout *>(container->layout())) {
            stretched_in_col = (fl->direction() == FlexDirection::Column ||
                                fl->direction() == FlexDirection::ColumnReverse) &&
                               fl->align_items() == AlignItems::Stretch;
        }
        bool should_stretch = (cs.width_pct >= 99.f || cs.flex_grow > 0.f ||
                               (in_bordered_wrapper && cs.width_px <= 0.f && !el->has_attr("size")));
        int nat_w = (int)std::lround(estimate_form_control_width(el, cs));
        if (B.viewport_w > 60.f)
            nat_w = std::min(nat_w, std::max(60, (int)std::floor(B.viewport_w - 4.f)));
        int w = cs.width_px > 20.f ? (int)std::lround(cs.width_px)
                                   : ((stretched_in_col && should_stretch) ? 60 : nat_w);
        int h = cs.height_px >= 20.f ? std::clamp((int)std::lround(cs.height_px), 24, 80) : 30;
        if (used_floating_label && h < 38) h = 38;
        tb->set_min_size(Vector2i(w, h));
        if (!should_stretch && stretched_in_col) {
            align_inline_control(container, tb, cs);
            tb->set_max_size(Vector2i(w, (cs.height_px >= 20.f && !used_floating_label) ? h : tb->max_size().y()));
        } else if (cs.height_px >= 20.f && !used_floating_label) {
            tb->set_max_size(Vector2i(tb->max_size().x(), h));
        }
        tb->set_live(true);
        if (auto *fl = dynamic_cast<FlexLayout *>(container->layout())) {
            if (fl->direction() == FlexDirection::Row && cs.flex_grow > 0.f)
                fl->set_flex_item(tb, FlexLayout::FlexItem(cs.flex_grow));
            else if (fl->direction() == FlexDirection::Row && (type == "search" || cs.width_pct >= 99.f))
                fl->set_flex_item(tb, FlexLayout::FlexItem(1.0f));
        }
        tb->on_focus = [pv, el](bool focused) {
            if (!pv->is_rebuilding() && pv->on_focus_change)
                pv->on_focus_change(el, focused);
        };
        tb->on_live_text = [pv, el](const std::string &val) {
            el->form_value = val;
            el->form_value_dirty = true;
            pv->dispatch_dom_event(el, "input");
        };
        tb->on_enter = [pv, el](const std::string &val) {
            el->form_value = val;
            el->form_value_dirty = true;
            pv->dispatch_dom_event(el, "input");
            pv->dispatch_dom_event(el, "change");
            if (!pv->dispatch_key_event(el, "keydown", "Enter", false, false, false, false)) {
                if (DomNode *form = el->closest_tag("form"))
                    pv->submit_form(form);
            }
        };
        tb->set_callback([pv, el](const std::string &val) {
            el->form_value = val;
            el->form_value_dirty = true;
            pv->dispatch_dom_event(el, "input");
            pv->dispatch_dom_event(el, "change");
            return true;
        });
        ++B.widget_count;
        return;
    }

    if (tag == "button") {
        std::string type = el->get_attr("type");
        for (char &c : type) c = (char)std::tolower((unsigned char)c);
        bool is_submit = type.empty() || type == "submit";

        bool has_svg = has_descendant_tag(el, "svg");
        bool styled_btn = has_svg || cs.has_author_pad || cs.background_color.a > 0.f ||
                          cs.width_px > 0.f || cs.border_radius > 0.f ||
                          cs.display == Display::Flex || cs.display == Display::InlineFlex;
        if (styled_btn) {
            FlexDirection dir = (cs.display == Display::Flex || cs.display == Display::InlineFlex)
                                    ? to_nvg_dir(cs.flex_direction) : FlexDirection::Row;
            JustifyContent jc = (cs.display == Display::Flex || cs.display == Display::InlineFlex)
                                    ? to_nvg_justify(cs.justify_content) : JustifyContent::Center;
            AlignItems ai     = (cs.display == Display::Flex || cs.display == Display::InlineFlex)
                                    ? to_nvg_align(cs.align_items) : AlignItems::Center;
            int gap = (int)std::lround(cs.gap);
            PageBlock *blk = make_block(container, el, dir, jc, ai, gap);
            blk->m_is_button = true;
            blk->m_is_submit = is_submit;
            apply_block_decoration(blk, cs, B);
            if (cs.width_pct < 99.f && cs.flex_grow <= 0.f)
                align_inline_control(container, blk, cs);
            ++B.widget_count;

            InlineFlow bflow;
            bflow.align = TextAlignment::Center;
            for (auto &c : el->children)
                build_node(blk, c.get(), cs, B, bflow, nullptr, 0, 0, 0);
            flush_flow(blk, bflow, B);
            return;
        }

        std::string cap = el->text_content();
        size_t a = 0; while (a < cap.size() && std::isspace((unsigned char)cap[a])) ++a;
        size_t b = cap.size(); while (b > a && std::isspace((unsigned char)cap[b - 1])) --b;
        cap = cap.substr(a, b - a);
        if (cap.empty()) cap = "Button";

        auto *btn = new Button(container, cap);
        btn->set_font_size(15);
        btn->set_live(true);
        align_inline_control(container, btn, cs);
        if (cs.background_color.a > 0.f)
            btn->set_background_color(Color(cs.background_color.r, cs.background_color.g,
                                            cs.background_color.b, cs.background_color.a));
        btn->set_callback([pv, el, is_submit]() {
            bool prevented = pv->dispatch_dom_event(el, "click");
            if (!prevented && is_submit) {
                if (DomNode *form = el->closest_tag("form"))
                    pv->submit_form(form);
            }
        });
        ++B.widget_count;
        return;
    }

    if (tag == "textarea") {
        auto *tb = new StyledInputBox(container, el->current_value(), el->get_attr("placeholder"));
        tb->m_dom = el;
        tb->set_editable(true);
        tb->set_alignment(TextBox::Alignment::Left);
        tb->set_font_size(cs.text.fontSize > 10.f ? std::clamp((int)std::lround(cs.text.fontSize * 0.9f), 13, 20) : 15);
        int rows = 2;
        if (const std::string *rv = el->find_attr("rows")) {
            int r = std::atoi(rv->c_str());
            if (r >= 1 && r <= 20) rows = r;
        }
        bool in_bordered_wrapper = false;
        {
            const Widget *anc = container;
            for (int up = 0; up < 3 && anc; ++up, anc = anc->parent()) {
                if (auto *pb = dynamic_cast<const PageBlock *>(anc)) {
                    if ((pb->m_border_t > 0.f || pb->m_border_b > 0.f) && pb->m_border_color.a > 0.01f) {
                        in_bordered_wrapper = true;
                        break;
                    }
                }
            }
        }
        if (cs.border_t > 0.f && cs.border_color.a > 0.01f) {
            tb->m_has_border = true;
            tb->m_border_w = cs.border_t;
            tb->m_border_r = cs.border_radius;
            tb->m_border_col = cs.border_color;
        } else if (in_bordered_wrapper && cs.border_t <= 0.f && cs.border_b <= 0.f &&
                   cs.background_color.a <= 0.01f) {
            if (Screen *scr = container->screen()) {
                if (Theme *nt = B.view->get_ce_theme(scr->nvg_context(), cs.text.fgColor))
                    tb->set_theme(nt);
            }
        }
        int tw = cs.width_px > 40.f ? (int)std::lround(cs.width_px) : 340;
        int th = cs.height_px >= 24.f ? std::clamp((int)std::lround(cs.height_px), 28, 180)
                                      : (rows <= 1 ? 36 : std::min(140, 24 + rows * 18));
        tb->set_min_size(Vector2i(tw, th));
        tb->set_live(true);
        if (auto *fl = dynamic_cast<FlexLayout *>(container->layout())) {
            if (fl->direction() == FlexDirection::Row &&
                (cs.flex_grow > 0.f || cs.width_pct >= 99.f || in_bordered_wrapper || rows <= 1))
                fl->set_flex_item(tb, FlexLayout::FlexItem(cs.flex_grow > 0.f ? cs.flex_grow : 1.0f));
        }
        tb->on_focus = [pv, el](bool focused) {
            if (!pv->is_rebuilding() && pv->on_focus_change)
                pv->on_focus_change(el, focused);
        };
        tb->on_live_text = [pv, el](const std::string &val) {
            el->form_value = val;
            el->form_value_dirty = true;
            pv->dispatch_dom_event(el, "input");
        };
        tb->on_enter = [pv, el](const std::string &val) {
            el->form_value = val;
            el->form_value_dirty = true;
            pv->dispatch_dom_event(el, "input");
            pv->dispatch_dom_event(el, "change");
            if (!pv->dispatch_key_event(el, "keydown", "Enter", false, false, false, false)) {
                if (DomNode *form = el->closest_tag("form"))
                    pv->submit_form(form);
            }
        };
        tb->set_callback([pv, el](const std::string &val) {
            el->form_value = val;
            el->form_value_dirty = true;
            pv->dispatch_dom_event(el, "input");
            pv->dispatch_dom_event(el, "change");
            return true;
        });
        ++B.widget_count;
        return;
    }

    if (tag == "select") {
        std::vector<std::string> items;
        int sel_idx = el->form_selected_index >= 0 ? el->form_selected_index : 0;
        int idx = 0;
        for (const auto &c : el->children) {
            if (c->is_element() && c->tag == "option") {
                std::string label = c->text_content();
                size_t a = 0; while (a < label.size() && std::isspace((unsigned char)label[a])) ++a;
                size_t b = label.size(); while (b > a && std::isspace((unsigned char)label[b - 1])) --b;
                items.push_back(label.substr(a, b - a));
                if (el->form_selected_index < 0 && c->has_attr("selected"))
                    sel_idx = idx;
                ++idx;
            }
        }
        if (items.empty()) items.push_back("");
        auto *dd = new Dropdown(container, items, {}, Dropdown::ComboBox,
                                items[std::clamp(sel_idx, 0, (int)items.size() - 1)]);
        dd->set_selected_index(std::clamp(sel_idx, 0, (int)items.size() - 1));
        dd->set_live(true);
        align_inline_control(container, dd, cs);
        dd->set_selected_callback([pv, el](int chosen) {
            el->form_selected_index = chosen;
            pv->dispatch_dom_event(el, "change");
        });
        ++B.widget_count;
        return;
    }
}

// Estimate max-content width of a table cell for HTML column sizing
static float estimate_cell_natural_width(const DomNode *n, const ComputedStyle &cs,
                                         const Stylesheet &sheet, float vw, bool dark,
                                         const std::string &base_url, int depth = 0) {
    if (!n || depth > 8) return 0.f;
    if (n->is_text()) {
        // Collapse whitespace and count visible chars
        int chars = 0;
        bool ws = false;
        for (char c : n->text) {
            if (std::isspace((unsigned char)c)) {
                if (!ws) { ++chars; ws = true; }
            } else {
                ++chars; ws = false;
            }
        }
        return (float)chars * (cs.text.fontSize * 0.58f);
    }
    if (!n->is_element()) return 0.f;
    const std::string &t = n->tag;
    if (t == "table") return 400.f; // nested tables want full available width
    if (t == "input" || t == "textarea" || t == "select" || t == "button") {
        ComputedStyle ccs = compute_style(n, cs, sheet, vw, dark, base_url);
        if (ccs.display == Display::None) return 0.f;
        float fw = estimate_form_control_width(n, ccs);
        return fw > 0.f ? (fw + ccs.pad_l + ccs.pad_r + ccs.mar_l + ccs.mar_r) : 0.f;
    }
    if (t == "img") {
        float w = 0.f;
        if (n->has_attr("width")) w = (float)std::atof(n->get_attr("width").c_str());
        if (w <= 0.f) {
            ComputedStyle ics = compute_style(n, cs, sheet, vw, dark, base_url);
            w = ics.width_px > 0.f ? ics.width_px : 18.f;
        }
        return w + 4.f;
    }
    ComputedStyle ccs = compute_style(n, cs, sheet, vw, dark, base_url);
    if (ccs.display == Display::None) return 0.f;
    if (ccs.width_px > 0.f)
        return ccs.width_px + ccs.pad_l + ccs.pad_r + ccs.mar_l + ccs.mar_r;
    float sum = 0.f;
    for (const auto &ch : n->children)
        sum += estimate_cell_natural_width(ch.get(), ccs, sheet, vw, dark, base_url, depth + 1);
    return sum + ccs.pad_l + ccs.pad_r + ccs.mar_l + ccs.mar_r;
}

static void build_table(Widget *container, DomNode *table_el, const ComputedStyle &table_cs,
                        const ComputedStyle &parent_cs, BuildCtx &B,
                        DomNode *active_link, int list_depth, int depth) {
    float avail_w = std::max(240.f, B.viewport_w - 16.f);
    float target_w = avail_w;
    bool has_explicit_w = false;
    bool explicit_narrow = false;
    if (table_cs.width_pct > 0.f) {
        has_explicit_w = true;
        target_w = avail_w * (table_cs.width_pct / 100.f);
        if (table_cs.width_pct < 99.5f) explicit_narrow = true;
    } else if (table_cs.width_px > 0.f) {
        has_explicit_w = true;
        target_w = table_cs.width_px;
        explicit_narrow = true;
    }
    if (table_cs.min_width_px > 0.f) {
        has_explicit_w = true;
        target_w = std::max(target_w, table_cs.min_width_px);
    }
    if (table_cs.max_width_px > 0.f) target_w = std::min(target_w, table_cs.max_width_px);
    target_w = std::min(target_w, avail_w);

    // cellpadding / cellspacing HTML attributes
    int cellpadding = -1;
    if (table_el->has_attr("cellpadding"))
        cellpadding = std::max(0, std::atoi(table_el->get_attr("cellpadding").c_str()));
    int cellspacing = 2; // HTML default border-spacing
    if (table_el->has_attr("cellspacing"))
        cellspacing = std::clamp(std::atoi(table_el->get_attr("cellspacing").c_str()), 0, 24);
    else if (cellpadding == 0)
        cellspacing = 0;

    // Center table if inside <center> or margin:auto and narrower than viewport
    Widget *host = container;
    bool center_tbl = explicit_narrow && target_w < avail_w - 4.f &&
                      (parent_cs.text_align == TextAlignment::Center || table_cs.margin_auto_x);
    if (center_tbl) {
        host = make_block(container, nullptr, FlexDirection::Column,
                          JustifyContent::FlexStart, AlignItems::Center, 0);
        ++B.widget_count;
    }

    PageBlock *tbl = make_block(host, table_el, FlexDirection::Column,
                                JustifyContent::FlexStart, AlignItems::Stretch, cellspacing);
    if (cellspacing > 0 && !table_cs.has_author_pad) {
        if (auto *tfl = dynamic_cast<FlexLayout *>(tbl->layout()))
            tfl->set_padding(cellspacing, cellspacing, cellspacing, cellspacing);
    }
    apply_block_decoration(tbl, table_cs, B);
    if (center_tbl) {
        int tw = (int)std::lround(target_w);
        tbl->set_min_size(Vector2i(tw, tbl->min_size().y()));
        tbl->set_max_size(Vector2i(tw, tbl->max_size().y()));
    }
    ++B.widget_count;

    // Collect all direct <tr> rows (including inside thead/tbody/tfoot)
    std::vector<DomNode *> rows;
    std::function<void(DomNode *)> gather_rows = [&](DomNode *n) {
        for (auto &c : n->children) {
            if (!c->is_element()) continue;
            if (c->tag == "tr") rows.push_back(c.get());
            else if (c->tag == "thead" || c->tag == "tbody" || c->tag == "tfoot")
                gather_rows(c.get());
        }
    };
    gather_rows(table_el);

    // Pass 1: inspect grid structure & column natural/explicit widths
    struct CellInfo {
        DomNode      *el = nullptr;
        ComputedStyle cs;
        int           col = 0;
        int           colspan = 1;
        float         nat_w = 0.f;
    };
    struct RowInfo {
        DomNode              *el = nullptr;
        ComputedStyle         cs;
        std::vector<CellInfo> cells;
    };

    std::vector<RowInfo> grid;
    grid.reserve(rows.size());
    int num_cols = 0;
    for (DomNode *tr : rows) {
        RowInfo ri;
        ri.el = tr;
        ri.cs = compute_style(tr, table_cs, *B.sheet, B.viewport_w, B.dark, B.base_url);
        if (ri.cs.display == Display::None) continue;
        int col = 0;
        for (auto &cp : tr->children) {
            DomNode *cell = cp.get();
            if (!cell->is_element() || (cell->tag != "td" && cell->tag != "th")) continue;
            ComputedStyle ccs = compute_style(cell, ri.cs, *B.sheet, B.viewport_w, B.dark, B.base_url);
            if (ccs.display == Display::None) continue;
            if (cellpadding >= 0 && !ccs.has_author_pad) {
                ccs.pad_t = ccs.pad_r = ccs.pad_b = ccs.pad_l = (float)cellpadding;
            }
            int span = std::max(1, std::atoi(cell->get_attr("colspan").c_str()));
            float nw = 0.f;
            for (const auto &ch : cell->children)
                nw += estimate_cell_natural_width(ch.get(), ccs, *B.sheet, B.viewport_w, B.dark, B.base_url);
            nw += ccs.pad_l + ccs.pad_r + ccs.border_l + ccs.border_r + 4.f;
            ri.cells.push_back(CellInfo{ cell, std::move(ccs), col, span, nw });
            col += span;
        }
        num_cols = std::max(num_cols, col);
        grid.push_back(std::move(ri));
    }

    // Pass 2: solve column widths
    std::vector<float> col_fixed(std::max(num_cols, 1), 0.f);
    std::vector<float> col_pct(std::max(num_cols, 1), 0.f);
    std::vector<float> col_nat(std::max(num_cols, 1), 0.f);
    float max_span_row_w = 0.f;
    for (const auto &ri : grid) {
        float row_w = 0.f;
        for (const auto &ci : ri.cells) {
            row_w += ci.nat_w;
            if (ci.colspan != 1 || ci.col >= num_cols) continue;
            if (ci.cs.width_px > 0.f) {
                float fw = ci.cs.width_px + ci.cs.pad_l + ci.cs.pad_r;
                col_fixed[ci.col] = std::max(col_fixed[ci.col], fw);
            } else if (ci.cs.width_pct > 0.f) {
                col_pct[ci.col] = std::max(col_pct[ci.col], ci.cs.width_pct);
            }
            col_nat[ci.col] = std::max(col_nat[ci.col], ci.nat_w);
        }
        max_span_row_w = std::max(max_span_row_w, row_w);
    }

    std::vector<float> col_w(std::max(num_cols, 1), 0.f);
    std::vector<bool>  col_is_flex(std::max(num_cols, 1), false);
    float used_w = 0.f;
    float gaps_w = (num_cols > 1) ? (float)((num_cols - 1) * cellspacing) : 0.f;
    bool has_tbl_box_pad = (table_cs.pad_l + table_cs.border_l + table_cs.pad_r + table_cs.border_r +
                            table_cs.pad_t + table_cs.border_t + table_cs.pad_b + table_cs.border_b) > 0.f;
    float outer_pad_w = has_tbl_box_pad
        ? (table_cs.pad_l + table_cs.border_l + table_cs.pad_r + table_cs.border_r)
        : (float)(2 * cellspacing);
    float inner_table_w = std::max(120.f, target_w - outer_pad_w - gaps_w);

    bool any_col_pct = false;
    float nat_sum_w = 0.f;
    for (int c = 0; c < num_cols; ++c) {
        if (col_pct[c] > 0.f) any_col_pct = true;
        float cw_c = col_fixed[c] > 0.f ? col_fixed[c] : std::ceil(col_nat[c]) + 4.f;
        nat_sum_w += cw_c;
    }

    // HTML/CSS width:auto tables shrink-to-fit when their natural width fits within avail_w
    int flex_count = 0;
    bool shrink_to_fit = !has_explicit_w && !any_col_pct && num_cols > 0 &&
                         nat_sum_w > 0.f && std::max(nat_sum_w, max_span_row_w) + outer_pad_w + gaps_w < avail_w - 8.f;
    if (shrink_to_fit) {
        float extra_span = std::max(0.f, max_span_row_w - nat_sum_w);
        float sum_cols = 0.f;
        for (int c = 0; c < num_cols; ++c) {
            float cw_c = col_fixed[c] > 0.f ? col_fixed[c] : std::max(16.f, std::ceil(col_nat[c]) + 4.f);
            if (c == num_cols - 1) cw_c += extra_span;
            col_w[c] = cw_c;
            sum_cols += cw_c;
        }
        inner_table_w = sum_cols;
        int tw = std::max(24, (int)std::ceil(sum_cols + gaps_w + outer_pad_w));
        tbl->set_min_size(Vector2i(tw, tbl->min_size().y()));
        tbl->set_max_size(Vector2i(tw, tbl->max_size().y()));
        if (!center_tbl) {
            if (auto *hfl = dynamic_cast<FlexLayout *>(host->layout())) {
                if (hfl->direction() == FlexDirection::Column ||
                    hfl->direction() == FlexDirection::ColumnReverse) {
                    FlexLayout::FlexItem fi;
                    fi.align_self = (parent_cs.text_align == TextAlignment::Center || table_cs.margin_auto_x)
                                        ? AlignItems::Center : AlignItems::FlexStart;
                    hfl->set_flex_item(tbl, fi);
                }
            }
        }
    } else {
        // First assign explicit px, explicit %, and genuinely narrow intrinsic columns
        int widest_flex = -1;
        float widest_nat = -1.f;
        for (int c = 0; c < num_cols; ++c) {
            if (col_fixed[c] > 0.f) {
                col_w[c] = col_fixed[c];
                used_w += col_w[c];
            } else if (col_pct[c] > 0.f) {
                col_w[c] = inner_table_w * (col_pct[c] / 100.f);
                used_w += col_w[c];
            } else {
                if (col_nat[c] > widest_nat) { widest_nat = col_nat[c]; widest_flex = c; }
            }
        }
        // Lock narrow content-sized columns (e.g. rank "1.", votearrow, "login") to natural width
        // so they never bloat into equal 33% slabs!
        for (int c = 0; c < num_cols; ++c) {
            if (col_w[c] > 0.f) continue;
            if (num_cols > 1 && c != widest_flex && col_nat[c] > 0.f && col_nat[c] <= 110.f) {
                col_w[c] = std::ceil(col_nat[c]) + 2.f;
                used_w += col_w[c];
            } else {
                col_is_flex[c] = true;
                ++flex_count;
            }
        }
        if (flex_count == 0 && num_cols > 0) {
            int pick = widest_flex >= 0 ? widest_flex : (num_cols - 1);
            col_is_flex[pick] = true;
            flex_count = 1;
        }

        float rem_w = std::max(80.f, inner_table_w - used_w);
        float flex_nat_sum = 0.f;
        for (int c = 0; c < num_cols; ++c)
            if (col_is_flex[c]) flex_nat_sum += std::max(col_nat[c], 40.f);
        for (int c = 0; c < num_cols; ++c) {
            if (col_is_flex[c]) {
                col_w[c] = rem_w * (std::max(col_nat[c], 40.f) / std::max(flex_nat_sum, 1.f));
            }
        }
    }

    // Pass 3: build rows & cells
    BuildCtx subB = B;
    subB.viewport_w = inner_table_w;

    for (auto &ri : grid) {
        // HTML table cells default to vertical-align: middle unless valign="top"/"bottom"
        PageBlock *row = make_block(tbl, ri.el, FlexDirection::Row,
                                    JustifyContent::FlexStart, AlignItems::Center, cellspacing);
        apply_block_decoration(row, ri.cs, subB);
        if (ri.cells.empty() && ri.cs.height_px > 0.f) {
            int rh = std::clamp((int)std::lround(ri.cs.height_px), 1, 400);
            row->set_min_height(rh);
            row->set_max_height(rh);
            row->set_height(rh);
        }
        ++B.widget_count;

        auto *row_fl = dynamic_cast<FlexLayout *>(row->layout());
        for (auto &ci : ri.cells) {
            AlignItems valign_self = AlignItems::Auto; // inherit row's Center (CSS td default)
            if (ci.el->has_attr("valign")) {
                std::string va = ci.el->get_attr("valign");
                for (char &ch : va) ch = (char)std::tolower((unsigned char)ch);
                if (va == "top") valign_self = AlignItems::FlexStart;
                else if (va == "bottom") valign_self = AlignItems::FlexEnd;
                else if (va == "middle" || va == "center") valign_self = AlignItems::Center;
            }
            PageBlock *cb = make_block(row, ci.el, FlexDirection::Column,
                                       JustifyContent::FlexStart, AlignItems::Stretch, 0);
            // Don't let apply_block_decoration clamp cell width before our solver sets it
            ComputedStyle dec_cs = ci.cs;
            dec_cs.width_px = 0.f;
            dec_cs.width_pct = 0.f;
            apply_block_decoration(cb, dec_cs, subB);
            ++B.widget_count;

            bool spans_flex = false;
            float span_px = 0.f;
            int col_end = std::min(ci.col + ci.colspan, num_cols);
            for (int c = ci.col; c < col_end; ++c) {
                if (col_is_flex[c]) spans_flex = true;
                span_px += col_w[c];
            }
            if (col_end - ci.col > 1 && cellspacing > 0)
                span_px += (float)((col_end - ci.col - 1) * cellspacing);

            if (row_fl) {
                FlexLayout::FlexItem fi;
                fi.align_self = valign_self;
                if (!spans_flex && span_px > 0.f) {
                    int sw = std::max(1, (int)std::lround(span_px));
                    fi.flex_basis = sw;
                    fi.flex_grow = 0.f;
                    fi.flex_shrink = 0.f;
                    cb->set_min_size(Vector2i(sw, cb->min_size().y()));
                    cb->set_max_size(Vector2i(sw, cb->max_size().y()));
                } else if (flex_count == 1 && spans_flex) {
                    fi.flex_grow = 1.f;
                    fi.flex_shrink = 1.f;
                    fi.flex_basis = 0;
                } else {
                    fi.flex_grow = std::max(1.f, span_px / 100.f);
                    fi.flex_shrink = 1.f;
                    fi.flex_basis = 0;
                }
                row_fl->set_flex_item(cb, fi);
            }

            BuildCtx cellB = subB;
            if (span_px > 20.f) cellB.viewport_w = span_px;
            InlineFlow cell_flow;
            cell_flow.align = ci.cs.text_align;
            for (auto &k : ci.el->children)
                build_node(cb, k.get(), ci.cs, cellB, cell_flow, active_link, list_depth, 0, depth + 1);
            flush_flow(cb, cell_flow, cellB);
            B.widget_count = cellB.widget_count;
        }
    }
}

static void build_node(Widget *container, DomNode *node, const ComputedStyle &parent_cs,
                       BuildCtx &B, InlineFlow &flow, DomNode *active_link,
                       int list_depth, int ol_index, int depth,
                       const ComputedStyle *precomputed_cs) {
    if (!node || depth > 96 || B.widget_count >= BuildCtx::kMaxWidgets) return;

    if (node->is_text()) {
        if (!parent_cs.visibility_hidden)
            flow.emit_text(node->text, parent_cs.text, active_link);
        return;
    }
    if (!node->is_element()) {
        for (auto &c : node->children)
            build_node(container, c.get(), parent_cs, B, flow, active_link, list_depth, 0, depth + 1);
        return;
    }

    const std::string &tag = node->tag;
    // Fast-skip non-rendered metadata/template tags before CSS cascade
    if (tag == "head" || tag == "script" || tag == "style" || tag == "meta" ||
        tag == "link" || tag == "title" || tag == "noscript" || tag == "template" ||
        tag == "datalist")
        return;

    ComputedStyle owned_cs;
    const ComputedStyle &cs = precomputed_cs
        ? *precomputed_cs
        : ([&]() -> const ComputedStyle & {
              if (B.style_calls) ++(*B.style_calls);
              auto ts0 = B.style_ms ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
              owned_cs = compute_style(node, parent_cs, *B.sheet, B.viewport_w, B.dark, B.base_url);
              if (B.style_ms)
                  *B.style_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ts0).count();
              return owned_cs;
          })();
    static const bool kDbgDom = (std::getenv("FT_DEBUG_DOM") != nullptr);
    if (kDbgDom && depth <= 20) {
        fprintf(stderr, "%*s<%s role=\"%s\" slot=\"%s\" class=\"%s\"> disp=%d pos=%d hid=%d(op=%.2f clip=%d off=%d) bg=#%02x%02x%02x/%02x fg=#%02x%02x%02x w=%.0f/%.0f%% maxw=%.0f h=%.0f\n",
                depth * 2, "", tag.c_str(), node->get_attr("role").c_str(), node->get_attr("data-slot").c_str(), node->get_attr("class").c_str(),
                (int)cs.display, (int)cs.position, is_visually_hidden(cs) ? 1 : 0,
                cs.text.opacity, cs.clip_sr_only ? 1 : 0, cs.offscreen_hidden ? 1 : 0,
                (int)(cs.background_color.r*255), (int)(cs.background_color.g*255), (int)(cs.background_color.b*255), (int)(cs.background_color.a*255),
                (int)(cs.text.fgColor.r*255), (int)(cs.text.fgColor.g*255), (int)(cs.text.fgColor.b*255),
                cs.width_px, cs.width_pct, cs.max_width_px, cs.height_px);
    }
    if (is_visually_hidden(cs, node)) {
        // Fade-in <img> elements (e.g. X.com's data-loading:opacity-0) still need
        // their image fetched and load event fired so JS clears opacity: 0.
        if (tag == "img" && cs.display != Display::None && B.view->image_resolver) {
            std::string raw_src = node->get_attr("src");
            if (!raw_src.empty()) {
                std::string abs_src = resolve_url(B.base_url, raw_src);
                ImageInfo info = B.view->image_resolver(abs_src);
                if (info.id > 0 && B.view->on_image_ready &&
                    (!node->img_complete || node->img_notified_src != abs_src)) {
                    B.view->on_image_ready(abs_src, (int)info.w, (int)info.h, true);
                }
            }
        }
        return;
    }

    // <body>: set page background
    if (tag == "body") {
        if (cs.background_color.a > 0.f) {
            if (auto *pb = dynamic_cast<PageBlock *>(container))
                pb->m_bg = cs.background_color;
            B.view->set_base_colors(cs.text.fgColor,
                                    B.dark ? nvgRGB(150, 155, 170) : nvgRGB(100, 110, 125),
                                    cs.background_color);
        }
        // Apply body padding/margin to root block
        if (auto *fl = dynamic_cast<FlexLayout *>(container->layout())) {
            int pl = (int)std::lround(cs.pad_l + cs.mar_l);
            int pt = (int)std::lround(cs.pad_t + cs.mar_t);
            int pr = (int)std::lround(cs.pad_r + cs.mar_r);
            int pb = (int)std::lround(cs.pad_b + cs.mar_b);
            fl->set_padding(pl, pt, pr, pb);
        }
        for (auto &c : node->children)
            build_node(container, c.get(), cs, B, flow, active_link, list_depth, 0, depth + 1);
        return;
    }

    if (tag == "html" || cs.display == Display::Contents) {
        ComputedStyle pass_cs = cs;
        if (cs.display == Display::Contents) {
            if (pass_cs.width_px <= 0.f) pass_cs.width_px = parent_cs.width_px;
            if (pass_cs.height_px <= 0.f) pass_cs.height_px = parent_cs.height_px;
            if (!pass_cs.overflow_hidden) pass_cs.overflow_hidden = parent_cs.overflow_hidden;
            if (pass_cs.border_radius <= 0.f) pass_cs.border_radius = parent_cs.border_radius;
        }
        for (auto &c : node->children)
            build_node(container, c.get(), pass_cs, B, flow, active_link, list_depth, 0, depth + 1);
        return;
    }

    // Floating overlays (bits-ui/base-ui dropdowns/popovers, dialogs, backdrops, mobile drawer, fixed corner controls)
    auto has_descendant_dialog = [](const DomNode *root) {
        std::function<bool(const DomNode *, int)> walk = [&](const DomNode *n, int d) -> bool {
            if (!n || d > 4) return false;
            for (const auto &c : n->children) {
                if (!c->is_element()) continue;
                std::string r = c->get_attr("role");
                if (r == "dialog" || r == "alertdialog" || (c->tag == "dialog" && c->has_attr("open")))
                    return true;
                if (walk(c.get(), d + 1)) return true;
            }
            return false;
        };
        return walk(root, 0);
    };
    if (!B.in_overlay && cs.position == Position::Fixed && cs.pointer_events_none &&
        has_descendant_dialog(node)) {
        BuildCtx modalB = B;
        modalB.in_fixed_modal = true;
        for (auto &c : node->children)
            build_node(container, c.get(), cs, modalB, flow, active_link, list_depth, 0, depth + 1);
        B.widget_count = modalB.widget_count;
        return;
    }

    auto has_element_child = [](const DomNode *n) {
        for (const auto &c : n->children)
            if (c->is_element()) return true;
        return false;
    };
    bool is_decorative_overlay = (node->get_attr("aria-hidden") == "true" || cs.pointer_events_none);
    bool is_modal_backdrop = !B.in_overlay && cs.position == Position::Fixed &&
        cs.background_color.a > 0.05f && !has_element_child(node) &&
        cs.has_z_index && cs.z_index >= 20 &&
        (cs.has_top || cs.has_bottom || cs.has_left || cs.has_right);
    bool is_mobile_drawer = !B.in_overlay && (tag == "aside" && cs.position == Position::Fixed && node->has_class("is-expanded"));
    bool is_fixed_corner_ctrl = !B.in_overlay && node->get_attr("aria-hidden") != "true" &&
        cs.position == Position::Fixed && cs.has_z_index && cs.z_index >= 20 &&
        (cs.has_left || cs.has_right) && (cs.has_top || cs.has_bottom) &&
        (tag == "button" || tag == "a" ||
         (!cs.pointer_events_none && (tag == "div" || tag == "span") && has_descendant_tag(node, "button") &&
          cs.width_px <= 140.f && cs.height_px <= 140.f));
    bool is_dialog_role = (node->get_attr("role") == "dialog" ||
                           node->get_attr("role") == "alertdialog" ||
                           (tag == "dialog" && node->has_attr("open")));
    bool is_dialog_overlay = !B.in_overlay && is_dialog_role &&
        (cs.position == Position::Fixed || parent_cs.position == Position::Fixed ||
         B.in_fixed_modal || (tag == "dialog" && node->has_attr("open")));
    bool is_floating_overlay = !B.in_overlay && (
        is_modal_backdrop ||
        is_mobile_drawer ||
        is_fixed_corner_ctrl ||
        is_dialog_overlay ||
        node->has_attr("data-bits-floating-content-wrapper") ||
        (cs.position == Position::Fixed && !is_decorative_overlay &&
         (node->get_attr("role") == "menu" || node->get_attr("data-slot") == "dropdown-menu-content" ||
          node->get_attr("data-slot") == "popover-content" ||
          (cs.has_translate && cs.has_z_index && cs.z_index >= 20))));
    if (is_floating_overlay) {
        bool is_flex = (cs.display == Display::Flex || cs.display == Display::InlineFlex);
        FlexDirection dir = is_flex ? to_nvg_dir(cs.flex_direction)
                                    : (tag == "button" ? FlexDirection::Row : FlexDirection::Column);
        JustifyContent just = is_flex ? to_nvg_justify(cs.justify_content)
                                      : (tag == "button" ? JustifyContent::Center : JustifyContent::FlexStart);
        AlignItems al = is_flex ? to_nvg_align(cs.align_items)
                                : (tag == "button" ? AlignItems::Center : AlignItems::Stretch);
        int gap = is_flex ? (int)std::lround(cs.gap) : 0;

        PageBlock *ov_blk = make_block(B.view, node, dir, just, al, gap);
        if (tag == "button") {
            ov_blk->m_is_button = true;
            ov_blk->m_cursor_pointer = true;
        }
        apply_block_decoration(ov_blk, cs, B);
        if (is_mobile_drawer) {
            ov_blk->m_elevated = true;
            if (ov_blk->m_bg.a < 0.85f)
                ov_blk->m_bg = B.dark ? nvgRGBA(30, 31, 35, 252) : nvgRGBA(244, 245, 247, 252);
            if (ov_blk->m_border_r <= 0.f) {
                ov_blk->m_border_r = 1.f;
                ov_blk->m_border_color = B.hr_color;
            }
        } else if (is_dialog_overlay) {
            if (!ov_blk->m_has_shadow) ov_blk->m_elevated = true;
            if (ov_blk->m_bg.a < 0.05f)
                ov_blk->m_bg = B.dark ? nvgRGB(24, 26, 33) : nvgRGB(255, 255, 255);
        }
        ++B.widget_count;

        FloatingOverlay ov;
        ov.widget = ov_blk;
        ov.dom = node;
        if (is_modal_backdrop) {
            ov.z_index = std::min(cs.has_z_index ? cs.z_index : 45, 49);
            ov.full_viewport = true;
        } else if (is_mobile_drawer) {
            ov.z_index = 25;
            ov.has_x = true;
            ov.x = 0.0f;
            ov.has_y = true;
            ov.y = 0.0f;
            ov.full_height = true;
            ov.explicit_w = cs.width_px > 40.f ? cs.width_px : 320.f;
        } else {
            ov.z_index = cs.has_z_index ? cs.z_index
                         : (is_dialog_overlay ? (parent_cs.has_z_index ? parent_cs.z_index + 1 : 55) : 50);
            if (is_dialog_overlay && ov.z_index < 55)
                ov.z_index = 55;
            if (is_dialog_overlay) {
                float dw = cs.width_px > 40.f ? cs.width_px : cs.max_width_px;
                if (dw > 40.f) {
                    ov.explicit_w = dw;
                    if (cs.width_pct >= 90.f || cs.width_px > 40.f)
                        ov.fixed_width = true;
                }
            }
            if (cs.has_left || cs.has_translate) {
                ov.has_x = true;
                ov.x = (is_fixed_corner_ctrl ? B.fixed_offset_x : 0.f) +
                       (cs.has_left ? cs.left_px : 0.f) +
                       (cs.has_translate ? cs.translate_x : 0.f);
            }
            if (cs.has_top || cs.has_translate) {
                ov.has_y = true;
                ov.y = (cs.has_top ? cs.top_px : 0.f) + (cs.has_translate ? cs.translate_y : 0.f);
            }
            if (cs.has_right && !ov.has_x) {
                ov.has_right = true;
                ov.right = cs.right_px;
            }
            if (cs.has_bottom && !ov.has_y) {
                ov.has_bottom = true;
                ov.bottom = cs.bottom_px;
            }
        }
        B.view->add_floating_overlay(ov);

        BuildCtx ovB = B;
        ovB.in_overlay = true;
        if (is_mobile_drawer)
            ovB.viewport_w = std::max(160.f, ov.explicit_w - cs.pad_l - cs.pad_r);
        else if (is_dialog_overlay) {
            float dw = ov.explicit_w > 40.f ? std::min(B.viewport_w - 32.f, ov.explicit_w)
                                            : std::min(B.viewport_w - 32.f, 760.f);
            ovB.viewport_w = std::max(240.f, dw - cs.pad_l - cs.pad_r);
        } else
            ovB.viewport_w = std::min(B.viewport_w - 16.f, 480.f);
        InlineFlow ov_flow;
        ov_flow.align = cs.text_align;
        for (auto &c : node->children)
            build_node(ov_blk, c.get(), cs, ovB, ov_flow, active_link, 0, 0, depth + 1);
        flush_flow(ov_blk, ov_flow, ovB);
        B.widget_count = ovB.widget_count;
        return;
    }

    if (tag == "br") {
        if (!flow.cur && !flow.pending_br && !container->children().empty()) {
            auto *cfl = dynamic_cast<FlexLayout *>(container->layout());
            bool is_col = !cfl || cfl->direction() == FlexDirection::Column ||
                          cfl->direction() == FlexDirection::ColumnReverse;
            if (is_col)
                add_vspacer(container, std::max(8, (int)std::lround(cs.text.fontSize * 0.75f)));
        } else {
            flow.line_break(cs.text);
        }
        return;
    }

    if (tag == "hr") {
        flush_flow(container, flow, B);
        InlineFlow hr_flow;
        Paragraph *p = hr_flow.doc.addParagraph();
        p->isRule = true;
        p->ruleColor = B.hr_color;
        p->ruleThickness = 1.0f;
        p->ruleWidth = 1.0f;
        flush_flow(container, hr_flow, B);
        return;
    }

    // Inline <svg>: rasterize via in-tree pagemade SVG engine
    if (tag == "svg") {
        float vb_w = 0.f, vb_h = 0.f;
        if (const std::string *vb = node->find_attr("viewbox")) {
            float x0 = 0.f, y0 = 0.f, vw = 0.f, vh = 0.f;
            if (std::sscanf(vb->c_str(), "%f%*[, \t]%f%*[, \t]%f%*[, \t]%f", &x0, &y0, &vw, &vh) == 4 &&
                vw > 0.f && vh > 0.f) {
                vb_w = vw;
                vb_h = vh;
            }
        }
        float em_px = cs.text.fontSize / kCssFontScale;
        float w = cs.width_px;
        float h = cs.height_px;
        if (w <= 0.f && cs.width_pct > 0.f) {
            float avail = B.viewport_w;
            if (cs.max_width_px > 0.f) avail = std::min(avail, cs.max_width_px);
            w = avail * (cs.width_pct / 100.f);
        }
        if (w <= 0.f && node->has_attr("width")) {
            float px = 0.f, pct = 0.f;
            if (parse_css_length(node->get_attr("width"), em_px, B.viewport_w, px, pct))
                w = pct > 0.f ? B.viewport_w * (pct / 100.f) : px;
        }
        if (h <= 0.f && node->has_attr("height")) {
            float px = 0.f, pct = 0.f;
            if (parse_css_length(node->get_attr("height"), em_px, B.viewport_w, px, pct))
                h = pct > 0.f ? B.viewport_w * (pct / 100.f) : px;
        }
        if (w <= 0.f && h <= 0.f && vb_w > 0.f && vb_h > 0.f) {
            if (parent_cs.height_px > 0.f) {
                h = std::min(vb_h, parent_cs.height_px);
                w = h * (vb_w / vb_h);
            } else if (cs.max_width_px > 0.f) {
                w = std::min(vb_w, cs.max_width_px);
            } else {
                w = std::min(vb_w, B.viewport_w);
                h = w * (vb_h / vb_w);
            }
        }
        if (w > 0.f && h <= 0.f)
            h = (vb_w > 0.f && vb_h > 0.f) ? (w * (vb_h / vb_w)) : w;
        if (h > 0.f && w <= 0.f)
            w = (vb_w > 0.f && vb_h > 0.f) ? (h * (vb_w / vb_h)) : h;
        if (w <= 0.f) w = 18.f;
        if (h <= 0.f) h = 18.f;
        // Skip large out-of-flow decorative background SVGs so they don't push flow content down
        if (cs.position == Position::Absolute && !B.in_overlay && (w >= 160.f || h >= 160.f))
            return;

        auto tsvg0 = B.svg_ms ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        if (B.sheet) B.sheet->build_index();
        std::string svg_xml;
        serialize_svg_rec(node, cs, B, true, svg_xml);
        std::string key = "svg:" + svg_xml;
        ImageInfo info;
        if (B.view->image_resolver)
            info = B.view->image_resolver(key);
        if (B.svg_ms)
            *B.svg_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tsvg0).count();

        float max_w = B.viewport_w;
        if (cs.max_width_px > 0.f && cs.max_width_px < max_w) max_w = cs.max_width_px;
        if (w > max_w && max_w >= 8.f) {
            float sc = max_w / w;
            w *= sc;
            h *= sc;
        }
        float max_h = (cs.max_height_px > 0.f) ? cs.max_height_px : 640.f;
        if (h > max_h && max_h >= 8.f) {
            float sc = max_h / h;
            w *= sc;
            h *= sc;
        }
        w = std::max(w, 8.f);
        h = std::max(h, 8.f);

        bool in_flex = false;
        if (auto *fl = dynamic_cast<FlexLayout *>(container->layout()))
            in_flex = (fl->direction() == FlexDirection::Row || fl->direction() == FlexDirection::RowReverse);
        if (in_flex || cs.display == Display::Block || w >= 64.f || h >= 64.f) {
            flush_flow(container, flow, B);
            PageBlock *ib = make_block(container, node);
            ib->m_bg_image = info.id;
            ib->m_bg_image_src = key;
            int iw = (int)std::lround(w), ih = (int)std::lround(h);
            ib->set_min_size(Vector2i(iw, ih));
            ib->set_max_size(Vector2i(iw, ih));
            ++B.widget_count;
        } else if (info.id > 0) {
            flow.emit_inline_image(info.id, w, h, key,
                                   active_link ? cs.text.linkUrl : std::string{}, active_link);
        }
        return;
    }

    // contenteditable="true" (e.g. CodeMirror 6 / rich text inputs)
    if (node->get_attr("contenteditable") == "true") {
        flush_flow(container, flow, B);
        std::string placeholder;
        if (DomNode *ph = node->query_selector(".cm-placeholder"))
            placeholder = ph->text_content();
        if (placeholder.empty()) placeholder = node->get_attr("aria-placeholder");
        if (placeholder.empty()) placeholder = node->get_attr("placeholder");
        std::string cur_val = node->form_value_dirty ? node->form_value : "";

        auto *tb = new ContentEditableBox(container, cur_val, placeholder);
        tb->m_dom = node;
        tb->set_editable(true);
        tb->set_alignment(TextBox::Alignment::Left);
        tb->set_font_size(16);
        tb->set_min_size(Vector2i(140, 36));
        tb->set_live(true);
        // Seamless theme matching the page's foreground color (cached on PageView)
        if (Screen *scr = container->screen()) {
            if (Theme *nt = B.view->get_ce_theme(scr->nvg_context(), cs.text.fgColor))
                tb->set_theme(nt);
        }
        if (auto *fl = dynamic_cast<FlexLayout *>(container->layout())) {
            if (fl->direction() == FlexDirection::Row)
                fl->set_flex_item(tb, FlexLayout::FlexItem(1.0f));
        }
        PageView *pv = B.view;
        tb->on_live_text = [pv, node](const std::string &val) {
            node->form_value = val;
            node->form_value_dirty = true;
            pv->dispatch_dom_event(node, "ce_live_input");
        };
        tb->on_sync = [pv, node](const std::string &val) {
            node->form_value = val;
            node->form_value_dirty = true;
            pv->dispatch_dom_event(node, "input");
        };
        tb->on_key = [pv, node](const std::string &type, const std::string &key,
                                bool shift, bool ctrl, bool meta, bool alt) {
            return pv->dispatch_key_event(node, type, key, shift, ctrl, meta, alt);
        };
        tb->on_pointer = [pv, node, tb](const Vector2i &p, bool down, int mods) {
            Vector2f vp = pv->to_viewport_coords(tb, p);
            bool shift = (mods & GLFW_MOD_SHIFT) != 0;
            bool ctrl  = (mods & GLFW_MOD_CONTROL) != 0;
            bool meta  = (mods & GLFW_MOD_SUPER) != 0;
            bool alt   = (mods & GLFW_MOD_ALT) != 0;
            if (down) {
                pv->dispatch_pointer_event(node, "pointerdown", vp.x(), vp.y(), 0, 1, 1, shift, ctrl, meta, alt);
                pv->dispatch_pointer_event(node, "mousedown", vp.x(), vp.y(), 0, 1, 1, shift, ctrl, meta, alt);
            } else {
                pv->dispatch_pointer_event(node, "pointerup", vp.x(), vp.y(), 0, 0, 1, shift, ctrl, meta, alt);
                pv->dispatch_pointer_event(node, "mouseup", vp.x(), vp.y(), 0, 0, 1, shift, ctrl, meta, alt);
            }
        };
        tb->set_callback([pv, node](const std::string &val) {
            node->form_value = val;
            node->form_value_dirty = true;
            pv->dispatch_dom_event(node, "input");
            return true;
        });
        ++B.widget_count;
        return;
    }

    // <img>
    if (tag == "img") {
        std::string raw_src = node->get_attr("src");
        std::string alt = node->get_attr("alt");
        if (raw_src.empty()) {
            if (!alt.empty()) flow.emit_text(alt, cs.text, active_link);
            return;
        }
        std::string abs_src = resolve_url(B.base_url, raw_src);
        ImageInfo info;
        if (B.view->image_resolver)
            info = B.view->image_resolver(abs_src);
        if (info.id > 0 && B.view->on_image_ready &&
            (!node->img_complete || node->img_notified_src != abs_src)) {
            B.view->on_image_ready(abs_src, (int)info.w, (int)info.h, true);
        }

        float w = cs.width_px;
        float h = cs.height_px;
        if (w <= 0.f && cs.width_pct > 0.f && parent_cs.width_px > 0.f)
            w = parent_cs.width_px * (cs.width_pct / 100.f);
        if (h <= 0.f && parent_cs.height_px > 0.f && (cs.width_pct >= 99.f || parent_cs.overflow_hidden))
            h = parent_cs.height_px;
        if (w <= 0.f && node->has_attr("width"))  w = (float)std::atof(node->get_attr("width").c_str());
        if (h <= 0.f && node->has_attr("height")) h = (float)std::atof(node->get_attr("height").c_str());
        if (info.w > 0.f && info.h > 0.f) {
            if (w <= 0.f && h <= 0.f) { w = info.w; h = info.h; }
            else if (w > 0.f && h <= 0.f) { h = w * (info.h / info.w); }
            else if (h > 0.f && w <= 0.f) { w = h * (info.w / info.h); }
        }
        if (w <= 0.f) w = parent_cs.width_px > 0.f ? parent_cs.width_px : 180.f;
        if (h <= 0.f) h = parent_cs.height_px > 0.f ? parent_cs.height_px : 120.f;
        if (parent_cs.overflow_hidden && parent_cs.width_px > 0.f && w > parent_cs.width_px) {
            float sc = parent_cs.width_px / w;
            w = parent_cs.width_px;
            h = (parent_cs.height_px > 0.f) ? std::min(h, parent_cs.height_px) : (h * sc);
        }
        if (parent_cs.overflow_hidden && parent_cs.height_px > 0.f && h > parent_cs.height_px) {
            h = parent_cs.height_px;
        }
        // Clamp oversized images to CSS max-width / max-height and current container width
        float max_w = (B.viewport_w < 500.f)
                          ? std::max(100.f, B.viewport_w - 8.f)
                          : std::max(200.f, B.viewport_w - 32.f);
        if (cs.max_width_px > 0.f && cs.max_width_px < max_w)
            max_w = cs.max_width_px;
        if (w > max_w) {
            float sc = max_w / w;
            w *= sc;
            h *= sc;
        }
        if (cs.max_height_px > 0.f && h > cs.max_height_px) {
            float sc = cs.max_height_px / h;
            w *= sc;
            h *= sc;
        }

        float eff_radius = std::max(cs.border_radius,
                                    parent_cs.overflow_hidden ? parent_cs.border_radius : 0.f);
        bool has_border = (cs.border_t > 0.f || cs.border_r > 0.f ||
                           cs.border_b > 0.f || cs.border_l > 0.f);
        if (eff_radius > 0.f && w > 0.f && h > 0.f) {
            flush_flow(container, flow, B);
            PageBlock *ib = make_block(container, node, FlexDirection::Column,
                                       JustifyContent::FlexStart, AlignItems::FlexStart, 0);
            ib->m_bg_image = info.id;
            ib->m_bg_image_src = abs_src;
            ib->m_bg_cover = true;
            ib->m_radius = eff_radius;
            ib->m_border_t = cs.border_t;
            ib->m_border_r = cs.border_r;
            ib->m_border_b = cs.border_b;
            ib->m_border_l = cs.border_l;
            ib->m_border_color = cs.border_color;
            ib->m_bg = cs.background_color;
            if (!cs.text.linkUrl.empty()) ib->m_link_url = cs.text.linkUrl;
            int iw = std::max(1, (int)std::lround(w));
            int ih = std::max(1, (int)std::lround(h));
            ib->set_min_size(Vector2i(iw, ih));
            ib->set_max_size(Vector2i(iw, ih));
            ++B.widget_count;
            return;
        }
        bool as_block = (cs.display == Display::Block || has_border || w >= 120.f || h >= 80.f);
        if (!as_block) {
            flow.emit_inline_image(info.id, w, h, abs_src, cs.text.linkUrl, active_link);
        } else {
            flush_flow(container, flow, B);
            Widget *img_host = container;
            if (has_border) {
                PageBlock *frame = make_block(container, node, FlexDirection::Column,
                                              JustifyContent::FlexStart, AlignItems::FlexStart, 0);
                frame->m_border_t = cs.border_t;
                frame->m_border_r = cs.border_r;
                frame->m_border_b = cs.border_b;
                frame->m_border_l = cs.border_l;
                frame->m_border_color = cs.border_color;
                frame->m_bg = cs.background_color;
                frame->m_radius = cs.border_radius;
                if (!cs.text.linkUrl.empty()) frame->m_link_url = cs.text.linkUrl;
                int fw = (int)std::lround(w + cs.border_l + cs.border_r);
                int fh = (int)std::lround(h + cs.border_t + cs.border_b);
                frame->set_min_size(Vector2i(fw, fh));
                frame->set_max_size(Vector2i(fw, fh));
                if (auto *ffl = dynamic_cast<FlexLayout *>(frame->layout()))
                    ffl->set_padding((int)std::lround(cs.border_l), (int)std::lround(cs.border_t),
                                     (int)std::lround(cs.border_r), (int)std::lround(cs.border_b));
                ++B.widget_count;
                img_host = frame;
            }
            InlineFlow im_flow;
            Paragraph *p = im_flow.doc.addParagraph();
            p->isImage = true;
            p->image = info.id;
            p->image_w = w;
            p->image_h = h;
            p->image_src = abs_src;
            p->linkUrl = cs.text.linkUrl;
            p->alignment = cs.text_align;
            flush_flow(img_host, im_flow, B);
            if (!img_host->children().empty()) {
                if (auto *pt = dynamic_cast<PageText *>(img_host->children().back())) {
                    pt->m_img_max_w = cs.max_width_px;
                    pt->m_img_max_h = cs.max_height_px;
                }
            }
        }
        return;
    }

    // <video>: live FFmpeg/SafeWatch video surface (or poster fallback).
    // When paused while a custom JS player (e.g. X.com) renders a sibling <img> poster overlay,
    // keep the <video> box out of the flex flow until playback starts or the overlay unmounts.
    if (tag == "video") {
        VideoInfo vi;
        if (B.view->video_resolver)
            vi = B.view->video_resolver(node);

        bool has_sibling_img = false;
        if (node->parent) {
            std::function<bool(const DomNode *)> find_img = [&](const DomNode *cur) -> bool {
                if (!cur || cur == node) return false;
                if (cur->is_element() && cur->tag == "img" && !cur->get_attr("src").empty())
                    return true;
                for (const auto &ch : cur->children)
                    if (find_img(ch.get())) return true;
                return false;
            };
            for (const auto &sib : node->parent->children) {
                if (find_img(sib.get())) { has_sibling_img = true; break; }
            }
        }
        if (has_sibling_img && !vi.playing) return;

        std::string raw_poster = node->get_attr("poster");
        std::string abs_poster = raw_poster.empty() ? "" : resolve_url(B.base_url, raw_poster);
        ImageInfo pinfo;
        if (!abs_poster.empty() && B.view->image_resolver)
            pinfo = B.view->image_resolver(abs_poster);

        float nat_w = (vi.w > 0.f) ? vi.w : pinfo.w;
        float nat_h = (vi.h > 0.f) ? vi.h : pinfo.h;
        float w = cs.width_px;
        float h = cs.height_px;
        if (w <= 0.f && node->has_attr("width")) {
            std::string wa = node->get_attr("width");
            if (wa.find('%') == std::string::npos) w = (float)std::atof(wa.c_str());
        }
        if (h <= 0.f && node->has_attr("height")) {
            std::string ha = node->get_attr("height");
            if (ha.find('%') == std::string::npos) h = (float)std::atof(ha.c_str());
        }
        if (nat_w > 0.f && nat_h > 0.f) {
            if (w <= 0.f && h <= 0.f) { w = nat_w; h = nat_h; }
            else if (w > 0.f && h <= 0.f) { h = w * (nat_h / nat_w); }
            else if (h > 0.f && w <= 0.f) { w = h * (nat_w / nat_h); }
        }
        if (w <= 0.f) w = std::min(560.f, std::max(240.f, B.viewport_w - 32.f));
        if (h <= 0.f) h = w * (9.f / 16.f);

        float max_w = (B.viewport_w < 500.f)
                          ? std::max(100.f, B.viewport_w - 8.f)
                          : std::max(200.f, B.viewport_w - 32.f);
        if (cs.max_width_px > 0.f && cs.max_width_px < max_w)
            max_w = cs.max_width_px;
        if (w > max_w) {
            float sc = max_w / w;
            w *= sc;
            h *= sc;
        }
        if (cs.max_height_px > 0.f && h > cs.max_height_px) {
            float sc = cs.max_height_px / h;
            w *= sc;
            h *= sc;
        }

        flush_flow(container, flow, B);
        auto *vw = new PageVideoWidget(container, node);
        vw->m_poster_img = pinfo.id;
        vw->m_poster_src = abs_poster;
        vw->m_controls = true;
        vw->m_radius = cs.border_radius;
        vw->m_cursor_pointer = true;
        int iw = (int)std::lround(w);
        int ih = (int)std::lround(h);
        vw->set_min_size(Vector2i(iw, ih));
        vw->set_max_size(Vector2i(iw, ih));
        vw->set_size(Vector2i(iw, ih));
        ++B.widget_count;
        return;
    }

    // <iframe>
    if (tag == "iframe") {
        flush_flow(container, flow, B);
        if (!B.view->iframe_factory) return;

        IframeSpec spec;
        spec.node = node;
        std::string raw_src = node->get_attr("src");
        if (!raw_src.empty())
            spec.src = resolve_url(B.base_url, raw_src);
        spec.srcdoc = node->get_attr("srcdoc");

        // Compute dimensions from CSS or HTML width/height attributes (default 300x150)
        float w = cs.width_px;
        float h = cs.height_px;
        if (cs.width_pct >= 99.f) {
            spec.full_width = true;
            w = std::max(240.f, B.viewport_w - cs.mar_l - cs.mar_r);
        } else if (cs.width_pct > 0.f) {
            w = std::max(100.f, B.viewport_w * (cs.width_pct / 100.f));
        }
        if (w <= 0.f && node->has_attr("width")) {
            std::string wa = node->get_attr("width");
            float px = 0.f, pct = 0.f;
            if (parse_css_length(wa, kCssRootPx, B.viewport_w, px, pct)) {
                if (pct >= 99.f) { spec.full_width = true; w = B.viewport_w; }
                else if (pct > 0.f) w = B.viewport_w * (pct / 100.f);
                else w = px;
            }
        }
        if (h <= 0.f && node->has_attr("height")) {
            std::string ha = node->get_attr("height");
            float px = 0.f, pct = 0.f;
            if (parse_css_length(ha, kCssRootPx, B.viewport_w, px, pct)) {
                if (pct > 0.f) h = 760.f * (pct / 100.f);
                else h = px;
            }
        }
        if (w <= 0.f) w = 300.f;
        if (h <= 0.f) h = 150.f;
        // Skip 0x0 / 1x1 hidden tracking iframes
        if (w <= 2.f && h <= 2.f) return;

        spec.width = std::clamp((int)std::lround(w), 40, (int)std::max(300.f, B.viewport_w));
        spec.height = std::clamp((int)std::lround(h), 40, 2400);

        if (cs.mar_t > 0.f) add_vspacer(container, (int)cs.mar_t);

        PageBlock *frame = make_block(container, node, FlexDirection::Column,
                                      JustifyContent::FlexStart, AlignItems::Stretch, 0);
        frame->m_clip = true;
        apply_block_decoration(frame, cs, B);
        // Default subtle iframe border unless CSS or frameborder="0" removed it
        std::string fb = node->get_attr("frameborder");
        bool no_border = (fb == "0" || fb == "no");
        if (!no_border && frame->m_border_t <= 0.f && frame->m_border_l <= 0.f &&
            frame->m_border_r <= 0.f && frame->m_border_b <= 0.f) {
            frame->m_border_t = frame->m_border_r = frame->m_border_b = frame->m_border_l = 1.f;
            frame->m_border_color = B.hr_color;
        }
        frame->set_min_size(Vector2i(spec.full_width ? 0 : spec.width, spec.height));
        frame->set_max_size(Vector2i(spec.full_width ? 0 : spec.width, spec.height));
        frame->set_height(spec.height);

        Widget *sub = B.view->iframe_factory(frame, spec);
        if (sub) {
            if (auto *fl = dynamic_cast<FlexLayout *>(frame->layout()))
                fl->set_flex_item(sub, FlexLayout::FlexItem(1.0f));
        }
        ++B.widget_count;

        if (cs.mar_b > 0.f) add_vspacer(container, (int)cs.mar_b);
        return;
    }

    // Form controls
    if (is_form_control_tag(tag)) {
        flush_flow(container, flow, B);
        build_form_control(container, node, cs, B);
        return;
    }

    // <a>
    if (tag == "a") {
        std::string href = node->get_attr("href");
        std::string abs_href = href.empty() ? "" : resolve_url(B.base_url, href);
        bool is_flex_a = (cs.display == Display::Flex || cs.display == Display::InlineFlex);
        bool block_anchor = (cs.display == Display::Block || is_flex_a ||
                             contains_block_or_form(node));
        if (!block_anchor) {
            ComputedStyle link_cs = cs;
            if (!abs_href.empty()) link_cs.text.linkUrl = abs_href;
            for (auto &c : node->children)
                build_node(container, c.get(), link_cs, B, flow, node, list_depth, 0, depth + 1);
            return;
        }
        flush_flow(container, flow, B);
        FlexDirection adir = is_flex_a ? to_nvg_dir(cs.flex_direction) : FlexDirection::Column;
        JustifyContent ajust = is_flex_a ? to_nvg_justify(cs.justify_content) : JustifyContent::FlexStart;
        AlignItems aal = is_flex_a ? to_nvg_align(cs.align_items) : AlignItems::Stretch;
        int agap = is_flex_a ? (int)std::lround(cs.gap) : 0;
        PageBlock *blk = make_block(container, node, adir, ajust, aal, agap);
        blk->m_link_url = abs_href;
        apply_block_decoration(blk, cs, B);
        ++B.widget_count;
        ComputedStyle link_cs = cs;
        if (!abs_href.empty()) link_cs.text.linkUrl = abs_href;
        InlineFlow sub_flow;
        sub_flow.align = link_cs.text_align;
        for (auto &c : node->children)
            build_node(blk, c.get(), link_cs, B, sub_flow, node, list_depth, 0, depth + 1);
        flush_flow(blk, sub_flow, B);
        return;
    }

    // <table>
    if (tag == "table") {
        flush_flow(container, flow, B);
        if (cs.mar_t > 0.f) add_vspacer(container, (int)cs.mar_t);
        build_table(container, node, cs, parent_cs, B, active_link, list_depth, depth);
        if (cs.mar_b > 0.f) add_vspacer(container, (int)cs.mar_b);
        return;
    }

    // Icon element (mask-image or empty box with bg-image) -> always a sized PageBlock
    if (!cs.mask_image_url.empty()) {
        flush_flow(container, flow, B);
        PageBlock *icon = make_block(container, node, FlexDirection::Column,
                                     JustifyContent::Center, AlignItems::Center, 0);
        int iw = cs.width_px > 1.f ? (int)std::lround(cs.width_px) : 20;
        int ih = cs.height_px > 1.f ? (int)std::lround(cs.height_px) : 20;
        icon->set_min_size(Vector2i(iw, ih));
        icon->set_max_size(Vector2i(iw, ih));
        apply_block_decoration(icon, cs, B);
        ++B.widget_count;
        return;
    }

    // Inline elements (when CSS didn't turn them into block/flex)
    B.sheet->build_index();
    bool has_mask_child = false;
    if (!flow.pre && tag != "code" && tag != "pre" &&
        (B.sheet->has_mask_image_rules || node->children.size() <= 16)) {
        thread_local std::string tok;
        for (const auto &c : node->children) {
            if (!c->is_element()) continue;
            bool maybe_mask = false;
            if (const std::string *st = c->find_attr("style")) {
                if (st->find("mask") != std::string::npos || st->find("MASK") != std::string::npos)
                    maybe_mask = true;
            }
            if (!maybe_mask && B.sheet->has_mask_image_rules) {
                if (B.sheet->has_unclassed_mask_rules) {
                    maybe_mask = true;
                } else if (const std::string *cl = c->find_attr("class")) {
                    size_t i = 0, n = cl->size();
                    while (i < n && !maybe_mask) {
                        while (i < n && std::isspace((unsigned char)(*cl)[i])) ++i;
                        size_t j = i;
                        while (j < n && !std::isspace((unsigned char)(*cl)[j])) ++j;
                        if (j > i) {
                            tok.resize(j - i);
                            for (size_t k = 0; k < j - i; ++k)
                                tok[k] = (char)std::tolower((unsigned char)(*cl)[i + k]);
                            if (B.sheet->mask_classes.count(tok)) maybe_mask = true;
                        }
                        i = j;
                    }
                }
            }
            if (!maybe_mask) continue;
            ComputedStyle ccs = compute_style(c.get(), cs, *B.sheet, B.viewport_w, B.dark, B.base_url);
            if (!ccs.mask_image_url.empty()) { has_mask_child = true; break; }
        }
    }
    // Floating input placeholder label (position: absolute; pointer-events: none sibling of <input>):
    // already extracted into the sibling TextBox placeholder, so skip rendering it in flow.
    if (cs.position == Position::Absolute && cs.pointer_events_none && node->parent) {
        for (const auto &sib : node->parent->children) {
            if (sib.get() != node && sib->is_element() && (sib->tag == "input" || sib->tag == "textarea"))
                return;
        }
    }

    // CSS Flexbox §4: direct children of flex containers with sizing/flex/bg are blockified flex items
    bool flex_item_inline = (parent_cs.display == Display::Flex || parent_cs.display == Display::InlineFlex) &&
                            (cs.flex_grow > 0.f || cs.width_px > 0.f || cs.height_px > 0.f ||
                             (cs.background_color.a > 0.01f && node->children.empty()));
    bool maybe_inline = !has_mask_child && !flex_item_inline &&
                        ((cs.display == Display::Inline) ||
                         (cs.display == Display::InlineBlock && cs.background_color.a <= 0.f &&
                          cs.border_t <= 0.f && cs.pad_l <= 0.f));
    if (maybe_inline && !contains_block_or_form(node)) {
        ComputedStyle in_cs = cs;
        if (cs.background_color.a > 0.f) {
            in_cs.text.bgColor = cs.background_color;
            in_cs.text.padX = cs.pad_l;
            in_cs.text.padY = cs.pad_t;
        } else if (tag == "code" || tag == "kbd" || tag == "samp") {
            in_cs.text.bgColor = B.code_bg;
            in_cs.text.padX = 4.0f;
            in_cs.text.padY = 1.0f;
        }
        if (tag == "sup") in_cs.text.superscript = true;
        if (cs.mar_l >= 3.f && flow.cur_has_text)
            flow.emit_text(" ", parent_cs.text, nullptr);
        if (node->children.size() >= 6) {
            // Spec-exact sibling ComputedStyle cache (huge speedup for syntax-highlighted
            // <code> blocks with thousands of <span class="hljs-*"> tokens).
            std::unordered_map<std::string, ComputedStyle> sib_cache;
            std::string skey;
            for (auto &c : node->children) {
                DomNode *ch = c.get();
                if (ch->is_element() &&
                    (ch->attrs.empty() || (ch->attrs.size() == 1 && ch->attrs[0].first == "class")) &&
                    ch->prev_element_sibling() != nullptr && ch->next_element_sibling() != nullptr) {
                    skey.assign(ch->tag);
                    skey.push_back('\0');
                    if (!ch->attrs.empty()) skey.append(ch->attrs[0].second);
                    auto it = sib_cache.find(skey);
                    if (it != sib_cache.end()) {
                        if (B.style_cache_hits) ++(*B.style_cache_hits);
                        build_node(container, ch, in_cs, B, flow, active_link, list_depth, 0, depth + 1, &it->second);
                        continue;
                    }
                    bool shareable = false;
                    if (B.style_calls) ++(*B.style_calls);
                    auto ts0 = B.style_ms ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                    ComputedStyle ccs = compute_style(ch, in_cs, *B.sheet, B.viewport_w, B.dark, B.base_url, &shareable);
                    if (B.style_ms)
                        *B.style_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ts0).count();
                    if (shareable) {
                        auto [ins, _] = sib_cache.emplace(skey, std::move(ccs));
                        build_node(container, ch, in_cs, B, flow, active_link, list_depth, 0, depth + 1, &ins->second);
                    } else {
                        build_node(container, ch, in_cs, B, flow, active_link, list_depth, 0, depth + 1, &ccs);
                    }
                    continue;
                }
                build_node(container, ch, in_cs, B, flow, active_link, list_depth, 0, depth + 1);
            }
        } else {
            for (auto &c : node->children)
                build_node(container, c.get(), in_cs, B, flow, active_link, list_depth, 0, depth + 1);
        }
        if (cs.mar_r >= 3.f && flow.cur_has_text)
            flow.emit_text(" ", parent_cs.text, nullptr);
        return;
    }

    // Block / Flex / List / Heading / Pre / InlineBlock container
    flush_flow(container, flow, B);
    auto *parent_fl = dynamic_cast<FlexLayout *>(container->layout());
    bool parent_is_row = parent_fl && (parent_fl->direction() == FlexDirection::Row ||
                                       parent_fl->direction() == FlexDirection::RowReverse);
    if (!parent_is_row && cs.mar_t > 0.f) add_vspacer(container, (int)cs.mar_t);
    if (parent_is_row && cs.mar_l > 0.f)  add_hspacer(container, (int)cs.mar_l);

    bool is_flex = (cs.display == Display::Flex || cs.display == Display::InlineFlex);
    FlexDirection dir = is_flex ? to_nvg_dir(cs.flex_direction)
                                : (has_mask_child ? FlexDirection::Row : FlexDirection::Column);
    JustifyContent just = is_flex ? to_nvg_justify(cs.justify_content) : JustifyContent::FlexStart;
    AlignItems al = is_flex ? to_nvg_align(cs.align_items)
                            : (has_mask_child ? AlignItems::Center : AlignItems::Stretch);
    int gap = is_flex ? (int)std::lround(cs.gap) : (has_mask_child ? 4 : 0);

    // Centered container (`max-width: 800px; margin: 0 auto` or fixed-width block inside <center>)
    Widget *host = container;
    bool centered_box = !parent_is_row &&
                        ((cs.margin_auto_x &&
                          ((cs.max_width_px > 0.f && cs.max_width_px < B.viewport_w - 4.f) ||
                           (cs.width_px > 0.f && cs.width_px < B.viewport_w - 4.f))) ||
                         (parent_cs.text_align == TextAlignment::Center && cs.width_px > 0.f && cs.width_px < B.viewport_w - 4.f));
    if (centered_box) {
        host = make_block(container, nullptr, FlexDirection::Column,
                          JustifyContent::FlexStart, AlignItems::Center, 0);
        ++B.widget_count;
    }

    PageBlock *blk = make_block(host, node, dir, just, al, gap);
    apply_block_decoration(blk, cs, B);

    // Overlay container with an absolute full-bleed backdrop <img> + overlay sibling(s)
    // (e.g. X.com video poster thumbnail + centered Play button): promote the <img> into
    // `blk->m_bg_image` so overlay siblings center directly over the preview image instead
    // of being pushed off to the right edge in horizontal flex flow.
    DomNode *promoted_bg_img_child = nullptr;
    if (blk->m_bg_image_src.empty() && node->children.size() >= 2 && node->children.size() <= 8) {
        DomNode *cand_child = nullptr;
        DomNode *cand_img = nullptr;
        int other_elems = 0;
        for (const auto &c : node->children) {
            if (!c->is_element()) continue;
            DomNode *found_img = nullptr;
            if (c->tag == "img" && !c->get_attr("src").empty()) {
                found_img = c.get();
            } else if (c->children.size() == 1 && c->children[0]->is_element() &&
                       c->children[0]->tag == "img" && !c->children[0]->get_attr("src").empty()) {
                found_img = c->children[0].get();
            }
            if (found_img && !cand_child) {
                ComputedStyle ics = compute_style(c.get(), cs, *B.sheet, B.viewport_w, B.dark, B.base_url);
                bool is_abs_backdrop = (ics.position == Position::Absolute);
                if (!is_abs_backdrop && found_img != c.get()) {
                    ComputedStyle fcs = compute_style(found_img, ics, *B.sheet, B.viewport_w, B.dark, B.base_url);
                    is_abs_backdrop = (fcs.position == Position::Absolute);
                }
                if (is_abs_backdrop) {
                    cand_child = c.get();
                    cand_img = found_img;
                    continue;
                }
            }
            ++other_elems;
        }
        if (cand_child && cand_img && other_elems >= 1) {
            std::string abs_src = resolve_url(B.base_url, cand_img->get_attr("src"));
            ImageInfo info;
            if (B.view->image_resolver)
                info = B.view->image_resolver(abs_src);
            float bw = cs.width_px;
            float bh = cs.height_px;
            bool auto_aspect = false;
            if (info.w > 0.f && info.h > 0.f) {
                if (bw <= 0.f && bh <= 0.f) { bw = info.w; bh = info.h; }
                else if (bw > 0.f && bh <= 0.f) { bh = bw * (info.h / info.w); }
                else if (bh > 0.f && bw <= 0.f) { bw = bh * (info.w / info.h); }
            } else {
                auto_aspect = (bh <= 0.f);
            }
            float max_w = (B.viewport_w < 500.f)
                              ? std::max(100.f, B.viewport_w - 8.f)
                              : std::max(200.f, B.viewport_w - 32.f);
            if (cs.max_width_px > 0.f && cs.max_width_px < max_w)
                max_w = cs.max_width_px;
            if (bw <= 0.f) bw = std::min(560.f, max_w);
            if (bh <= 0.f) bh = bw * (9.f / 16.f);
            if (bw > max_w) {
                float sc = max_w / bw;
                bw *= sc;
                bh *= sc;
            }
            if (cs.max_height_px > 0.f && bh > cs.max_height_px) {
                float sc = cs.max_height_px / bh;
                bw *= sc;
                bh *= sc;
            }
            blk->m_bg_image_src = abs_src;
            blk->m_bg_image = info.id;
            blk->m_bg_cover = true;
            blk->m_bg_auto_aspect = auto_aspect;
            blk->m_clip = true;
            int iw = (int)std::lround(bw);
            int ih = (int)std::lround(bh);
            blk->set_min_size(Vector2i(std::max(blk->min_size().x(), iw), std::max(blk->min_size().y(), ih)));
            blk->set_max_size(Vector2i(iw, ih));
            promoted_bg_img_child = cand_child;
        }
    }
    if (centered_box && cs.max_width_px > 0.f && cs.width_px <= 0.f) {
        int cap_w = std::min((int)std::lround(cs.max_width_px),
                             std::max(160, (int)std::floor(B.viewport_w)));
        blk->set_min_size(Vector2i(cap_w, blk->min_size().y()));
        blk->set_max_size(Vector2i(cap_w, blk->max_size().y()));
    }
    if (is_flex && cs.flex_wrap) {
        if (auto *fl = dynamic_cast<FlexLayout *>(blk->layout()))
            fl->set_flex_wrap(FlexWrap::Wrap);
    }
    if (auto *pfl = dynamic_cast<FlexLayout *>(host->layout())) {
        float grow = cs.flex_grow;
        if (parent_is_row && grow <= 0.f &&
            (cs.width_pct >= 99.f || cs.margin_auto_r || tag == "h1" ||
             (tag == "p" && cs.width_px <= 0.f && cs.text.whiteSpace != WhiteSpace::Nowrap)))
            grow = 1.0f;
        if (grow > 0.f) {
            int basis = (parent_is_row && cs.flex_basis_zero) ? 0 : -1;
            pfl->set_flex_item(blk, FlexLayout::FlexItem(grow, 1.0f, basis));
        }
    }
    ++B.widget_count;

    // List item bullet/number prefix
    InlineFlow sub_flow;
    sub_flow.align = cs.text_align;
    sub_flow.pre = (tag == "pre" || cs.text.whiteSpace == WhiteSpace::Pre ||
                    cs.text.whiteSpace == WhiteSpace::PreWrap);
    if (tag.size() == 2 && tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '6')
        sub_flow.header_level = tag[1] - '0';

    if (tag == "li" && !cs.list_style_none) {
        if (ol_index > 0) {
            sub_flow.emit_text(std::to_string(ol_index) + ". ", cs.text, active_link);
        } else {
            sub_flow.para()->isBullet = true;
            sub_flow.para()->leftIndent = 14.0f;
        }
    }

    BuildCtx childB = B;
    if (cs.has_translate && cs.translate_x > 0.f && !cs.offscreen_hidden)
        childB.fixed_offset_x += cs.translate_x;
    float inner_w = B.viewport_w - cs.pad_l - cs.pad_r - cs.border_l - cs.border_r;
    if (cs.width_px > 0.f && cs.width_pct <= 0.f)
        inner_w = std::min(inner_w, cs.width_px - cs.pad_l - cs.pad_r);
    if (cs.max_width_px > 0.f)
        inner_w = std::min(inner_w, cs.max_width_px - cs.pad_l - cs.pad_r);
    childB.viewport_w = std::max(120.f, inner_w);

    int next_list_depth = (tag == "ul" || tag == "ol") ? list_depth + 1 : list_depth;
    if (dir == FlexDirection::Column && !is_flex) {
        if (promoted_bg_img_child) {
            std::vector<DomNode::Ptr> filtered;
            filtered.reserve(node->children.size());
            for (const auto &c : node->children)
                if (c.get() != promoted_bg_img_child) filtered.push_back(c);
            build_children_flow(blk, filtered, cs, childB, sub_flow, active_link,
                                next_list_depth, tag == "ol", depth + 1);
        } else {
            build_children_flow(blk, node->children, cs, childB, sub_flow, active_link,
                                next_list_depth, tag == "ol", depth + 1);
        }
    } else if (is_flex) {
        // Flatten `display: contents` wrappers so CSS `order` (e.g. `order-first`) applies to flex items,
        // and cache each child's ComputedStyle so build_node never recomputes it.
        bool need_flex_prescan = childB.sheet->has_contents_or_order_rules;
        if (!need_flex_prescan) {
            for (const auto &c : node->children) {
                if (c.get() == promoted_bg_img_child) continue;
                if (c->is_element()) {
                    if (const std::string *st = c->find_attr("style")) {
                        if (st->find("contents") != std::string::npos || st->find("order") != std::string::npos) {
                            need_flex_prescan = true;
                            break;
                        }
                    }
                }
            }
        }
        if (!need_flex_prescan) {
            for (auto &c : node->children) {
                if (c.get() == promoted_bg_img_child) continue;
                build_node(blk, c.get(), cs, childB, sub_flow, active_link, next_list_depth, 0, depth + 1);
            }
        } else {
            struct FlexChild { DomNode *node; int order; bool has_cs; ComputedStyle cs; };
            std::vector<FlexChild> items;
            items.reserve(node->children.size());
            bool any_ordered = false;
            std::function<void(const std::vector<DomNode::Ptr> &, int)> collect_flex =
                [&](const std::vector<DomNode::Ptr> &kids, int d) {
                    bool use_fc = (kids.size() >= 6);
                    std::unordered_map<std::string, ComputedStyle> fcache;
                    std::string fkey;
                    for (const auto &c : kids) {
                        if (c.get() == promoted_bg_img_child) continue;
                        if (c->is_element() && d < 6) {
                            ComputedStyle ccs;
                            bool hit = false;
                            bool middle_key = false;
                            if (use_fc &&
                                (c->attrs.empty() || (c->attrs.size() == 1 && c->attrs[0].first == "class")) &&
                                c->prev_element_sibling() != nullptr && c->next_element_sibling() != nullptr) {
                                middle_key = true;
                                fkey.assign(c->tag);
                                fkey.push_back('\0');
                                if (!c->attrs.empty()) fkey.append(c->attrs[0].second);
                                auto it = fcache.find(fkey);
                                if (it != fcache.end()) {
                                    if (childB.style_cache_hits) ++(*childB.style_cache_hits);
                                    ccs = it->second;
                                    hit = true;
                                }
                            }
                            if (!hit) {
                                bool shareable = false;
                                if (childB.style_calls) ++(*childB.style_calls);
                                auto ts0 = childB.style_ms ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                                ccs = compute_style(c.get(), cs, *childB.sheet, childB.viewport_w, childB.dark, childB.base_url,
                                                    middle_key ? &shareable : nullptr);
                                if (childB.style_ms)
                                    *childB.style_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ts0).count();
                                if (middle_key && shareable)
                                    fcache.emplace(fkey, ccs);
                            }
                            if (ccs.display == Display::Contents) {
                                collect_flex(c->children, d + 1);
                                continue;
                            }
                            if (ccs.flex_order != 0) any_ordered = true;
                            items.push_back(FlexChild{ c.get(), ccs.flex_order, true, std::move(ccs) });
                        } else {
                            items.push_back(FlexChild{ c.get(), 0, false, {} });
                        }
                    }
                };
            collect_flex(node->children, 0);
            if (any_ordered) {
                std::stable_sort(items.begin(), items.end(),
                                 [](const FlexChild &a, const FlexChild &b) { return a.order < b.order; });
            }
            for (const auto &it : items) {
                build_node(blk, it.node, cs, childB, sub_flow, active_link, next_list_depth, 0, depth + 1,
                           it.has_cs ? &it.cs : nullptr);
            }
        }
    } else {
        int child_ol = 0;
        for (auto &c : node->children) {
            if (c.get() == promoted_bg_img_child) continue;
            if (tag == "ol" && c->is_element() && c->tag == "li") ++child_ol;
            build_node(blk, c.get(), cs, childB, sub_flow, active_link, next_list_depth,
                       (tag == "ol" && c->is_element() && c->tag == "li") ? child_ol : 0,
                       depth + 1);
        }
    }
    B.widget_count = childB.widget_count;
    flush_flow(blk, sub_flow, B);

    if (!parent_is_row && cs.mar_b > 0.f) add_vspacer(container, (int)cs.mar_b);
    if (parent_is_row && cs.mar_r > 0.f)  add_hspacer(container, (int)cs.mar_r);
}

// Helper: estimate dimensions of a floated box (e.g. <figure> thumbnail or infobox)
static void estimate_float_box(const DomNode *el, const ComputedStyle &cs,
                               float avail_w, float &out_w, float &out_h) {
    out_w = cs.width_px;
    out_h = cs.height_px;
    std::function<void(const DomNode *, int)> find_img = [&](const DomNode *n, int d) {
        if (!n || d > 6) return;
        if (n->is_element() && n->tag == "img") {
            float iw = (float)std::atof(n->get_attr("width").c_str());
            float ih = (float)std::atof(n->get_attr("height").c_str());
            if (iw > 0.f && out_w <= 0.f) out_w = iw + 12.f;
            if (ih > 0.f && out_h <= 0.f) out_h = ih + 44.f;
            return;
        }
        for (const auto &c : n->children) find_img(c.get(), d + 1);
    };
    find_img(el, 0);
    if (out_w <= 0.f) out_w = std::min(280.f, avail_w * 0.45f);
    if (out_h <= 0.f) out_h = 260.f;
    float cap_w = std::max(160.f, avail_w * 0.54f);
    if (out_w > cap_w) {
        float sc = cap_w / out_w;
        out_w = cap_w;
        out_h *= sc;
    }
}

static bool is_heading_tag(const std::string &t) {
    return t.size() == 2 && t[0] == 'h' && t[1] >= '1' && t[1] <= '6';
}

static void build_children_flow(Widget *container, const std::vector<DomNode::Ptr> &kids,
                                const ComputedStyle &parent_cs, BuildCtx &B,
                                InlineFlow &flow, DomNode *active_link,
                                int list_depth, bool is_ol, int depth) {
    int child_ol = 0;
    const bool use_sib_cache = (kids.size() >= 6);
    std::unordered_map<std::string, ComputedStyle> sib_cache;
    std::string skey;
    for (size_t i = 0; i < kids.size(); ++i) {
        DomNode *ch = kids[i].get();
        if (is_ol && ch->is_element() && ch->tag == "li") ++child_ol;

        // Detect floated block (e.g. Wikipedia <figure typeof="mw:File/Thumb"> or infobox)
        bool has_pre_cs = false;
        const ComputedStyle *cached_cs = nullptr;
        ComputedStyle fcs;
        if (ch->is_element() && !is_ol && B.viewport_w >= 460.f &&
            (ch->tag == "figure" || ch->tag == "table" || ch->tag == "div" || ch->tag == "aside")) {
            bool maybe_float = B.sheet->has_float_rules;
            if (!maybe_float) {
                if (const std::string *st = ch->find_attr("style"))
                    maybe_float = (st->find("float") != std::string::npos || st->find("FLOAT") != std::string::npos);
            }
            if (maybe_float) {
                if (B.style_calls) ++(*B.style_calls);
                fcs = compute_style(ch, parent_cs, *B.sheet, B.viewport_w, B.dark, B.base_url);
                has_pre_cs = true;
            }
            if (has_pre_cs && !is_visually_hidden(fcs) &&
                (fcs.float_side == FloatSide::Right || fcs.float_side == FloatSide::Left)) {
                // Gather subsequent non-floated flow siblings to sit beside the float
                float fw = 0.f, fh = 0.f;
                estimate_float_box(ch, fcs, B.viewport_w, fw, fh);
                float text_col_w = std::max(180.f, B.viewport_w - fw - 20.f);

                std::vector<size_t> beside;
                float est_text_h = 0.f;
                size_t j = i + 1;
                while (j < kids.size()) {
                    DomNode *nxt = kids[j].get();
                    if (nxt->is_text()) {
                        bool all_ws = true;
                        for (char c : nxt->text) if (!std::isspace((unsigned char)c)) { all_ws = false; break; }
                        if (all_ws) { ++j; continue; }
                        break;
                    }
                    if (!nxt->is_element()) { ++j; continue; }
                    ComputedStyle ncs = compute_style(nxt, parent_cs, *B.sheet, B.viewport_w, B.dark, B.base_url);
                    if (is_visually_hidden(ncs)) { ++j; continue; }
                    if (is_heading_tag(nxt->tag) || ncs.clear_float || ncs.float_side != FloatSide::None)
                        break;
                    if (nxt->tag == "section" || nxt->tag == "table" || nxt->tag == "figure")
                        break;
                    beside.push_back(j);
                    // Estimate paragraph height in the narrowed text column
                    size_t chars = nxt->text_content().size();
                    float chars_per_line = std::max(20.f, text_col_w / (ncs.text.fontSize * 0.52f));
                    float lines = std::ceil((float)chars / chars_per_line);
                    est_text_h += lines * (ncs.text.fontSize * 1.35f) + 12.f;
                    ++j;
                    if (est_text_h >= fh * 0.85f) break;
                }

                if (!beside.empty()) {
                    flush_flow(container, flow, B);
                    if (fcs.mar_t > 0.f) add_vspacer(container, (int)fcs.mar_t);

                    PageBlock *row = make_block(container, nullptr, FlexDirection::Row,
                                                JustifyContent::FlexStart, AlignItems::FlexStart, 16);
                    auto *rfl = dynamic_cast<FlexLayout *>(row->layout());
                    ++B.widget_count;

                    auto make_text_col = [&]() {
                        PageBlock *tcol = make_block(row, nullptr, FlexDirection::Column,
                                                     JustifyContent::FlexStart, AlignItems::Stretch, 0);
                        if (rfl) rfl->set_flex_item(tcol, FlexLayout::FlexItem(1.0f));
                        BuildCtx tB = B;
                        tB.viewport_w = text_col_w;
                        InlineFlow tf;
                        tf.align = parent_cs.text_align;
                        for (size_t idx : beside)
                            build_node(tcol, kids[idx].get(), parent_cs, tB, tf, active_link, list_depth, 0, depth);
                        flush_flow(tcol, tf, tB);
                        B.widget_count = tB.widget_count;
                    };
                    auto make_float_col = [&]() {
                        PageBlock *fcol = make_block(row, nullptr, FlexDirection::Column,
                                                     JustifyContent::FlexStart, AlignItems::Stretch, 0);
                        int ifw = (int)std::lround(fw);
                        fcol->set_min_size(Vector2i(ifw, 0));
                        fcol->set_max_size(Vector2i(ifw, 0));
                        if (rfl) {
                            FlexLayout::FlexItem fi(0.f, 0.f, ifw);
                            rfl->set_flex_item(fcol, fi);
                        }
                        BuildCtx fB = B;
                        fB.viewport_w = fw;
                        InlineFlow ff;
                        ff.align = parent_cs.text_align;
                        build_node(fcol, ch, parent_cs, fB, ff, active_link, list_depth, 0, depth);
                        flush_flow(fcol, ff, fB);
                        B.widget_count = fB.widget_count;
                    };

                    if (fcs.float_side == FloatSide::Left) {
                        make_float_col();
                        make_text_col();
                    } else {
                        make_text_col();
                        make_float_col();
                    }
                    if (fcs.mar_b > 0.f) add_vspacer(container, (int)fcs.mar_b);
                    i = beside.back();
                    continue;
                }
            }
        }

        if (!has_pre_cs && use_sib_cache && ch->is_element() &&
            (ch->attrs.empty() || (ch->attrs.size() == 1 && ch->attrs[0].first == "class")) &&
            ch->prev_element_sibling() != nullptr && ch->next_element_sibling() != nullptr) {
            skey.assign(ch->tag);
            skey.push_back('\0');
            if (!ch->attrs.empty()) skey.append(ch->attrs[0].second);
            auto it = sib_cache.find(skey);
            if (it != sib_cache.end()) {
                if (B.style_cache_hits) ++(*B.style_cache_hits);
                cached_cs = &it->second;
            } else {
                bool shareable = false;
                if (B.style_calls) ++(*B.style_calls);
                auto ts0 = B.style_ms ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                fcs = compute_style(ch, parent_cs, *B.sheet, B.viewport_w, B.dark, B.base_url, &shareable);
                if (B.style_ms)
                    *B.style_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ts0).count();
                if (shareable) {
                    auto [ins, _] = sib_cache.emplace(skey, std::move(fcs));
                    cached_cs = &ins->second;
                } else {
                    has_pre_cs = true;
                }
            }
        }

        build_node(container, ch, parent_cs, B, flow, active_link, list_depth,
                   (is_ol && ch->is_element() && ch->tag == "li") ? child_ol : 0, depth,
                   cached_cs ? cached_cs : (has_pre_cs ? &fcs : nullptr));
    }
}

// ---------------------------------------------------------------------------
// PageView implementation
// ---------------------------------------------------------------------------
PageView::PageView(Widget *parent) : Widget(parent) {
    set_live(true);
}

void PageView::clear() {
    m_rebuilding = true;
    while (!m_children.empty())
        remove_child(m_children.back());
    ++g_page_layout_epoch;
    m_flow_root = nullptr;
    m_overlays.clear();
    m_doc = nullptr;
    m_pending_focus_dom = nullptr;
    m_page_bg = m_base_bg;
    m_reflow_budget = 6;
    m_rebuilding = false;
    notify_hover("");
}

void PageView::add_floating_overlay(const FloatingOverlay &ov) {
    m_overlays.push_back(ov);
    std::stable_sort(m_overlays.begin(), m_overlays.end(),
                     [](const FloatingOverlay &a, const FloatingOverlay &b) {
                         return a.z_index < b.z_index;
                     });
}

Vector2f PageView::to_viewport_coords(const Widget *w, const Vector2i &p_in_parent) const {
    Vector2i pv_pos = p_in_parent;
    if (w && w != this) {
        for (const Widget *cur = w->parent(); cur && cur != this; cur = cur->parent())
            pv_pos += cur->position();
    }
    float scroll_x = 0.0f, scroll_y = 0.0f;
    if (auto *zsp = dynamic_cast<const ZoomScrollPanel *>(parent())) {
        double z = std::max(zsp->zoom(), 0.1);
        scroll_x = (float)(-zsp->pan_offset().x() / z);
        scroll_y = (float)(-zsp->pan_offset().y() / z);
    }
    return Vector2f((float)pv_pos.x() - scroll_x, (float)pv_pos.y() - scroll_y);
}

Theme *PageView::get_ce_theme(NVGcontext *ctx, NVGcolor fg) {
    if (!ctx) return nullptr;
    auto same_col = [](NVGcolor a, NVGcolor b) {
        return std::fabs(a.r - b.r) < 1e-3f && std::fabs(a.g - b.g) < 1e-3f &&
               std::fabs(a.b - b.b) < 1e-3f;
    };
    if (!m_ce_theme || !same_col(m_ce_theme_fg, fg)) {
        m_ce_theme = new Theme(ctx);
        m_ce_theme->m_text_box_bg_top = Color(0, 0, 0, 0);
        m_ce_theme->m_text_box_bg_bot = Color(0, 0, 0, 0);
        m_ce_theme->m_text_box_focused_bg_top = Color(0, 0, 0, 0);
        m_ce_theme->m_text_box_focused_bg_bot = Color(0, 0, 0, 0);
        m_ce_theme->m_glass_border = Color(0, 0, 0, 0);
        m_ce_theme->m_border_dark = Color(0, 0, 0, 0);
        m_ce_theme->m_text_color = Color(fg.r, fg.g, fg.b, 1.0f);
        m_ce_theme->m_disabled_text_color = Color(fg.r, fg.g, fg.b, 0.45f);
        m_ce_theme_fg = fg;
    }
    return m_ce_theme.get();
}

void PageView::render(DomDocument *doc, const Stylesheet &sheet,
                      float viewport_w, bool dark_mode) {
    auto tc0 = std::chrono::steady_clock::now();
    DomNode *refocus_ce = nullptr;
    DomNode *refocus_input = nullptr;
    int refocus_cursor = -2;
    if (Screen *scr = screen()) {
        std::function<void(Widget *)> find_focused = [&](Widget *w) {
            if (refocus_ce || refocus_input || !w) return;
            if (auto *ce = dynamic_cast<ContentEditableBox *>(w)) {
                if (ce->focused() && ce->m_dom) { refocus_ce = ce->m_dom; return; }
            }
            if (auto *si = dynamic_cast<StyledInputBox *>(w)) {
                if (si->focused() && si->m_dom) {
                    refocus_input = si->m_dom;
                    refocus_cursor = si->saved_cursor_pos();
                    return;
                }
            }
            for (Widget *c : w->children()) find_focused(c);
        };
        find_focused(this);
        (void)scr;
    }
    m_rebuilding = true;
    while (!m_children.empty())
        remove_child(m_children.back());
    ++g_page_layout_epoch;
    m_flow_root = nullptr;
    m_overlays.clear();
    m_doc = doc;
    m_page_bg = m_base_bg;
    m_reflow_budget = 6;
    m_last_clear_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tc0).count();
    m_last_style_ms = 0.0;
    m_last_svg_ms = 0.0;
    m_last_style_calls = 0;
    m_last_style_cache_hits = 0;
    if (!doc || !doc->root()) { m_rebuilding = false; return; }

    int style_calls = 0;
    int style_cache_hits = 0;
    double style_ms = 0.0;
    double svg_ms = 0.0;
    BuildCtx B;
    B.view = this;
    B.doc = doc;
    B.sheet = &sheet;
    B.viewport_w = std::max(viewport_w, 320.0f);
    B.dark = dark_mode;
    B.base_url = doc->base_url();
    B.code_bg = dark_mode ? nvgRGBA(45, 55, 72, 255) : nvgRGBA(241, 245, 249, 255);
    B.hr_color = dark_mode ? nvgRGBA(71, 85, 105, 255) : nvgRGBA(203, 213, 225, 255);
    B.style_calls = &style_calls;
    B.style_cache_hits = &style_cache_hits;
    B.style_ms = &style_ms;
    B.svg_ms = &svg_ms;

    ComputedStyle root_cs;
    root_cs.text.fontSize = kBaseFontPx;
    root_cs.text.fgColor = m_text_color;
    root_cs.text.opacity = 1.0f;
    root_cs.ancestor_bloom_valid = true;
    root_cs.ancestor_class_bloom = 0;

    PageBlock *root_blk = make_block(this, doc->body(), FlexDirection::Column,
                                     JustifyContent::FlexStart, AlignItems::Stretch, 0);
    root_blk->m_bg = m_base_bg;
    m_flow_root = root_blk;

    InlineFlow flow;
    build_node(root_blk, doc->root().get(), root_cs, B, flow, nullptr, 0, 0, 0);
    flush_flow(root_blk, flow, B);

    m_last_style_calls = style_calls;
    m_last_style_cache_hits = style_cache_hits;
    m_last_style_ms = style_ms;
    m_last_svg_ms = svg_ms;
    m_page_bg = root_blk->m_bg.a > 0.f ? root_blk->m_bg : m_base_bg;

    DomNode *pending_dom = m_pending_focus_dom;
    m_pending_focus_dom = nullptr;
    if (!refocus_ce && !refocus_input && pending_dom) {
        if (pending_dom->get_attr("contenteditable") == "true")
            refocus_ce = pending_dom;
        else
            refocus_input = pending_dom;
        refocus_cursor = -2;
    }

    if (refocus_ce || refocus_input) {
        if (Screen *scr = screen()) {
            Widget *found = nullptr;
            StyledInputBox *found_si = nullptr;
            std::function<void(Widget *)> find_new_focus = [&](Widget *w) {
                if (found || !w) return;
                if (refocus_ce) {
                    if (auto *ce = dynamic_cast<ContentEditableBox *>(w)) {
                        if (ce->m_dom == refocus_ce) { found = ce; return; }
                    }
                }
                if (refocus_input) {
                    if (auto *si = dynamic_cast<StyledInputBox *>(w)) {
                        if (si->m_dom == refocus_input) { found = si; found_si = si; return; }
                    }
                }
                for (Widget *c : w->children()) find_new_focus(c);
            };
            find_new_focus(this);
            if (found) {
                scr->update_focus(found);
                if (found_si) found_si->restore_cursor_pos(refocus_cursor);
            }
        }
    }
    m_rebuilding = false;
}

bool PageView::focus_dom_node(DomNode *node) {
    if (!node) return false;
    m_pending_focus_dom = node;
    Screen *scr = screen();
    if (!scr) return false;
    Widget *found = nullptr;
    std::function<void(Widget *)> find_w = [&](Widget *w) {
        if (found || !w) return;
        if (auto *si = dynamic_cast<StyledInputBox *>(w)) {
            if (si->m_dom == node) { found = si; return; }
        }
        if (auto *ce = dynamic_cast<ContentEditableBox *>(w)) {
            if (ce->m_dom == node) { found = ce; return; }
        }
        for (Widget *c : w->children()) find_w(c);
    };
    find_w(this);
    if (found) {
        m_pending_focus_dom = nullptr;
        scr->update_focus(found);
        return true;
    }
    return false;
}

int PageView::bind_loaded_images() {
    if (!image_resolver) return 0;
    ++g_page_layout_epoch;
    int bound = 0;
    std::function<void(Widget *, int)> walk = [&](Widget *w, int depth) {
        if (depth > 96) return;
        if (auto *pt = dynamic_cast<PageText *>(w)) {
            bool dirty = false;
            for (auto &p : pt->m_doc.paragraphs) {
                if (p->isImage && p->image <= 0 && !p->image_src.empty()) {
                    ImageInfo info = image_resolver(p->image_src);
                    if (info.id > 0) {
                        p->image = info.id;
                        if (info.w > 0.f && info.h > 0.f) {
                            float max_w = std::max(200.f, (float)std::max(size().x(), 600) - 48.f);
                            if (pt->m_img_max_w > 0.f && pt->m_img_max_w < max_w)
                                max_w = pt->m_img_max_w;
                            float iw = info.w, ih = info.h;
                            if (iw > max_w) { float sc = max_w / iw; iw *= sc; ih *= sc; }
                            if (pt->m_img_max_h > 0.f && ih > pt->m_img_max_h) {
                                float sc = pt->m_img_max_h / ih;
                                iw *= sc;
                                ih *= sc;
                            }
                            p->image_w = iw;
                            p->image_h = ih;
                        }
                        dirty = true;
                        ++bound;
                    }
                }
                for (auto &r : p->runs) {
                    if (r.isImageRun && r.image <= 0 && !r.image_src.empty()) {
                        ImageInfo info = image_resolver(r.image_src);
                        if (info.id > 0) {
                            r.image = info.id;
                            if (info.w > 0.f && info.h > 0.f && r.image_w <= 0.f) {
                                r.image_w = info.w;
                                r.image_h = info.h;
                            }
                            dirty = true;
                            ++bound;
                        }
                    }
                }
            }
            if (dirty) {
                pt->m_doc.markLayoutDirty();
                pt->m_measured_w = -1;
                pt->m_natural_w = -1;
            }
        } else if (auto *pb = dynamic_cast<PageBlock *>(w)) {
            if (pb->m_bg_image <= 0 && !pb->m_bg_image_src.empty()) {
                ImageInfo info = image_resolver(pb->m_bg_image_src);
                if (info.id > 0) {
                    pb->m_bg_image = info.id;
                    if (pb->m_bg_auto_aspect && info.w > 0.f && info.h > 0.f && pb->min_size().x() > 0) {
                        int bw = pb->min_size().x();
                        int bh = std::max(60, (int)std::lround((float)bw * (info.h / info.w)));
                        pb->set_min_size(Vector2i(bw, bh));
                        pb->set_max_size(Vector2i(bw, bh));
                        pb->m_bg_auto_aspect = false;
                    }
                    ++bound;
                }
            }
        }
        for (Widget *c : w->children()) walk(c, depth + 1);
    };
    walk(this, 0);
    if (bound > 0) request_reflow();
    return bound;
}

void PageView::notify_hover(const std::string &url) {
    if (m_last_hover_url == url) return;
    m_last_hover_url = url;
    if (on_link_hover) on_link_hover(url);
}

void PageView::handle_link_click(DomNode *anchor_node, const std::string &url, bool new_tab) {
    if (anchor_node && dispatch_dom_event(anchor_node, "click"))
        return; // JS called event.preventDefault()
    if (on_link_click) on_link_click(url, new_tab);
}

bool PageView::dispatch_dom_event(DomNode *node, const std::string &type) {
    if (on_dom_event && node)
        return on_dom_event(node, type);
    return false;
}

bool PageView::dispatch_pointer_event(DomNode *node, const std::string &type,
                                      float client_x, float client_y,
                                      int button, int buttons, int detail,
                                      bool shift, bool ctrl, bool meta, bool alt) {
    if (on_pointer_event && node)
        return on_pointer_event(node, type, client_x, client_y, button, buttons, detail,
                                shift, ctrl, meta, alt);
    if (type == "click")
        return dispatch_dom_event(node, type);
    return false;
}

bool PageView::dispatch_key_event(DomNode *node, const std::string &type,
                                  const std::string &key, bool shift,
                                  bool ctrl, bool meta, bool alt) {
    if (on_key_event && node)
        return on_key_event(node, type, key, shift, ctrl, meta, alt);
    return false;
}

void PageView::submit_form(DomNode *form_node) {
    if (!form_node || !m_doc) return;
    if (dispatch_dom_event(form_node, "submit"))
        return; // JS called event.preventDefault()

    FormSubmission sub;
    std::string action = form_node->get_attr("action");
    sub.action_url = action.empty() ? m_doc->url : resolve_url(m_doc->base_url(), action);
    sub.method = form_node->get_attr("method");
    for (char &c : sub.method) c = (char)std::toupper((unsigned char)c);
    if (sub.method != "POST") sub.method = "GET";

    std::function<void(DomNode *)> gather = [&](DomNode *n) {
        for (auto &c : n->children) {
            if (!c->is_element()) continue;
            if (c->tag == "input" || c->tag == "textarea" || c->tag == "select") {
                std::string name = c->get_attr("name");
                if (!name.empty() && !c->has_attr("disabled")) {
                    std::string type = c->get_attr("type");
                    for (char &ch : type) ch = (char)std::tolower((unsigned char)ch);
                    if (type == "checkbox" || type == "radio") {
                        if (c->current_checked()) {
                            std::string v = c->current_value();
                            sub.fields.emplace_back(name, v.empty() ? "on" : v);
                        }
                    } else if (type != "submit" && type != "button" && type != "reset") {
                        sub.fields.emplace_back(name, c->current_value());
                    }
                }
            }
            gather(c.get());
        }
    };
    gather(form_node);

    if (on_form_submit) on_form_submit(sub);
}

void PageView::notify_context_menu(const ContextHit &hit) {
    if (on_context_menu) on_context_menu(hit);
}

void PageView::request_reflow() {
    if (m_size.x() != m_reflow_last_w) {
        m_reflow_last_w = m_size.x();
        m_reflow_budget = 6;
    }
    if (m_reflow_budget <= 0) return;
    --m_reflow_budget;
    m_reflow_pending = true;
    if (Screen *s = screen()) s->redraw();
}

bool PageView::mouse_enter_event(const Vector2i &p, bool enter) {
    if (!enter) notify_hover("");
    return Widget::mouse_enter_event(p, enter);
}

bool PageView::mouse_motion_event(const Vector2i &p, const Vector2i &rel,
                                  int button, int modifiers) {
    Vector2i local = p - m_pos;
    Vector2i prev_local = local - rel;
    bool handled = false;
    bool hit_overlay = false;
    for (auto it = m_overlays.rbegin(); it != m_overlays.rend(); ++it) {
        Widget *w = it->widget;
        if (!w || !w->visible()) continue;
        bool contained = !hit_overlay && w->contains(local);
        bool prev_contained = w->contains(prev_local);
        if (contained != prev_contained)
            w->mouse_enter_event(local, contained);
        if (contained || prev_contained)
            handled |= w->mouse_motion_event(local, rel, button, modifiers);
        if (contained) hit_overlay = true;
    }
    if (m_flow_root && m_flow_root->visible()) {
        bool contained = !hit_overlay && m_flow_root->contains(local);
        bool prev_contained = m_flow_root->contains(prev_local);
        if (contained != prev_contained)
            m_flow_root->mouse_enter_event(local, contained);
        if (contained || prev_contained)
            handled |= m_flow_root->mouse_motion_event(local, rel, button, modifiers);
    }
    return handled || hit_overlay;
}

bool PageView::mouse_button_event(const Vector2i &p, int button, bool down, int mods) {
    Vector2i local = p - m_pos;
    // Hit-test floating overlays first (topmost z-index first)
    for (auto it = m_overlays.rbegin(); it != m_overlays.rend(); ++it) {
        Widget *ov = it->widget;
        if (ov && ov->visible() && ov->contains(local)) {
            ov->mouse_button_event(local, button, down, mods);
            return true;
        }
    }
    if (m_flow_root && m_flow_root->visible() && m_flow_root->contains(local)) {
        if (m_flow_root->mouse_button_event(local, button, down, mods))
            return true;
    }
    if (down && button == GLFW_MOUSE_BUTTON_RIGHT) {
        ContextHit hit;
        Vector2i logical_abs = (parent() ? parent()->absolute_position() : Vector2i(0, 0)) + p;
        hit.screen_pos = visual_screen_pos(this, logical_abs);
        notify_context_menu(hit);
        return true;
    }
    if (down && button == GLFW_MOUSE_BUTTON_LEFT) {
        if (Screen *s = screen()) s->update_focus(nullptr);
        if (m_doc && m_doc->body()) {
            Vector2f vp = to_viewport_coords(this, local);
            bool shift = (mods & GLFW_MOD_SHIFT) != 0;
            bool ctrl  = (mods & GLFW_MOD_CONTROL) != 0;
            bool meta  = (mods & GLFW_MOD_SUPER) != 0;
            bool alt   = (mods & GLFW_MOD_ALT) != 0;
            dispatch_pointer_event(m_doc->body(), "pointerdown", vp.x(), vp.y(),
                                   0, 1, 1, shift, ctrl, meta, alt);
            dispatch_pointer_event(m_doc->body(), "mousedown", vp.x(), vp.y(),
                                   0, 1, 1, shift, ctrl, meta, alt);
        }
        return true; // consume so ancestor tab container doesn't grab focus ring
    }
    return false;
}

void PageView::position_overlays(NVGcontext *ctx) {
    if (m_overlays.empty()) return;
    float scroll_x = 0.0f, scroll_y = 0.0f;
    float view_w = (float)std::max(m_size.x(), 320);
    float view_h = (float)std::max(m_size.y(), 240);
    if (auto *zsp = dynamic_cast<const ZoomScrollPanel *>(parent())) {
        double z = std::max(zsp->zoom(), 0.1);
        scroll_x = (float)(-zsp->pan_offset().x() / z);
        scroll_y = (float)(-zsp->pan_offset().y() / z);
        view_w = (float)(zsp->width() / z);
        view_h = (float)(zsp->height() / z);
    }
    int max_ow = std::max(160, (int)std::floor(view_w) - 16);
    int max_oh = std::max(60, (int)std::floor(view_h) - 16);

    for (auto &ov : m_overlays) {
        if (!ov.widget) continue;
        if (ov.full_viewport) {
            ov.widget->set_size(Vector2i(std::max(32, (int)std::ceil(view_w)),
                                         std::max(20, (int)std::ceil(view_h))));
            if (ctx) ov.widget->perform_layout(ctx);
            ov.widget->set_position(Vector2i((int)std::lround(scroll_x),
                                             (int)std::lround(scroll_y)));
            continue;
        }
        if (ctx) {
            if (ov.full_height) {
                int max_dw = std::max(160, (int)std::floor(view_w) - 48);
                int ow = ov.explicit_w > 40.f
                    ? std::clamp((int)std::lround(ov.explicit_w), 160, max_dw)
                    : std::clamp(ov.widget->preferred_size_for_width(ctx, max_dw).x(), 160, max_dw);
                int oh = std::max(120, (int)std::floor(view_h));
                ov.widget->set_size(Vector2i(ow, oh));
                ov.widget->perform_layout(ctx);
            } else {
                int target_max_w = (ov.explicit_w > 40.f)
                    ? std::min(max_ow, (int)std::lround(ov.explicit_w))
                    : max_ow;
                Vector2i pref = ov.widget->preferred_size_for_width(ctx, target_max_w);
                int ow = ov.fixed_width ? target_max_w : std::clamp(pref.x(), 32, target_max_w);
                int oh = std::clamp(pref.y(), 20, max_oh);
                ov.widget->set_size(Vector2i(ow, oh));
                ov.widget->perform_layout(ctx);
                Vector2i pref2 = ov.widget->preferred_size_for_width(ctx, ow);
                if (pref2.y() > oh && pref2.y() <= max_oh) {
                    oh = pref2.y();
                    ov.widget->set_size(Vector2i(ow, oh));
                    ov.widget->perform_layout(ctx);
                }
            }
        }
        float ow = (float)std::max(ov.widget->size().x(), 32);
        float oh = (float)std::max(ov.widget->size().y(), 20);
        float fx = 0.0f, fy = 0.0f;
        if (ov.has_x) fx = ov.x;
        else if (ov.has_right) fx = view_w - ov.right - ow;
        else fx = (view_w - ow) * 0.5f;

        if (ov.has_y) fy = ov.y;
        else if (ov.has_bottom) fy = view_h - ov.bottom - oh;
        else fy = (view_h - oh) * 0.5f;

        if (!ov.full_height) {
            fx = std::clamp(fx, 6.0f, std::max(6.0f, view_w - ow - 6.0f));
            fy = std::clamp(fy, 6.0f, std::max(6.0f, view_h - oh - 6.0f));
        }

        ov.widget->set_position(Vector2i((int)std::lround(scroll_x + fx),
                                         (int)std::lround(scroll_y + fy)));
    }
}

void PageView::sync_layout_rects() {
    if (!m_doc || !m_doc->root()) return;
    float scroll_x = 0.0f, scroll_y = 0.0f;
    if (auto *zsp = dynamic_cast<const ZoomScrollPanel *>(parent())) {
        double z = std::max(zsp->zoom(), 0.1);
        scroll_x = (float)(-zsp->pan_offset().x() / z);
        scroll_y = (float)(-zsp->pan_offset().y() / z);
    }

    static const bool kDbgLayout = (std::getenv("FT_DEBUG_LAYOUT") != nullptr);
    if (kDbgLayout) {
        fprintf(stderr, "[LAYOUT] PageView pos=(%d,%d) size=%dx%d scroll=(%.1f,%.1f)\n",
                m_pos.x(), m_pos.y(), m_size.x(), m_size.y(), scroll_x, scroll_y);
    }

    // Track whether any rendered node's size changed (triggers deferred ResizeObserver)
    bool any_size_changed = false;
    std::function<void(Widget *, int, int, int)> walk = [&](Widget *w, int ox, int oy, int d) {
        if (!w || !w->visible()) return;
        int wx = ox + w->position().x();
        int wy = oy + w->position().y();
        DomNode *dom = nullptr;
        if (auto *pb = dynamic_cast<PageBlock *>(w)) dom = pb->m_dom;
        else if (auto *ce = dynamic_cast<ContentEditableBox *>(w)) dom = ce->m_dom;
        if (kDbgLayout && d <= 10) {
            fprintf(stderr, "%*s[w] pos=(%d,%d) abs=(%d,%d) sz=%dx%d dom=%s.%s\n",
                    d * 2, "", w->position().x(), w->position().y(), wx, wy,
                    w->size().x(), w->size().y(),
                    dom ? dom->tag.c_str() : "-",
                    dom ? dom->get_attr("class").c_str() : "");
        }
        if (dom) {
            float nx = (float)wx - scroll_x;
            float ny = (float)wy - scroll_y;
            float nw = (float)w->size().x();
            float nh = (float)w->size().y();
            if (!dom->has_layout_rect) {
                if (nw > 0.f && nh > 0.f) any_size_changed = true;
            } else if (std::fabs(dom->layout_w - nw) > 0.5f || std::fabs(dom->layout_h - nh) > 0.5f) {
                any_size_changed = true;
            }
            dom->layout_x = nx;
            dom->layout_y = ny;
            dom->layout_w = nw;
            dom->layout_h = nh;
            dom->has_layout_rect = true;
        }
        for (Widget *c : w->children())
            walk(c, wx, wy, d + 1);
    };
    if (m_flow_root) walk(m_flow_root, 0, 0, 0);
    for (const auto &ov : m_overlays)
        if (ov.widget) walk(ov.widget, 0, 0, 0);

    if (any_size_changed && on_layout_rects_updated)
        on_layout_rects_updated();
}

void PageView::perform_layout(NVGcontext *ctx) {
    if (m_flow_root) {
        m_flow_root->set_position(Vector2i(0, 0));
        m_flow_root->set_size(m_size);
        m_flow_root->perform_layout(ctx);
    }
    position_overlays(ctx);
    sync_layout_rects();
    ++g_page_layout_epoch;
}

Vector2i PageView::preferred_size(NVGcontext *ctx) const {
    return preferred_size_for_width(ctx, m_size.x());
}

Vector2i PageView::preferred_size_for_width(NVGcontext *ctx, int avail_w) const {
    if (!m_flow_root) return Vector2i(0, 0);
    Vector2i p = (avail_w > 0)
        ? m_flow_root->preferred_size_for_width(ctx, avail_w)
        : m_flow_root->preferred_size(ctx);
    p.x() = 0; // width comes from viewport
    return p;
}

void PageView::draw(NVGcontext *ctx) {
    if (m_reflow_pending) {
        m_reflow_pending = false;
        if (Screen *s = screen()) s->perform_layout();
    }
    if (!m_overlays.empty())
        position_overlays(nullptr); // keep fixed overlays pinned to current scroll offset

    if (m_page_bg.a > 0.f) {
        nvgBeginPath(ctx);
        nvgRect(ctx, (float)m_pos.x(), (float)m_pos.y(),
                (float)m_size.x(), (float)m_size.y());
        nvgFillColor(ctx, m_page_bg);
        nvgFill(ctx);
    }

    // Compute visible vertical band for viewport culling
    bool cull = false;
    int vis_y0 = 0, vis_y1 = m_size.y();
    if (auto *zsp = dynamic_cast<const ZoomScrollPanel *>(parent())) {
        double z = std::max(zsp->zoom(), 0.1);
        double py = zsp->pan_offset().y();
        vis_y0 = (int)std::floor((-py) / z) - 200;
        vis_y1 = (int)std::ceil((zsp->height() - py) / z) + 200;
        cull = true;
    }

    nvgSave(ctx);
    nvgTranslate(ctx, (float)m_pos.x(), (float)m_pos.y());
    if (m_flow_root && m_flow_root->visible()) {
        if (auto *pb = dynamic_cast<PageBlock *>(m_flow_root))
            pb->draw_culled(ctx, vis_y0, vis_y1, cull);
        else
            m_flow_root->draw(ctx);
    }
    // Paint floating overlays on top in ascending z-index order
    for (const auto &ov : m_overlays) {
        if (!ov.widget || !ov.widget->visible()) continue;
        ov.widget->draw(ctx);
    }
    nvgRestore(ctx);
}

std::string PageView::debug_summary() const {
    std::ostringstream out;
    std::function<void(const Widget *, int)> walk = [&](const Widget *w, int d) {
        if (auto *pt = dynamic_cast<const PageText *>(w)) {
            std::string txt;
            for (const auto &p : pt->m_doc.paragraphs) {
                if (!txt.empty()) txt += " | ";
                txt += p->plain_text();
                if (txt.size() > 80) break;
            }
            out << std::string((size_t)d * 2, ' ') << "Text("
                << w->position().x() << "," << w->position().y() << " "
                << w->size().x() << "x" << w->size().y() << "): "
                << txt.substr(0, 80) << "\n";
        } else if (auto *btn = dynamic_cast<const Button *>(w)) {
            out << std::string((size_t)d * 2, ' ') << "Button: " << btn->caption() << "\n";
        } else if (auto *tb = dynamic_cast<const TextBox *>(w)) {
            out << std::string((size_t)d * 2, ' ') << "Input: " << tb->value() << "\n";
        }
        for (const Widget *c : w->children()) walk(c, d + 1);
    };
    walk(this, 0);
    return out.str();
}

} // namespace ft
