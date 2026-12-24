/*
 * nmail/html_widgets.cpp — HtmlText & HtmlBlock layout/draw/hit-testing,
 * debug draw tracing, and secure URL launching.
 */
#include "html_internal.h"

#include <errno.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#else
#include <fcntl.h> // open() for /dev/null redirect in open_url_secure child
#include <unistd.h>
#include <sys/wait.h>
#endif

namespace nmail_html {

#ifdef DEBUG
/* NMAIL_DEBUG_DRAW=1: trace widget draw positions + the active NVG
 * transform, to catch content painting in the wrong coordinate space. */
bool debug_draw() {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("NMAIL_DEBUG_DRAW");
        v = (e && e[0] == '1') ? 1 : 0;
    }
    return v == 1;
}

void trace_draw(const char *what, const Widget *w, const char *text) {
    if (!debug_draw()) return;
    NVGcontext *ctx = nullptr;
    if (const Screen *s = w->screen()) ctx = s->nvg_context();
    float xf[6] = {0};
    int depth = -1, recording = -1;
    if (ctx) {
        nvgCurrentTransform(ctx, xf);
        depth = nvgStateDepth(ctx);
        recording = nvgIsRecordingDisplayList(ctx) ? 1 : 0;
    }
    fprintf(stderr, "[trace] %s %p pos=(%d,%d) size=(%d,%d) "
            "xform=[%.2f %.2f %.2f %.2f %.1f %.1f] depth=%d rec=%d",
            what, (const void *)w, w->position().x(), w->position().y(),
            w->size().x(), w->size().y(),
            xf[0], xf[1], xf[2], xf[3], xf[4], xf[5], depth, recording);
    const Widget *p = w->parent();
    for (int i = 0; p && i < 8; ++i, p = p->parent())
        fprintf(stderr, " <- %s(%d,%d)%s%s", typeid(*p).name(),
                p->position().x(), p->position().y(),
                p->cached() ? ":CACHED" : "",
                p->live() ? ":live" : "");
    if (!p) fprintf(stderr, " <- ROOT(null)");
    if (text) fprintf(stderr, " text=\"%.30s\"", text);
    fprintf(stderr, "\n");
}
#endif

// ---------------------------------------------------------------------------
// Secure URL validation & platform launcher
// ---------------------------------------------------------------------------
static std::string url_decode(const std::string &s) {
    std::string out; out.reserve(s.size());
    for (size_t i=0;i<s.size();++i) {
        if (s[i]=='%' && i+2<s.size() && std::isxdigit((unsigned char)s[i+1]) && std::isxdigit((unsigned char)s[i+2])) {
            auto hv=[](char c){return (c<='9')?c-'0':(std::tolower((unsigned char)c)-'a'+10);};
            out += (char)((hv(s[i+1])<<4)|hv(s[i+2])); i+=2;
        } else out += s[i];
    }
    return out;
}

static bool is_allowed_url(const std::string &raw, std::string &normalized) {
    std::string s = trim(raw);
    if (s.empty() || s.size() > 4096) return false;
    for (unsigned char c : s) if (c < 0x20 || c == 0x7f) return false;
    std::string lower = trim_lower(url_decode(s));
    if (lower.rfind("javascript:", 0) == 0 || lower.rfind("data:", 0) == 0 || lower.rfind("vbscript:", 0) == 0) return false;
    if (lower.rfind("https://", 0) == 0 || lower.rfind("http://", 0) == 0) { normalized = s; return true; }
    if (lower.rfind("mailto:", 0) == 0) { normalized = s; return true; }
    return false;
}

static bool open_url_secure(const std::string &raw) {
    std::string url;
    if (!is_allowed_url(raw, url)) return false;
#if defined(_WIN32)
    return (int)(intptr_t)ShellExecuteA(NULL, "open", url.c_str(), NULL, NULL, SW_SHOWNORMAL) > 32;
#else
    /* Double fork: the intermediate child exits at once and is reaped
     * here, the grandchild (the browser launcher) is re-parented to init.
     * Without this every clicked link leaves a zombie behind. */
    pid_t pid = fork();
    if (pid == 0) {
        if (fork() != 0)
            _exit(0);
        setsid();
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); if (fd > 2) close(fd); }
#if defined(__APPLE__)
        execlp("open", "open", url.c_str(), (char*)nullptr);
