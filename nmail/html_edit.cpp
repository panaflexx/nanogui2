/*
 * nmail/html_edit.cpp — HtmlText caret, selection, keyboard editing,
 * drag-autoscroll, and selection highlight rendering.
 */
#include "html_internal.h"

namespace nmail_html {

// ---------------------------------------------------------------------------
// HtmlText editing. One leaf holds the caret. Typing never calls
// Screen::perform_layout — that would fight the compose window's size.
// ---------------------------------------------------------------------------

static size_t utf8_step_next(const std::string &s, size_t col) {
    if (col >= s.size()) return s.size();
    ++col;
    while (col < s.size() && ((unsigned char)s[col] & 0xC0) == 0x80) ++col;
    return col;
}

static size_t utf8_step_prev(const std::string &s, size_t col) {
    if (col == 0) return 0;
    --col;
    while (col > 0 && ((unsigned char)s[col] & 0xC0) == 0x80) --col;
    return col;
}

struct EditHit { size_t run = 0; size_t in_run = 0; };

/* Column is in the paragraph's text bytes. Image runs have no bytes. */
static EditHit run_at(const Paragraph &p, size_t col) {
    size_t acc = 0;
    for (size_t i = 0; i < p.runs.size(); ++i) {
        if (p.runs[i].isImageRun) continue;
        size_t n = p.runs[i].content.size();
        if (col <= acc + n) return { i, col > acc ? col - acc : 0 };
        acc += n;
    }
    if (p.runs.empty()) return {};
    return { p.runs.size() - 1, p.runs.back().isImageRun
                                 ? 0 : p.runs.back().content.size() };
}

static void erase_cols(Paragraph *p, size_t a, size_t b) {
    if (!p || b <= a) return;
    size_t acc = 0;
    for (Text &r : p->runs) {
        if (r.isImageRun) continue;
        size_t n = r.content.size();
        size_t lo = acc, hi = acc + n;
        size_t ea = std::max(a, lo), eb = std::min(b, hi);
        if (ea < eb) r.content.erase(ea - lo, eb - ea);
        acc = hi;
    }
    p->runs.erase(std::remove_if(p->runs.begin(), p->runs.end(),
        [](const Text &t) { return !t.isImageRun && t.content.empty(); }),
        p->runs.end());
}

void collect_text_leaves(Widget *w, std::vector<HtmlText *> &out) {
    if (!w) return;
    if (auto *ht = dynamic_cast<HtmlText *>(w)) { out.push_back(ht); return; }
    if (dynamic_cast<HtmlBlock *>(w) || dynamic_cast<HtmlDocument *>(w)) {
        for (Widget *c : w->children())
            collect_text_leaves(c, out);
    }
}

/* Screen drag coordinates ignore ZoomScrollPanel's pan and zoom.
 * Map a screen point into this leaf's parent space, which is where
 * Document word positions and richHitTest live. */
static Vector2i parent_point_from_screen(const HtmlText *ht, const Vector2i &screen_p) {
    const ZoomScrollPanel *zsp = nullptr;
    const HtmlDocument *hd = nullptr;
    for (const Widget *w = ht; w; w = w->parent()) {
        if (!zsp) zsp = dynamic_cast<const ZoomScrollPanel *>(w);
        if (!hd) hd = dynamic_cast<const HtmlDocument *>(w);
    }
    Vector2i doc_pt;
    if (zsp && zsp->parent()) {
        Vector2i in_parent = screen_p - zsp->parent()->absolute_position();
        doc_pt = zsp->to_child(in_parent);
    } else if (hd) {
        doc_pt = screen_p - hd->absolute_position();
    } else if (ht->parent()) {
        return screen_p - ht->parent()->absolute_position();
    } else {
        return screen_p;
    }
    Vector2i leaf_p = doc_pt;
    for (const Widget *w = ht; w && w->parent() && w->parent() != hd; w = w->parent())
        leaf_p -= w->parent()->position();
    return leaf_p;
}

struct DocHit { HtmlText *leaf = nullptr; size_t para = 0; size_t col = 0; };

static DocHit hit_document(HtmlDocument *hd, const Vector2i &screen_p) {
    DocHit best;
    if (!hd) return best;
    Screen *scr = hd->screen();
    NVGcontext *ctx = scr ? scr->nvg_context() : nullptr;
    std::vector<HtmlText *> leaves;
    collect_text_leaves(hd, leaves);
    int best_dist = 1 << 30;
    for (HtmlText *ht : leaves) {
        if (!ht->parent()) continue;
        Vector2i pt = parent_point_from_screen(ht, screen_p);
        if (ctx) ht->ensure_layout(ctx);
        bool inside = ht->contains(pt);
        Vector2i local = pt - ht->position();
        int dist = 0;
        if (local.y() < 0) dist = -local.y();
        else if (local.y() >= ht->height()) dist = local.y() - ht->height();
        if (!inside && dist >= best_dist) continue;
        size_t para = 0, col = 0;
        if (ctx && !ht->m_doc.m_rich_layout.empty()) {
            std::pair<size_t, size_t> hit =
                ht->m_doc.richHitTest(ctx, (float)pt.x(), (float)pt.y());
            para = hit.first;
            col = hit.second;
        }
        if (inside) return { ht, para, col };
        best_dist = dist;
        best = { ht, para, col };
    }
    return best;
}

static void autoscroll_for_drag(Widget *from, const Vector2i &screen_p) {
    for (Widget *w = from; w; w = w->parent()) {
        if (auto *sp = dynamic_cast<ScrollPanel *>(w)) {
            Vector2i o = sp->absolute_position();
            float frac = sp->scroll().y();
            if (screen_p.y() < o.y() + 28) frac -= 0.04f;
            else if (screen_p.y() > o.y() + sp->height() - 28) frac += 0.04f;
            else return;
            if (frac < 0.f) frac = 0.f;
            if (frac > 1.f) frac = 1.f;
            sp->set_scroll(frac);
            return;
        }
        if (auto *zp = dynamic_cast<ZoomScrollPanel *>(w)) {
            Vector2i o = zp->absolute_position();
            float y = zp->scroll().y();
            if (screen_p.y() < o.y() + 28) y -= 0.04f;
            else if (screen_p.y() > o.y() + zp->height() - 28) y += 0.04f;
            else return;
            if (y < 0.f) y = 0.f;
            if (y > 1.f) y = 1.f;
            zp->set_scroll(y);
            return;
        }
    }
}

HtmlDocument *HtmlText::owner() const {
    for (const Widget *p = parent(); p; p = p->parent())
        if (auto *hd = dynamic_cast<const HtmlDocument *>(p))
            return const_cast<HtmlDocument *>(hd);
    return nullptr;
}

bool HtmlText::editing() const {
    HtmlDocument *hd = owner();
    return hd && hd->editable();
}

void HtmlText::ensure_layout(NVGcontext *ctx) {
    if (!ctx) return;
    int w = m_size.x() > 0 ? m_size.x() : m_measured_w;
    w = std::max(w, 10);
    if (w == m_measured_w && m_measured_h > 0 && !m_doc.layoutDirty() &&
        !m_doc.m_rich_layout.empty())
        return;
    m_doc.contentWidth = (float)w;
    m_doc.layout_only = true;
    m_doc.draw(ctx, (float)m_pos.x(), (float)m_pos.y());
    m_doc.layout_only = false;
    m_measured_h = (int)std::ceil(m_doc.last_drawn_height);
    m_measured_w = w;
}

void HtmlText::solo_caret() {
    HtmlDocument *hd = owner();
    if (!hd) return;
    std::vector<HtmlText *> leaves;
    collect_text_leaves(hd, leaves);
    for (HtmlText *ht : leaves) {
        if (ht == this) continue;
        ht->m_have_caret = false;
        ht->m_typing_on = false;
    }
}

void HtmlText::place_caret(size_t para, size_t col, bool extend) {
    solo_caret();
    if (m_doc.paragraphs.empty()) m_doc.addParagraph();
    if (para >= m_doc.paragraphs.size()) para = m_doc.paragraphs.size() - 1;
    size_t n = m_doc.paragraphs[para]->byte_length();
    if (col > n) col = n;
    m_have_caret = true;
    m_caret_para = para;
    m_caret_col = col;
    if (!extend) m_typing_on = false;
    if (HtmlDocument *hd = owner())
        hd->set_text_caret(this, m_caret_para, m_caret_col, extend);
}

Style HtmlText::style_for_insert() const {
    if (m_typing_on) return m_typing;
    Style s;
    s.fontSize = 17.f;
    if (HtmlDocument *hd = owner()) s.fgColor = hd->text_color();
    if (m_caret_para >= m_doc.paragraphs.size()) return s;
    const Paragraph *p = m_doc.paragraphs[m_caret_para].get();
    size_t acc = 0;
    const Text *last = nullptr;
    for (const Text &r : p->runs) {
        if (r.isImageRun) continue;
        last = &r;
        if (m_caret_col <= acc + r.content.size()) return r.style;
        acc += r.content.size();
    }
    if (last) return last->style;
    return s;
}

void HtmlText::ensure_text_para() {
    if (m_doc.paragraphs.empty()) {
        m_doc.addParagraph();
        m_caret_para = 0;
        m_caret_col = 0;
        return;
    }
    if (m_caret_para >= m_doc.paragraphs.size())
        m_caret_para = m_doc.paragraphs.size() - 1;
    Paragraph *p = m_doc.paragraphs[m_caret_para].get();
    if (!p->isImage && !p->isRule) return;
    Paragraph *n = m_doc.insertParagraph(m_caret_para + 1);
    n->alignment = p->alignment;
    m_caret_para += 1;
    m_caret_col = 0;
}

static void inject_chunk(Paragraph *par, size_t col, const std::string &chunk,
                         const Style &st, bool fresh_run) {
    if (!par || chunk.empty()) return;
    if (par->runs.empty()) {
        par->addText(chunk, st);
        return;
    }
    if (fresh_run) {
        size_t ri = par->split_run_at(col);
        Text t;
        t.style = st;
        t.content = chunk;
        if (ri > par->runs.size()) ri = par->runs.size();
        par->runs.insert(par->runs.begin() + (ptrdiff_t)ri, std::move(t));
        return;
    }
    EditHit h = run_at(*par, col);
    if (h.run >= par->runs.size() || par->runs[h.run].isImageRun) {
        Text t;
        t.style = st;
        t.content = chunk;
        size_t at = std::min(h.run + (h.run < par->runs.size() &&
                                      par->runs[h.run].isImageRun ? 1 : 0),
                             par->runs.size());
        par->runs.insert(par->runs.begin() + (ptrdiff_t)at, std::move(t));
        return;
    }
    par->runs[h.run].content.insert(h.in_run, chunk);
}

/* Split the caret paragraph. At the end of a heading the new paragraph
 * is body text, so the heading size does not leak onto the next line. */
void HtmlText::break_paragraph() {
    ensure_text_para();
    Paragraph *p = m_doc.paragraphs[m_caret_para].get();
    size_t col = std::min(m_caret_col, p->byte_length());
    bool at_end = col >= p->byte_length();
    Paragraph *np = m_doc.insertParagraph(m_caret_para + 1);
    np->alignment = p->alignment;
    np->isBullet = p->isBullet;
    np->leftIndent = p->leftIndent;
    np->headerLevel = (at_end && p->headerLevel > 0) ? 0 : p->headerLevel;

    std::vector<Text> tail;
    size_t acc = 0;
    for (size_t i = 0; i < p->runs.size();) {
        Text &r = p->runs[i];
        if (r.isImageRun) {
            if (acc >= col) {
                tail.push_back(std::move(r));
                p->runs.erase(p->runs.begin() + (ptrdiff_t)i);
                continue;
            }
            ++i;
            continue;
        }
        size_t n = r.content.size();
        if (acc + n <= col) { acc += n; ++i; continue; }
        if (acc >= col) {
            tail.push_back(std::move(r));
            p->runs.erase(p->runs.begin() + (ptrdiff_t)i);
            continue;
        }
        Text rest;
        rest.style = r.style;
        rest.linkUrl = r.linkUrl;
        rest.content = r.content.substr(col - acc);
        r.content.erase(col - acc);
        tail.push_back(std::move(rest));
        ++i;
        while (i < p->runs.size()) {
            tail.push_back(std::move(p->runs[i]));
            p->runs.erase(p->runs.begin() + (ptrdiff_t)i);
        }
        break;
    }
    if (at_end && p->headerLevel > 0) {
        Style body = style_for_insert();
        body.bold = false;
        body.fontSize = 17.f;
        body.monospace = false;
        m_typing = body;
        m_typing_on = true;
        for (Text &t : tail) {
            if (t.isImageRun) continue;
            t.style.bold = false;
            t.style.fontSize = 17.f;
        }
    }
    for (Text &t : tail) np->runs.push_back(std::move(t));
    m_caret_para += 1;
    m_caret_col = 0;
}

void HtmlText::insert_text(const std::string &s) {
    if (!editing() || s.empty()) return;
    if (HtmlDocument *hd = owner()) {
        if (hd->has_text_selection()) {
            HtmlText *t = dynamic_cast<HtmlText *>(hd->delete_selection());
            if (t != this) {
                if (t) t->insert_text(s);
                return;
            }
        }
    }
    size_t start = 0;
    for (size_t i = 0; i <= s.size(); ++i) {
        if (i != s.size() && s[i] != '\n') continue;
        std::string chunk = s.substr(start, i - start);
        if (!chunk.empty() && chunk.back() == '\r') chunk.pop_back();
        ensure_text_para();
        if (!chunk.empty()) {
            Paragraph *par = m_doc.paragraphs[m_caret_para].get();
            inject_chunk(par, m_caret_col, chunk, style_for_insert(), m_typing_on);
            m_caret_col += chunk.size();
        }
        if (i < s.size()) break_paragraph();
        start = i + 1;
    }
    after_edit();
}

void HtmlText::insert_newline(bool soft) {
    if (!editing()) return;
    if (HtmlDocument *hd = owner()) {
        if (hd->has_text_selection()) {
            HtmlText *t = dynamic_cast<HtmlText *>(hd->delete_selection());
            if (t != this) {
                if (t) t->insert_newline(soft);
                return;
            }
        }
    }
    ensure_text_para();
    Paragraph *p = m_doc.paragraphs[m_caret_para].get();
    if (soft) {
        break_paragraph();
        m_doc.paragraphs[m_caret_para]->softBreak = true;
        after_edit();
        return;
    }
    if (p->isBullet && p->byte_length() == 0) {
        if (p->leftIndent > 16.f) p->leftIndent -= 16.f;
        else { p->isBullet = false; p->leftIndent = 0.f; }
        after_edit();
        return;
    }
    break_paragraph();
    after_edit();
}

void HtmlText::delete_backward() {
    if (!editing() || m_doc.paragraphs.empty()) return;
    if (HtmlDocument *hd = owner()) {
        if (hd->has_text_selection()) { hd->delete_selection(); return; }
    }
    if (m_caret_para >= m_doc.paragraphs.size())
        m_caret_para = m_doc.paragraphs.size() - 1;
    Paragraph *p = m_doc.paragraphs[m_caret_para].get();
    if (p->isImage || p->isRule) {
        m_doc.removeParagraph(m_caret_para);
        if (m_doc.paragraphs.empty()) m_doc.addParagraph();
        if (m_caret_para >= m_doc.paragraphs.size())
            m_caret_para = m_doc.paragraphs.size() - 1;
        m_caret_col = 0;
        after_edit();
        return;
    }
    if (m_caret_col > 0) {
        size_t prev = utf8_step_prev(p->plain_text(), m_caret_col);
        erase_cols(p, prev, m_caret_col);
        m_caret_col = prev;
        after_edit();
        return;
    }
    if (m_caret_para == 0) return;
    Paragraph *prevp = m_doc.paragraphs[m_caret_para - 1].get();
    if (prevp->isImage || prevp->isRule) {
        m_doc.removeParagraph(m_caret_para - 1);
        --m_caret_para;
        m_caret_col = 0;
        after_edit();
        return;
    }
    size_t join = prevp->byte_length();
    for (Text &r : p->runs) prevp->runs.push_back(std::move(r));
    m_doc.removeParagraph(m_caret_para);
    --m_caret_para;
    m_caret_col = join;
    after_edit();
}

void HtmlText::delete_forward() {
    if (!editing() || m_doc.paragraphs.empty()) return;
    if (HtmlDocument *hd = owner()) {
        if (hd->has_text_selection()) { hd->delete_selection(); return; }
    }
    if (m_caret_para >= m_doc.paragraphs.size())
        m_caret_para = m_doc.paragraphs.size() - 1;
    Paragraph *p = m_doc.paragraphs[m_caret_para].get();
    if (p->isImage || p->isRule) {
        m_doc.removeParagraph(m_caret_para);
        if (m_doc.paragraphs.empty()) m_doc.addParagraph();
        m_caret_col = 0;
        after_edit();
        return;
    }
    if (m_caret_col < p->byte_length()) {
        size_t nxt = utf8_step_next(p->plain_text(), m_caret_col);
        erase_cols(p, m_caret_col, nxt);
        after_edit();
        return;
    }
    if (m_caret_para + 1 >= m_doc.paragraphs.size()) return;
    Paragraph *next = m_doc.paragraphs[m_caret_para + 1].get();
    if (next->isImage || next->isRule) {
        m_doc.removeParagraph(m_caret_para + 1);
        after_edit();
        return;
    }
    for (Text &r : next->runs) p->runs.push_back(std::move(r));
    m_doc.removeParagraph(m_caret_para + 1);
    after_edit();
}

static HtmlText *neighbor_leaf(HtmlText *self, int dir) {
    HtmlDocument *hd = self->owner();
    if (!hd) return nullptr;
    std::vector<HtmlText *> leaves;
    collect_text_leaves(hd, leaves);
    for (size_t i = 0; i < leaves.size(); ++i) {
        if (leaves[i] != self) continue;
        if (dir < 0 && i > 0) return leaves[i - 1];
        if (dir > 0 && i + 1 < leaves.size()) return leaves[i + 1];
        return nullptr;
    }
    return nullptr;
}

void HtmlText::move_to_leaf(HtmlText *ht, bool at_end, bool extend) {
    if (!ht) return;
    if (ht->m_doc.paragraphs.empty()) ht->m_doc.addParagraph();
    size_t para = 0;
    if (at_end) {
        para = ht->m_doc.paragraphs.size() - 1;
        for (int i = (int)ht->m_doc.paragraphs.size() - 1; i >= 0; --i) {
            Paragraph *p = ht->m_doc.paragraphs[(size_t)i].get();
            if (!p->isImage && !p->isRule) { para = (size_t)i; break; }
        }
    } else {
        for (size_t i = 0; i < ht->m_doc.paragraphs.size(); ++i) {
            Paragraph *p = ht->m_doc.paragraphs[i].get();
            if (!p->isImage && !p->isRule) { para = i; break; }
        }
    }
    size_t col = at_end ? ht->m_doc.paragraphs[para]->byte_length() : 0;
    ht->request_focus();
    ht->place_caret(para, col, extend);
    ht->after_move();
}

void HtmlText::move_caret(int key, int mods) {
    if (m_doc.paragraphs.empty()) m_doc.addParagraph();
    if (m_caret_para >= m_doc.paragraphs.size())
        m_caret_para = m_doc.paragraphs.size() - 1;
    Paragraph *p = m_doc.paragraphs[m_caret_para].get();
    bool para_jump = (mods & SYSTEM_COMMAND_MOD) != 0;
    bool extend = (mods & GLFW_MOD_SHIFT) != 0;
    auto finish = [&]() {
        if (HtmlDocument *hd = owner())
            hd->set_text_caret(this, m_caret_para, m_caret_col, extend);
        after_move();
    };

    if (key == GLFW_KEY_HOME) {
        if (para_jump) {
            m_caret_para = 0;
            m_caret_col = 0;
        } else {
            m_caret_col = 0;
        }
        finish();
        return;
    }
    if (key == GLFW_KEY_END) {
        if (para_jump) m_caret_para = m_doc.paragraphs.size() - 1;
        m_caret_col = m_doc.paragraphs[m_caret_para]->byte_length();
        finish();
        return;
    }
    if (key == GLFW_KEY_LEFT || key == GLFW_KEY_RIGHT) {
        int dir = key == GLFW_KEY_LEFT ? -1 : 1;
        std::string text = p->plain_text();
        /* Ctrl (Option on macOS) + Left/Right: word jump.  Right skips any
         * spaces, then the word, stopping at the next space; Left mirrors
         * it, stopping just after the previous space.  At a paragraph
         * edge it falls through to an ordinary step into the neighbour. */
        const bool word = (mods & (GLFW_MOD_CONTROL | GLFW_MOD_ALT)) != 0;
        auto is_space = [](char c) {
            return c == ' ' || c == '\t' || c == '\n' || c == '\r';
        };
        if (word && dir > 0 && m_caret_col < text.size()) {
            size_t i = m_caret_col;
            while (i < text.size() && is_space(text[i])) ++i;
            while (i < text.size() && !is_space(text[i])) ++i;
            m_caret_col = i;
            finish();
            return;
        }
        if (word && dir < 0 && m_caret_col > 0) {
            size_t i = std::min(m_caret_col, text.size());
            while (i > 0 && is_space(text[i - 1])) --i;
            while (i > 0 && !is_space(text[i - 1])) --i;
            m_caret_col = i;
            finish();
            return;
        }
        if (dir < 0 && m_caret_col > 0) {
            m_caret_col = utf8_step_prev(text, m_caret_col);
            finish();
            return;
        }
        if (dir > 0 && m_caret_col < text.size()) {
            m_caret_col = utf8_step_next(text, m_caret_col);
            finish();
            return;
        }
        int step = dir < 0 ? -1 : 1;
        for (int i = (int)m_caret_para + step;
             i >= 0 && i < (int)m_doc.paragraphs.size(); i += step) {
            Paragraph *q = m_doc.paragraphs[(size_t)i].get();
            if (q->isImage || q->isRule) continue;
            m_caret_para = (size_t)i;
            m_caret_col = dir < 0 ? q->byte_length() : 0;
            finish();
            return;
        }
        move_to_leaf(neighbor_leaf(this, dir), dir < 0, extend);
        return;
    }

    Screen *scr = screen();
    NVGcontext *ctx = scr ? scr->nvg_context() : nullptr;
    if (!ctx) { finish(); return; }
    ensure_layout(ctx);
    Document::CaretInfo info = m_doc.richCaretInfo(ctx, m_caret_para, m_caret_col);
    int dir = key == GLFW_KEY_UP ? -1 : 1;
    if (m_doc.m_rich_layout.empty() || !info.valid) {
        move_to_leaf(neighbor_leaf(this, dir), dir < 0, extend);
        return;
    }
    /* Step to the adjacent laid-out line, not to a point 3px past this
     * one: between paragraphs that point lands in the paragraph gap, and
     * the nearest-line fallback in richHitTest snaps back to the current
     * line, so the caret never moved. */
    const auto &lines = m_doc.m_rich_layout;
    int cur = -1;
    for (size_t li = 0; li < lines.size(); ++li)
        if (lines[li].para_idx == m_caret_para &&
            lines[li].y_top == info.y_top) { cur = (int)li; break; }
    if (cur < 0) {   // fall back to the line nearest the caret
        float best = 1e9f;
        const float cy = (info.y_top + info.y_bottom) * 0.5f;
        for (size_t li = 0; li < lines.size(); ++li) {
            float d = std::abs((lines[li].y_top + lines[li].y_bottom) * 0.5f - cy);
            if (d < best) { best = d; cur = (int)li; }
        }
    }
    const int target = cur + dir;
    if (cur < 0 || target < 0 || target >= (int)lines.size()) {
        move_to_leaf(neighbor_leaf(this, dir), dir < 0, extend);
        return;
    }
    float x = info.x;
    float y = (lines[(size_t)target].y_top + lines[(size_t)target].y_bottom) * 0.5f;
    std::pair<size_t, size_t> hit = m_doc.richHitTest(ctx, x, y);
    m_caret_para = hit.first;
    m_caret_col = hit.second;
    if (m_caret_para >= m_doc.paragraphs.size())
        m_caret_para = m_doc.paragraphs.size() - 1;
    size_t n = m_doc.paragraphs[m_caret_para]->byte_length();
    if (m_caret_col > n) m_caret_col = n;
    m_typing_on = false;
    finish();
}

void HtmlText::toggle_inline(bool Style::*flag) {
    if (!editing()) return;
    if (HtmlDocument *hd = owner()) {
        if (hd->has_text_selection()) {
            hd->restyle_selection(flag);
            return;
        }
    }
    ensure_text_para();
    Style st = style_for_insert();
    st.*flag = !(st.*flag);
    m_typing = st;
    m_typing_on = true;
    Paragraph *p = m_doc.paragraphs[m_caret_para].get();
    if (p->byte_length() > 0) {
        EditHit h = run_at(*p, m_caret_col);
        if (h.run < p->runs.size() && !p->runs[h.run].isImageRun)
            p->runs[h.run].style.*flag = st.*flag;
    }
    after_edit();
}

void HtmlText::toggle_header_level(int level) {
    if (!editing()) return;
    ensure_text_para();
    Paragraph *p = m_doc.paragraphs[m_caret_para].get();
    if (p->isImage || p->isRule) return;
    if (p->headerLevel == level) level = 0;
    p->headerLevel = level;
    float scale = level == 1 ? 1.6f : level == 2 ? 1.4f : level == 3 ? 1.2f :
                  level >= 4 ? 1.1f : 1.f;
    for (Text &r : p->runs) {
        if (r.isImageRun) continue;
        r.style.bold = level > 0;
        r.style.fontSize = 17.f * scale;
    }
    m_typing_on = false;
    after_edit();
}

void HtmlText::tab_key(bool back) {
    if (!editing()) return;
    ensure_text_para();
    Paragraph *p = m_doc.paragraphs[m_caret_para].get();
    if (p->isImage || p->isRule) return;
    static constexpr float kStep = 16.f;     // one list level (leaves_to_html)
    static constexpr float kMaxIndent = 6 * kStep;
    if (p->isBullet) {
        if (back) {
            if (p->leftIndent > kStep) p->leftIndent -= kStep;
            else return;
        } else {
            if (p->leftIndent + kStep <= kMaxIndent) p->leftIndent += kStep;
            else return;
        }
        after_edit();
        return;
    }
    if (back) return;
    /* A tab character collapses to one space in HTML; four no-break
     * spaces keep the gap in the editor and for the recipient. */
    insert_text("\xC2\xA0\xC2\xA0\xC2\xA0\xC2\xA0");
}

void HtmlText::toggle_bullet_para() {
    if (!editing()) return;
    ensure_text_para();
    Paragraph *p = m_doc.paragraphs[m_caret_para].get();
    if (p->isImage || p->isRule) return;
    p->isBullet = !p->isBullet;
    if (p->isBullet) {
        if (p->leftIndent < 16.f) p->leftIndent = 16.f;
    } else if (p->leftIndent <= 16.f) {
        p->leftIndent = 0.f;
    }
    after_edit();
}

void HtmlText::toggle_code_para() {
    if (!editing()) return;
    ensure_text_para();
    Paragraph *p = m_doc.paragraphs[m_caret_para].get();
    bool any = false, all = true;
    for (const Text &r : p->runs) {
        if (r.isImageRun || r.content.empty()) continue;
        any = true;
        if (!r.style.monospace) all = false;
    }
    bool on = any ? !all : !m_typing.monospace;
    for (Text &r : p->runs) {
        if (r.isImageRun) continue;
        r.style.monospace = on;
    }
    m_typing = style_for_insert();
    m_typing.monospace = on;
    m_typing_on = true;
    after_edit();
}

void HtmlText::scroll_caret() {
    Screen *scr = screen();
    if (!scr || !m_have_caret) return;
    NVGcontext *ctx = scr->nvg_context();
    if (!ctx) return;
    ensure_layout(ctx);
    Document::CaretInfo info = m_doc.richCaretInfo(ctx, m_caret_para, m_caret_col);
    if (!info.valid) return;
    /* The editor sits in a ScrollPanel or, when it can zoom, a
     * ZoomScrollPanel; the latter's content is scaled by its zoom. */
    ScrollPanel *sp = nullptr;
    ZoomScrollPanel *zp = nullptr;
    for (Widget *p = parent(); p && !sp && !zp; p = p->parent()) {
        sp = dynamic_cast<ScrollPanel *>(p);
        if (!sp) zp = dynamic_cast<ZoomScrollPanel *>(p);
    }
    Widget *panel = sp ? static_cast<Widget *>(sp) : static_cast<Widget *>(zp);
    if (!panel || panel->child_count() < 1) return;
    const double z = zp ? std::max(zp->zoom(), 1e-6) : 1.0;
    Widget *content = panel->child_at(0);
    /* Caret box in content space, then scaled to panel pixels. */
    int x = (int)info.x, y = (int)info.y_top;
    for (Widget *p = parent(); p && p != content; p = p->parent()) {
        x += p->position().x();
        y += p->position().y();
    }
    const int y1 = y + std::max(12, (int)(info.y_bottom - info.y_top));
    const int x0 = x - 8, x1 = x + 8;   // a little context either side

    /* New scroll fraction on one axis that brings [a, b) into view, or
     * `cur` when it already is (or the content fits). */
    auto bring = [z](int a, int b, int content_len, int view_len, float cur) {
        int clen = (int)std::lround(content_len * z);
        if (view_len <= 0 || clen <= view_len + 1) return cur;
        a = (int)std::lround(a * z);
        b = (int)std::lround(b * z);
        int span = clen - view_len;
        int top = (int)(cur * (float)span);
        float f = cur;
        if (a < top) f = (float)std::max(0, a) / (float)span;
        else if (b > top + view_len) f = (float)std::max(0, b - view_len) / (float)span;
        return std::clamp(f, 0.f, 1.f);
    };

    if (sp) {
        float fy = bring(y, y1, content->height(), sp->height(), sp->scroll().y());
        if (fy != sp->scroll().y()) sp->set_scroll(fy);
        return;
    }
    const Vector2f cur = zp->scroll();
    float fy = bring(y, y1, content->height(), zp->height(), cur.y());
    float fx = bring(x0, x1, content->width(), zp->width(), cur.x());
    if (fx != cur.x() || fy != cur.y())
        zp->set_scroll(Vector2f(fx, fy));
}

void HtmlText::after_edit() {
    m_doc.markLayoutDirty();
    m_measured_w = -1;
    m_natural_w = -1;
    m_min_w = -1;
    scroll_caret();
    if (HtmlDocument *hd = owner()) {
        hd->note_edit();
        hd->request_reflow();
    }
    if (Screen *s = screen()) s->redraw();
}

void HtmlText::after_move() {
    scroll_caret();
    if (HtmlDocument *hd = owner()) hd->caret_moved();
    if (Screen *s = screen()) s->redraw();
}

bool HtmlText::keyboard_event(int key, int, int action, int mods) {
    if (!editing() || !m_have_caret) return false;
    if (action != GLFW_PRESS && action != GLFW_REPEAT) {
        switch (key) {
        case GLFW_KEY_BACKSPACE: case GLFW_KEY_DELETE:
        case GLFW_KEY_ENTER: case GLFW_KEY_KP_ENTER: case GLFW_KEY_TAB:
        case GLFW_KEY_LEFT: case GLFW_KEY_RIGHT:
        case GLFW_KEY_UP: case GLFW_KEY_DOWN:
        case GLFW_KEY_HOME: case GLFW_KEY_END:
            return true;
        default:
            return false;
        }
    }
    bool cmd = (mods & SYSTEM_COMMAND_MOD) != 0;
    if (cmd && key == GLFW_KEY_B) { toggle_inline(&Style::bold); return true; }
    if (cmd && key == GLFW_KEY_I) { toggle_inline(&Style::italic); return true; }
    if (cmd && key == GLFW_KEY_U) { toggle_inline(&Style::underline); return true; }
    switch (key) {
    case GLFW_KEY_BACKSPACE: delete_backward(); return true;
    case GLFW_KEY_TAB:       tab_key((mods & GLFW_MOD_SHIFT) != 0); return true;
    case GLFW_KEY_DELETE:    delete_forward();  return true;
    case GLFW_KEY_ENTER:
    case GLFW_KEY_KP_ENTER:
        insert_newline((mods & (GLFW_MOD_CONTROL | GLFW_MOD_SHIFT)) != 0);
        return true;
    case GLFW_KEY_LEFT: case GLFW_KEY_RIGHT:
    case GLFW_KEY_UP: case GLFW_KEY_DOWN:
    case GLFW_KEY_HOME: case GLFW_KEY_END:
        move_caret(key, mods);
        return true;
    default:
        return false;
    }
}

bool HtmlText::keyboard_character_event(unsigned int codepoint) {
    if (!editing() || !m_have_caret || codepoint < 32) return false;
    char buf[5] = {0};
    if (codepoint < 0x80) {
        buf[0] = (char)codepoint;
    } else if (codepoint < 0x800) {
        buf[0] = (char)(0xC0 | (codepoint >> 6));
        buf[1] = (char)(0x80 | (codepoint & 0x3F));
    } else if (codepoint < 0x10000) {
        buf[0] = (char)(0xE0 | (codepoint >> 12));
        buf[1] = (char)(0x80 | ((codepoint >> 6) & 0x3F));
        buf[2] = (char)(0x80 | (codepoint & 0x3F));
    } else {
        buf[0] = (char)(0xF0 | (codepoint >> 18));
        buf[1] = (char)(0x80 | ((codepoint >> 12) & 0x3F));
        buf[2] = (char)(0x80 | ((codepoint >> 6) & 0x3F));
        buf[3] = (char)(0x80 | (codepoint & 0x3F));
    }
    insert_text(buf);
    return true;
}

void HtmlText::erase_span(size_t p0, size_t c0, size_t p1, size_t c1) {
    if (m_doc.paragraphs.empty()) {
        m_doc.addParagraph();
        m_caret_para = 0;
        m_caret_col = 0;
        return;
    }
    if (p0 > p1 || (p0 == p1 && c0 > c1)) {
        std::swap(p0, p1);
        std::swap(c0, c1);
    }
    if (p0 >= m_doc.paragraphs.size()) return;
    if (p1 >= m_doc.paragraphs.size()) {
        p1 = m_doc.paragraphs.size() - 1;
        c1 = m_doc.paragraphs[p1]->byte_length();
    }
    auto clamp_col = [](const Paragraph *p, size_t c) {
        size_t n = p->byte_length();
        return c > n ? n : c;
    };
    c0 = clamp_col(m_doc.paragraphs[p0].get(), c0);
    c1 = clamp_col(m_doc.paragraphs[p1].get(), c1);
    if (p0 == p1) {
        Paragraph *p = m_doc.paragraphs[p0].get();
        if (!p->isImage && !p->isRule)
            erase_cols(p, c0, c1);
        m_caret_para = p0;
        m_caret_col = c0;
        return;
    }

    Paragraph *start = m_doc.paragraphs[p0].get();
    Paragraph *end = m_doc.paragraphs[p1].get();
    bool start_block = start->isImage || start->isRule;
    bool end_block = end->isImage || end->isRule;
    if (!start_block)
        erase_cols(start, c0, start->byte_length());
    if (!end_block)
        erase_cols(end, 0, c1);
    /* Paragraphs strictly inside the range, including images, go away. */
    for (size_t i = p1; i > p0 + 1; --i)
        m_doc.removeParagraph(i - 1);
    if (p0 + 1 < m_doc.paragraphs.size()) {
        Paragraph *dst = m_doc.paragraphs[p0].get();
        Paragraph *src = m_doc.paragraphs[p0 + 1].get();
        bool dst_block = dst->isImage || dst->isRule;
        bool src_block = src->isImage || src->isRule;
        /* A block touched only at column 0 stays. Text paragraphs join. */
        if (src_block && c1 == 0) {
            if (dst_block && c0 == 0)
                m_doc.removeParagraph(p0);
        } else if (dst_block && c0 == 0) {
            m_doc.removeParagraph(p0);
        } else if (!dst_block && !src_block) {
            for (Text &r : src->runs)
                dst->runs.push_back(std::move(r));
            m_doc.removeParagraph(p0 + 1);
        } else if (!dst_block && src_block) {
            m_doc.removeParagraph(p0 + 1);
        }
    }
    if (m_doc.paragraphs.empty()) m_doc.addParagraph();
    if (p0 >= m_doc.paragraphs.size())
        p0 = m_doc.paragraphs.size() - 1;
    m_caret_para = p0;
    m_caret_col = std::min(c0, m_doc.paragraphs[p0]->byte_length());
}

void HtmlText::erase_to_end(size_t para, size_t col) {
    if (m_doc.paragraphs.empty()) {
        m_doc.addParagraph();
        m_caret_para = 0;
        m_caret_col = 0;
        return;
    }
    if (para >= m_doc.paragraphs.size())
        para = m_doc.paragraphs.size() - 1;
    Paragraph *p = m_doc.paragraphs[para].get();
    size_t n = p->byte_length();
    if (col > n) col = n;
    if ((p->isImage || p->isRule) && col == 0) {
        while (m_doc.paragraphs.size() > para)
            m_doc.removeParagraph(m_doc.paragraphs.size() - 1);
    } else {
        if (!p->isImage && !p->isRule)
            erase_cols(p, col, p->byte_length());
        while (m_doc.paragraphs.size() > para + 1)
            m_doc.removeParagraph(m_doc.paragraphs.size() - 1);
    }
    if (m_doc.paragraphs.empty()) m_doc.addParagraph();
    if (para >= m_doc.paragraphs.size())
        para = m_doc.paragraphs.size() - 1;
    m_caret_para = para;
    m_caret_col = std::min(col, m_doc.paragraphs[para]->byte_length());
}

void HtmlText::erase_from_start(size_t para, size_t col) {
    if (m_doc.paragraphs.empty()) {
        m_doc.addParagraph();
        return;
    }
    if (para >= m_doc.paragraphs.size()) {
        m_doc.paragraphs.clear();
        m_doc.addParagraph();
        m_caret_para = 0;
        m_caret_col = 0;
        return;
    }
    for (size_t i = 0; i < para && !m_doc.paragraphs.empty(); ++i)
        m_doc.removeParagraph(0);
    if (m_doc.paragraphs.empty()) {
        m_doc.addParagraph();
        return;
    }
    Paragraph *p = m_doc.paragraphs[0].get();
    size_t n = p->byte_length();
    if (col > n) col = n;
    if (!p->isImage && !p->isRule)
        erase_cols(p, 0, col);
    m_caret_para = 0;
    m_caret_col = 0;
}

void HtmlText::mark_dirty_leaf() {
    m_doc.markLayoutDirty();
    m_measured_w = -1;
    m_natural_w = -1;
    m_min_w = -1;
    m_have_caret = false;
    m_typing_on = false;
}

void HtmlText::draw_selection(NVGcontext *ctx) {
    HtmlDocument *hd = owner();
    if (!hd || m_doc.m_rich_layout.empty()) return;
    size_t p0 = 0, c0 = 0, p1 = 0, c1 = 0;
    if (!hd->leaf_selection(this, p0, c0, p1, c1)) return;
    for (const Document::RichLine &rl : m_doc.m_rich_layout) {
        if (rl.para_idx < p0 || rl.para_idx > p1) continue;
        size_t lo, hi;
        if (rl.para_idx == p0 && rl.para_idx == p1) {
            lo = std::max(c0, rl.byte_start);
            hi = std::min(c1, rl.byte_end);
        } else if (rl.para_idx == p0) {
            lo = std::max(c0, rl.byte_start);
            hi = rl.byte_end;
        } else if (rl.para_idx == p1) {
            lo = rl.byte_start;
            hi = std::min(c1, rl.byte_end);
        } else {
            lo = rl.byte_start;
            hi = rl.byte_end;
        }
        if (lo > hi) continue;
        float x0, x1;
        if (rl.words.empty()) {
            x0 = rl.x_start;
            x1 = rl.x_start + 4.f;
        } else {
            auto x_for = [&](size_t bc) -> float {
                Document::CaretInfo ci = m_doc.richCaretInfo(ctx, rl.para_idx, bc);
                return ci.valid ? ci.x : rl.x_start;
            };
            x0 = x_for(lo);
            x1 = x_for(hi);
            if (rl.para_idx < p1 && hi == rl.byte_end)
                x1 = rl.words.back().x + rl.words.back().advance + 6.f;
        }
        nvgBeginPath(ctx);
        nvgRect(ctx, x0, rl.y_top,
                std::max(2.f, x1 - x0),
                std::max(2.f, rl.y_bottom - rl.y_top));
        nvgFillColor(ctx, nvgRGBA(70, 110, 180, 130));
        nvgFill(ctx);
    }
}

bool HtmlText::mouse_drag_event(const Vector2i &p, const Vector2i &rel,
                                int button, int) {
    if (!(button & (1 << GLFW_MOUSE_BUTTON_1)))
        return false;
    if (!parent()) return true;
    HtmlDocument *hd = owner();
    if (!hd) return true;
    /* rel is screen pixels since the press. A converted point can
     * disagree with m_down_pt under pan and zoom and turn a click
     * into a selection, which then refuses the link. */
    m_press_travel += std::abs(rel.x()) + std::abs(rel.y());
    if (m_press_travel > 3)
        m_press_dragged = true;
    if (!m_press_dragged) return true;
    /* Screen's drag point ignores ZoomScrollPanel pan and zoom.
     * Recover the screen point, then map it back into leaf space. */
    Vector2i screen_p = p + parent()->absolute_position();
    autoscroll_for_drag(this, screen_p);
    DocHit h = hit_document(hd, screen_p);
    if (h.leaf) {
        h.leaf->request_focus();
        h.leaf->place_caret(h.para, h.col, true);
        h.leaf->after_move();
    }
    return true;
}

} // namespace nmail_html