#else
        execlp("xdg-open", "xdg-open", url.c_str(), (char*)nullptr);
        execlp("gio", "gio", "open", url.c_str(), (char*)nullptr);
        execlp("sensible-browser", "sensible-browser", url.c_str(), (char*)nullptr);
        execlp("x-www-browser", "x-www-browser", url.c_str(), (char*)nullptr);
#endif
        _exit(127);
    }
    if (pid > 0) {
        int st;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
#if NMAIL_IMAP_DEBUG
        fprintf(stderr, "[nmail] open_url_secure: url=%s\n", url.c_str());
#endif
        return true;
    }
    return false;
#endif
}

/* Width `w`'s parent lays its children out in: the parent's width minus
 * its FlexLayout margin and padding.  0 before the first layout. */
static int parent_content_width(const Widget *w) {
    const Widget *p = w->parent();
    if (!p || p->size().x() <= 0)
        return 0;
    int cw = p->size().x();
    if (auto *fl = dynamic_cast<const FlexLayout *>(p->layout()))
        cw -= 2 * fl->margin() + fl->padding_x() + fl->padding_right();
    return std::max(cw, 1);
}

/* Press and release can both try to open the same address: the leaf
 * gets the release, then the block under the pointer does too. */
static bool follow_link(Widget *from, const std::string &url) {
    if (url.empty()) return false;
    HtmlDocument *hd = nullptr;
    for (Widget *pp = from; pp && !hd; pp = pp->parent())
        hd = dynamic_cast<HtmlDocument *>(pp);
    static double last_t = -1.0;
    static std::string last_u;
    static const HtmlDocument *last_doc = nullptr;
    double now = glfwGetTime();
    if (last_t >= 0.0 && url == last_u && hd == last_doc && now - last_t < 0.05)
        return true;
    last_t = now;
    last_u = url;
    last_doc = hd;
    if (hd && hd->notify_link_click(url)) return true;
    std::string n;
    if (is_allowed_url(url, n)) {
        open_url_secure(n);
        return true;
    }
    return false;
}

static int min_content_width(const Widget *w, NVGcontext *ctx, int depth = 0) {
    if (!w->visible() || depth > 64)
        return 0;
    if (auto *ht = dynamic_cast<const HtmlText *>(w))
        return const_cast<HtmlText *>(ht)->min_content_width(ctx);
    if (w->min_size().x() > 0 && w->min_size().x() == w->max_size().x())
        return w->min_size().x();
    auto *fl = dynamic_cast<const FlexLayout *>(w->layout());
    const bool row = fl && (fl->direction() == FlexDirection::Row ||
                            fl->direction() == FlexDirection::RowReverse);
    int inner = 0, n = 0;
    for (const Widget *c : w->children()) {
        if (!c->visible())
            continue;
        int cw = min_content_width(c, ctx, depth + 1);
        inner = row ? inner + cw : std::max(inner, cw);
        ++n;
    }
    if (fl) {
        if (row && n > 1)
            inner += fl->gap() * (n - 1);
        inner += 2 * fl->margin() + fl->padding_x() + fl->padding_right();
    }
    return std::max(inner, w->min_size().x());
}

static std::string ancestor_block_link(const Widget *from) {
    for (const Widget *w = from; w; w = w->parent()) {
        if (dynamic_cast<const HtmlDocument *>(w))
            break;
        if (auto *b = dynamic_cast<const HtmlBlock *>(w))
            if (!b->m_link_url.empty())
                return b->m_link_url;
    }
    return {};
}

// ---------------------------------------------------------------------------
// HtmlText: layout, measure, draw, hit-testing, and mouse events
// ---------------------------------------------------------------------------
HtmlText::HtmlText(Widget *parent, Document &&doc, NVGcolor bg)
    : Widget(parent), m_doc(std::move(doc)), m_bg(bg) {
    set_live(true);
}

int HtmlText::min_content_width(NVGcontext *ctx) {
    if (m_min_w < 0 && ctx)
        m_min_w = (int)std::ceil(m_doc.measure_min_content_width(ctx));
    return std::max(m_min_w, 0);
}

Vector2i HtmlText::preferred_size(NVGcontext *ctx) const {
    return preferred_size_for_width(ctx, parent_content_width(this));
}

Vector2i HtmlText::preferred_size_for_width(NVGcontext *ctx, int avail_w) const {
    int cap = avail_w > 10 ? avail_w : 600;
    HtmlText *self = const_cast<HtmlText *>(this);
    if (self->m_natural_w < 0) {
        int n = ctx ? (int)std::ceil(self->m_doc.measure_natural_width(ctx)) : 0;
        if (n > 0)
            n += 4;
        self->m_natural_w = std::max(n, 1);
    }
    bool stretch_col = false;
    if (parent()) {
        if (auto *fl = dynamic_cast<const FlexLayout *>(parent()->layout())) {
            FlexDirection d = fl->direction();
            stretch_col = (d == FlexDirection::Column ||
                           d == FlexDirection::ColumnReverse) &&
                          fl->align_items() == AlignItems::Stretch;
        }
    }
    int w = (stretch_col && avail_w > 10)
                ? cap
                : std::min(std::max(self->m_natural_w, 10), cap);
    self->measure(ctx, w);
    return Vector2i(std::min(self->m_natural_w, cap),
                    std::max(m_measured_h, 1));
}

void HtmlText::measure(NVGcontext *ctx, int w) {
    w = std::max(w, 10);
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

void HtmlText::draw(NVGcontext *ctx) {
    if (nvgIsRecordingDisplayList(ctx))
        return;
    float x = (float)m_pos.x(), y = (float)m_pos.y();
    if (debug_draw()) {
        std::string t;
        for (const auto &p : m_doc.paragraphs) { t += p->plain_text(); if (t.size() > 30) break; }
        trace_draw("HtmlText", this, t.substr(0, 30).c_str());
    }
    if (m_bg.a > 0.0f) {
        nvgBeginPath(ctx);
        nvgRect(ctx, x, y, (float)m_size.x(), (float)m_size.y());
        nvgFillColor(ctx, m_bg);
        nvgFill(ctx);
    }
    int w = std::max(m_size.x(), 10);
    if (w != m_measured_w || m_doc.layoutDirty() || m_doc.m_rich_layout.empty()) {
        /* Measure/reflow at logical 1.0 scale even when drawn under a
         * ZoomScrollPanel transform, so text wrap never depends on zoom. */
        nvgSave(ctx);
        nvgResetTransform(ctx);
        measure(ctx, w);
        nvgRestore(ctx);
    }
    m_doc.contentWidth = (float)w;
    m_doc.draw(ctx, x, y);
    draw_selection(ctx);
    if (m_have_caret && editing() && focused()) {
        Document::CaretInfo info = m_doc.richCaretInfo(ctx, m_caret_para, m_caret_col);
        if (info.valid) {
            float cx = info.x;
            float y0 = info.y_top;
            float y1 = std::max(info.y_bottom, info.y_top + 12.f);
            nvgBeginPath(ctx);
            nvgRect(ctx, cx, y0, 1.5f, y1 - y0);
            nvgFillColor(ctx, nvgRGBA(80, 140, 255, 255));
            nvgFill(ctx);
        }
    }
    int h = (int)std::ceil(m_doc.last_drawn_height);
    if (w != m_measured_w || h != m_measured_h) {
        m_measured_w = w;
        m_measured_h = h;
        for (Widget *p = parent(); p; p = p->parent())
            if (auto *hd = dynamic_cast<HtmlDocument *>(p)) {
                hd->request_reflow();
                break;
            }
    }
}

std::string HtmlText::hit_url(const Vector2i &p) const {
    if (m_doc.m_rich_layout.empty()) return "";
    float x = (float)p.x() - (float)m_pos.x() + m_doc.m_layout_origin_x;
    float y = (float)p.y() - (float)m_pos.y() + m_doc.m_layout_origin_y;
    const Document::RichLine *found = nullptr;
    for (auto &rl : m_doc.m_rich_layout) {
        if (y >= rl.y_top - 2 && y < rl.y_bottom + 2) { found = &rl; break; }
    }
    if (!found) return "";
    for (auto &w : found->words) {
        if (!w.linkUrl.empty() && x >= w.x - 2 && x < w.x + w.advance + 2)
            return w.linkUrl;
    }
    return "";
}

void HtmlText::notify_hover(const std::string &url) {
    for (Widget *pp = parent(); pp; pp = pp->parent())
        if (auto *hd = dynamic_cast<HtmlDocument *>(pp)) { hd->set_hover_url(url); break; }
}

bool HtmlText::mouse_motion_event(const Vector2i &p, const Vector2i &rel, int b, int m) {
    if (editing()) {
        set_cursor(Cursor::IBeam);
        return true;
    }
    std::string url = hit_url(p);
    m_hover_url = url;
    bool is_link = !url.empty();
    set_cursor(is_link ? Cursor::Hand : Cursor::IBeam);
    notify_hover(url);
    bool handled = Widget::mouse_motion_event(p, rel, b, m);
    return is_link || handled;
}

bool HtmlText::mouse_enter_event(const Vector2i &p, bool enter) {
    if (editing()) {
        set_cursor(enter ? Cursor::IBeam : Cursor::Arrow);
        return Widget::mouse_enter_event(p, enter);
    }
    if (!enter) {
        set_cursor(Cursor::Arrow);
        m_hover_url.clear();
        notify_hover("");
    } else {
        std::string u = hit_url(p);
        m_hover_url = u;
        set_cursor(!u.empty() ? Cursor::Hand : Cursor::IBeam);
        notify_hover(u);
    }
    return Widget::mouse_enter_event(p, enter);
}

bool HtmlText::mouse_button_event(const Vector2i &p, int button, bool down, int mods) {
    if (button != GLFW_MOUSE_BUTTON_1)
        return Widget::mouse_button_event(p, button, down, mods);
    HtmlDocument *hd = owner();
    if (!hd) return Widget::mouse_button_event(p, button, down, mods);
    if (down) {
        request_focus();
        NVGcontext *ctx = screen() ? screen()->nvg_context() : nullptr;
        size_t para = 0, col = 0;
        if (ctx) {
            ensure_layout(ctx);
            std::pair<size_t, size_t> hit =
                m_doc.richHitTest(ctx, (float)p.x(), (float)p.y());
            para = hit.first;
            col = hit.second;
        }
        double now = glfwGetTime();
        bool near = std::abs(p.x() - m_down_pt.x()) +
                    std::abs(p.y() - m_down_pt.y()) <= 6;
        bool shift = (mods & GLFW_MOD_SHIFT) != 0;
        if (!shift && m_last_click >= 0.0 && now - m_last_click < 0.4 && near) {
            if (m_clicks < 3) ++m_clicks;
        } else {
            m_clicks = 1;
        }
        m_last_click = now;
        m_down_pt = p;
        m_press_dragged = false;
        m_press_travel = 0;
        m_press_shift = shift;
        m_press_url.clear();
        if (!editing() && !shift && m_clicks <= 1) {
            m_press_url = hit_url(p);
            if (m_press_url.empty())
                m_press_url = ancestor_block_link(this);
        }
        if (shift || m_clicks <= 1)
            place_caret(para, col, shift);
        else if (m_clicks == 2)
            hd->select_word_at(this, para, col);
        else
            hd->select_paragraph_at(this, para);
        after_move();
        return true;
    }
    if (editing() || m_press_shift || m_press_dragged || m_clicks > 1 ||
        hd->has_text_selection())
        return true;
    if (follow_link(this, m_press_url))
        return true;
    return false;
}

// ---------------------------------------------------------------------------
// HtmlBlock: container box widget
// ---------------------------------------------------------------------------
HtmlBlock::HtmlBlock(Widget *parent) : Widget(parent) { set_live(true); }

Vector2i HtmlBlock::preferred_size(NVGcontext *ctx) const {
    return preferred_size_for_width(ctx, parent_content_width(this));
}

Vector2i HtmlBlock::preferred_size_for_width(NVGcontext *ctx, int avail_w) const {
    int eff_w = avail_w;
    if (m_max_size.x() > 0) {
        int mw = m_max_size.x();
        if (avail_w > 0 && m_max_size.x() != m_min_size.x())
            mw = std::min(mw, avail_w);
        eff_w = mw;
    }
    if (m_soft_min_w > 0) {
        int avail = avail_w > 0 ? avail_w : m_soft_min_w;
        int sw = std::max(std::min(m_soft_min_w, avail),
                          min_content_width(this, ctx));
        eff_w = (eff_w > 0) ? std::min(eff_w, sw) : sw;
    }
    if (m_min_size.x() > 0 && m_min_size.x() == m_max_size.x())
        eff_w = m_min_size.x();

    Vector2i p = (eff_w > 0)
        ? Widget::preferred_size_for_width(ctx, eff_w)
        : Widget::preferred_size(ctx);
    if (m_max_size.x() > 0) {
        p.x() = m_max_size.x();
        if (avail_w > 0 && m_max_size.x() != m_min_size.x())
            p.x() = std::min(p.x(), avail_w);
    }
    if (m_soft_min_w > 0) {
        int avail = avail_w > 0 ? avail_w : m_soft_min_w;
        p.x() = std::max(std::min(m_soft_min_w, avail),
                         min_content_width(this, ctx));
    }
    return p;
}

void HtmlBlock::notify_hover_block(const std::string &url) {
    for (Widget *pp = parent(); pp; pp = pp->parent())
        if (auto *hd = dynamic_cast<HtmlDocument *>(pp)) { hd->set_hover_url(url); break; }
}

bool HtmlBlock::mouse_motion_event(const Vector2i &p, const Vector2i &, int, int) {
    if (!m_link_url.empty()) { set_cursor(Cursor::Hand); notify_hover_block(m_link_url); }
    else { set_cursor(Cursor::Arrow); notify_hover_block(""); }
    return Widget::mouse_motion_event(p, Vector2i(0, 0), 0, 0);
}

bool HtmlBlock::mouse_enter_event(const Vector2i &, bool enter) {
    if (!m_link_url.empty()) {
        set_cursor(enter ? Cursor::Hand : Cursor::Arrow);
        notify_hover_block(enter ? m_link_url : "");
    } else {
        set_cursor(Cursor::Arrow);
        notify_hover_block("");
    }
    return Widget::mouse_enter_event(Vector2i(0, 0), enter);
}

bool HtmlBlock::mouse_button_event(const Vector2i &p, int button, bool down, int mods) {
    for (auto it = m_children.rbegin(); it != m_children.rend(); ++it) {
        Widget *child = *it;
        if (child->visible() && child->contains(p - m_pos)) {
            if (child->mouse_button_event(p - m_pos, button, down, mods)) return true;
        }
    }
    if (!m_link_url.empty() && button == GLFW_MOUSE_BUTTON_1 && !down) {
        if (follow_link(this, m_link_url)) return true;
    }
    return false;
}

void HtmlBlock::draw(NVGcontext *ctx) {
    draw_culled(ctx, 0, 0, false);
}

void HtmlBlock::draw_culled(NVGcontext *ctx, int vis_y0, int vis_y1, bool cull) {
    if (nvgIsRecordingDisplayList(ctx))
        return;
    if (cull && m_size.y() > 0 &&
        (m_pos.y() + m_size.y() < vis_y0 || m_pos.y() > vis_y1))
        return;
    trace_draw("HtmlBlock", this);
    /* Only clip (overflow:hidden) needs an nvgSave slot. Pure layout
     * shifts translate +m_pos before children and -m_pos after, so
     * deeply nested email tables never exhaust NVG_MAX_STATES. */
    const bool shifted = m_pos.x() != 0 || m_pos.y() != 0;
    const bool clip = m_clip && m_size.x() > 0 && m_size.y() > 0;
    if (clip) {
        int depth0 = nvgStateDepth(ctx);
        nvgSave(ctx);
        if (nvgStateDepth(ctx) <= depth0)
            return;
    }
    bool bg_image_pending = m_bg_image <= 0 && !m_bg_image_src.empty();
    if (m_bg.a > 0.0f || m_bg_image > 0 || bg_image_pending) {
        float x = (float)m_pos.x(), y = (float)m_pos.y();
        float w = (float)m_size.x(), h = (float)m_size.y();
        float rad = m_radius;
        if (rad > 0.5f)
            rad = std::min(rad, std::min(w, h) * 0.5f);
        if (m_bg.a > 0.0f) {
            nvgBeginPath(ctx);
            if (rad > 0.5f)
                nvgRoundedRect(ctx, x, y, w, h, rad);
            else
                nvgRect(ctx, x, y, w, h);
            nvgFillColor(ctx, m_bg);
            nvgFill(ctx);
        }
        if (m_bg_image > 0 && w > 0.0f && h > 0.0f) {
            float iw = m_bg_image_w > 0.0f ? m_bg_image_w : w;
            float ih = m_bg_image_h > 0.0f ? m_bg_image_h : h;
            float scale = std::max(w / iw, h / ih);
            float dw = iw * scale, dh = ih * scale;
            float ox = x + (w - dw) * 0.5f;
            float oy = y + (h - dh) * 0.5f;
            NVGpaint paint = nvgImagePattern(ctx, ox, oy, dw, dh, 0.0f,
                                              m_bg_image, 1.0f);
            nvgBeginPath(ctx);
            if (rad > 0.5f)
                nvgRoundedRect(ctx, x, y, w, h, rad);
            else
                nvgRect(ctx, x, y, w, h);
            nvgFillPaint(ctx, paint);
            nvgFill(ctx);
        } else if (bg_image_pending && w > 0.0f && h > 0.0f) {
            nvgBeginPath(ctx);
            if (rad > 0.5f)
                nvgRoundedRect(ctx, x, y, w, h, rad);
            else
                nvgRect(ctx, x, y, w, h);
            nvgFillColor(ctx, nvgRGBA(128, 128, 136, 40));
            nvgFill(ctx);
            nvgBeginPath(ctx);
            if (rad > 0.5f)
                nvgRoundedRect(ctx, x + 0.5f, y + 0.5f, w - 1.0f, h - 1.0f, rad);
            else
                nvgRect(ctx, x + 0.5f, y + 0.5f, w - 1.0f, h - 1.0f);
            nvgStrokeColor(ctx, nvgRGBA(128, 128, 136, 90));
            nvgStrokeWidth(ctx, 1.0f);
            nvgStroke(ctx);
        }
    }
    if (m_border_w > 0.0f && m_border_color.a > 0.0f) {
        const float bw = m_border_w;
        float x = (float)m_pos.x() + bw * 0.5f, y = (float)m_pos.y() + bw * 0.5f;
        float w = (float)m_size.x() - bw, h = (float)m_size.y() - bw;
        if (w > 0.0f && h > 0.0f) {
            float rad = std::min(std::max(m_radius - bw * 0.5f, 0.0f),
                                 std::min(w, h) * 0.5f);
            nvgBeginPath(ctx);
            if (rad > 0.5f)
                nvgRoundedRect(ctx, x, y, w, h, rad);
            else
                nvgRect(ctx, x, y, w, h);
            nvgStrokeColor(ctx, m_border_color);
            nvgStrokeWidth(ctx, bw);
            nvgStroke(ctx);
        }
    }
    if (clip)
        nvgIntersectScissor(ctx, (float)m_pos.x(), (float)m_pos.y(),
                            (float)m_size.x(), (float)m_size.y());
    if (shifted)
        nvgTranslate(ctx, (float)m_pos.x(), (float)m_pos.y());
    const int cy0 = vis_y0 - m_pos.y();
    const int cy1 = vis_y1 - m_pos.y();
    for (Widget *c : children()) {
        if (!c->visible())
            continue;
        if (auto *hb = dynamic_cast<HtmlBlock *>(c)) {
            hb->draw_culled(ctx, cy0, cy1, cull);
        } else {
            if (cull && c->size().y() > 0 &&
                (c->position().y() + c->size().y() < cy0 ||
                 c->position().y() > cy1))
                continue;
            c->draw(ctx);
        }
    }
    if (clip)
        nvgRestore(ctx);
    else if (shifted)
        nvgTranslate(ctx, (float)-m_pos.x(), (float)-m_pos.y());
}

} // namespace nmail_html
