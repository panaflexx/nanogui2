/*
 * nmail/htmldocument.cpp — HtmlDocument public facade, set_html() entry
 * point, edited_html() splicer, and viewport-culled draw().
 *
 * Internals live in:
 *   - html_internal.h : shared types & cross-module declarations
 *   - html_css.cpp    : CSS parsing, selector matching, cascade cache
 *   - html_widgets.cpp: HtmlText & HtmlBlock layout/draw/hit-testing
 *   - html_build.cpp  : Gumbo walk & email table/column heuristics
 *   - html_edit.cpp   : caret, selection, and keyboard editing
 */
#include "html_internal.h"

using namespace nanogui;
using namespace nmail_html;

// ---------------------------------------------------------------------------
// HtmlDocument
// ---------------------------------------------------------------------------

HtmlDocument::HtmlDocument(Widget *parent) : Widget(parent) {
    // Madeleine's u-row gaps are already encoded as v-container-padding paddings;
    // a global 16/4 padding+gap doubles the inter-row gap and creates the top 2px
    // + bottom extra you flagged.  Keep HtmlDocument gap 0 and rely on per-row
    // padding + Document::paragraphSpacing (tightened above) for vertical rhythm.
    set_layout(new FlexLayout(FlexDirection::Column, JustifyContent::FlexStart,
                              AlignItems::Stretch, 0, 0));
    set_live(true);   // see make_block: never bake HTML content into draw lists
#ifdef DEBUG
    if (debug_draw())
        fprintf(stderr, "[trace] HtmlDocument flatten+skip-identity-save\n");
#endif
}

bool HtmlDocument::notify_link_click(const std::string &url) {
    return on_link_click ? on_link_click(url) : false;
}

void HtmlDocument::set_hover_url(const std::string &url) {
    if (m_last_hover_url == url) return;
    m_last_hover_url = url;
    if (on_link_hover) on_link_hover(url);
}
bool HtmlDocument::mouse_enter_event(const Vector2i &p, bool enter) {
    if (!enter) set_hover_url("");
    return Widget::mouse_enter_event(p, enter);
}
void HtmlDocument::clear() {
    m_anchor_leaf = nullptr;
    m_focus_leaf = nullptr;
    m_anchor_para = 0;
    m_anchor_col = 0;
    m_focus_para = 0;
    m_focus_col = 0;
    set_hover_url("");
#ifdef DEBUG
    if (debug_draw())
        fprintf(stderr, "[trace] HtmlDocument::clear %p children=%zu\n",
                (void *)this, m_children.size());
#endif
    while (!m_children.empty())
        remove_child(m_children.back());
    m_has_remote = false;
    m_bg = m_base_bg;   // drop the previous message's <body> background
    m_src_leaves.clear();
    m_track_src = false;
    m_reflow_budget = kReflowBudgetMax;
}

Vector2i HtmlDocument::preferred_size(NVGcontext *ctx) const {
    return preferred_size_for_width(ctx, m_size.x());
}

Vector2i HtmlDocument::preferred_size_for_width(NVGcontext *ctx, int avail_w) const {
    Vector2i p = (avail_w > 0)
        ? Widget::preferred_size_for_width(ctx, avail_w)
        : Widget::preferred_size(ctx);
    /* Width comes from the reading pane. Reporting a max-width (600, 424, …)
     * as preferred locked the split and let the view paint over the list. */
    p.x() = 0;
    return p;
}

void HtmlDocument::relayout() {
    if (Screen *s = screen()) {
        s->perform_layout();
        s->redraw();
    }
}

int HtmlDocument::bind_loaded_images() {
    if (!image_resolver)
        return 0;
    int n = 0;
    std::function<void(Widget *,int)> walk = [&](Widget *w, int depth) {
        if (depth > 80) return;
        if (auto *ht = dynamic_cast<HtmlText *>(w)) {
            bool dirty = false;
            for (auto &p : ht->m_doc.paragraphs) {
                if (p->isImage && p->image <= 0 && !p->image_src.empty()) {
                    HtmlImageInfo ri = image_resolver(p->image_src);
                    if (ri.id > 0) {
                        p->image = ri.id;
                        /* Keep the HTML/CSS layout box (max-width:148px
                         * etc.). Only correct aspect from the decoded
                         * bitmap. */
                        if (p->image_w > 0.0f && ri.w > 0.0f && ri.h > 0.0f)
                            p->image_h = p->image_w * (ri.h / ri.w);
                        else if (p->image_h > 0.0f && ri.w > 0.0f && ri.h > 0.0f)
                            /* height="24" width="auto" (priceline's social
                             * icons): keep the height, derive the width. */
                            p->image_w = p->image_h * (ri.w / ri.h);
                        else if (ri.w > 0.0f && ri.h > 0.0f) {
                            p->image_w = ri.w;
                            p->image_h = ri.h;
                        }
                        dirty = true;
                        ++n;
                    }
                }
                for (Text &run : p->runs) {
                    if (run.image > 0 || run.image_src.empty())
                        continue;
                    HtmlImageInfo ri = image_resolver(run.image_src);
                    if (ri.id <= 0)
                        continue;
                    run.image = ri.id;
                    dirty = true;
                    ++n;
                }
            }
            if (dirty) {
                ht->m_doc.markLayoutDirty();
                ht->m_measured_w = -1;
                ht->m_natural_w  = -1;
                ht->m_min_w  = -1;
            }
        } else if (auto *hb = dynamic_cast<HtmlBlock *>(w)) {
            if (hb->m_bg_image <= 0 && !hb->m_bg_image_src.empty()) {
                HtmlImageInfo ri = image_resolver(hb->m_bg_image_src);
                if (ri.id > 0) {
                    hb->m_bg_image   = ri.id;
                    hb->m_bg_image_w = ri.w;
                    hb->m_bg_image_h = ri.h;
                    ++n;
                }
            }
        }
        for (Widget *c : w->children())
            walk(c, depth+1);
    };
    walk(this, 0);
    if (n > 0)
        relayout();
    return n;
}

/* Gumbo has no nesting cap and is superlinear in depth: ~40k nested tags is a
 * 19s parse and ~100k exhausts memory.  Flat markup stays linear, so bound
 * both size and depth before the parser ever sees sender-controlled bytes. */
static const size_t kMaxHtmlBytes = 4u * 1024 * 1024;
static const int    kMaxHtmlDepth = 1024;

/* Void elements, plus those HTML5 auto-closes on the next sibling: neither
 * can stack, so counting them would reject ordinary unclosed <p>/<td> mail. */
static bool tag_holds_depth(const std::string &t) {
    static const char *kFlat[] = {
        "area", "base", "br", "col", "embed", "hr", "img", "input", "link",
        "meta", "param", "source", "track", "wbr",
        "dd", "dt", "li", "option", "p", "td", "th", "thead", "tbody",
        "tfoot", "tr"
    };
    for (const char *f : kFlat)
        if (t == f) return false;
    return true;
}

bool html_is_parseable(const std::string &html) {
    if (html.size() > kMaxHtmlBytes)
        return false;
    int depth = 0;
    for (size_t i = 0; i + 1 < html.size(); ++i) {
        if (html[i] != '<')
            continue;
        if (html.compare(i, 4, "<!--") == 0) {   // markup in a comment is not structure
            size_t e = html.find("-->", i + 4);
            if (e == std::string::npos) break;
            i = e + 2;
            continue;
        }
        size_t j = i + 1;
        bool close = html[j] == '/';
        if (close) ++j;
        if (j >= html.size() || !std::isalpha((unsigned char)html[j]))
            continue;
        std::string name;
        while (j < html.size() && std::isalnum((unsigned char)html[j]))
            name += (char)std::tolower((unsigned char)html[j++]);
        if (close) {
            if (depth > 0) --depth;
        } else if (tag_holds_depth(name) && ++depth > kMaxHtmlDepth) {
            return false;
        }
    }
    return true;
}

static std::string html_esc(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        default:  out += c; break;
        }
    }
    return out;
}

/* Inline runs. A link is underlined by the reader, so a link does not
 * also emit <u>. Newlines inside a run become <br>. */
static std::string inline_to_html(const Paragraph &para, bool in_heading) {
    std::string out;
    for (const Text &r : para.runs) {
        if (r.isImageRun) {
            out += "<img src=\"" + html_esc(r.image_src) + "\">";
            continue;
        }
        if (r.content.empty()) continue;
        std::string c = html_esc(r.content);
        for (size_t pos = 0; (pos = c.find('\n', pos)) != std::string::npos; ) {
            c.replace(pos, 1, "<br>");
            pos += 4;
        }
        std::string open, close;
        if (r.style.monospace) { open += "<code>"; close = "</code>" + close; }
        if (r.style.bold && !in_heading) { open += "<strong>"; close = "</strong>" + close; }
        if (r.style.italic) { open += "<em>"; close = "</em>" + close; }
        if (r.style.underline && r.linkUrl.empty()) {
            open += "<u>";
            close = "</u>" + close;
        }
        if (!r.linkUrl.empty()) {
            open += "<a href=\"" + html_esc(r.linkUrl) + "\">";
            close = "</a>" + close;
        }
        out += open + c + close;
    }
    return out;
}

/* Paragraphs, headings, lists, links, and images. Empty paragraphs are
 * kept (<p><br></p>) so a blank line the user typed survives. Tables
 * and CSS are not represented once this runs. */
static std::string leaves_to_html(const std::vector<HtmlText *> &leaves) {
    std::string out;
    int list_depth = 0;
    bool in_pre = false;
    /* A plain <p> stays open so following Paragraph::softBreak lines
     * rejoin it as <br>, the way they were parsed. */
    bool in_p = false;
    auto close_p = [&]() {
        if (in_p) { out += "</p>\n"; in_p = false; }
    };
    auto close_lists = [&]() {
        close_p();
        while (list_depth > 0) { out += "</ul>\n"; --list_depth; }
    };
    auto close_pre = [&]() {
        if (in_pre) { out += "</code></pre>\n"; in_pre = false; }
    };
    for (HtmlText *ht : leaves) {
        for (const auto &pp : ht->m_doc.paragraphs) {
            const Paragraph &para = *pp;
            if (para.isImage) {
                close_pre(); close_lists();
                out += "<p><img src=\"" + html_esc(para.image_src) + "\"></p>\n";
                continue;
            }
            if (para.isRule) {
                close_pre(); close_lists();
                out += "<hr>\n";
                continue;
            }
            bool is_code = !para.isBullet && para.headerLevel == 0 &&
                           para.byte_length() > 0;
            for (const Text &r : para.runs) {
                if (r.isImageRun || r.content.empty()) continue;
                if (!r.style.monospace) is_code = false;
            }
            if (is_code) {
                close_lists();
                if (!in_pre) { out += "<pre><code>"; in_pre = true; }
                else out += '\n';
                std::string t = para.plain_text();
                while (!t.empty() && t.back() == '\n') t.pop_back();
                out += html_esc(t);
                continue;
            }
            close_pre();
            if (para.isBullet) {
                close_p();
                int lvl = (int)(para.leftIndent / 16.f + 0.5f);
                if (lvl < 1) lvl = 1;
                while (list_depth < lvl) { out += "<ul>\n"; ++list_depth; }
                while (list_depth > lvl) { out += "</ul>\n"; --list_depth; }
                std::string inner = inline_to_html(para, false);
                if (inner.empty()) inner = "<br>";
                out += "<li>" + inner + "</li>\n";
                continue;
            }
            int level = para.headerLevel;
            if (level < 0 || level > 6) level = 0;
            std::string inner = inline_to_html(para, level > 0);
            if (!level && para.leftIndent <= 0.f && para.softBreak && in_p) {
                out += "<br>" + inner;
                continue;
            }
            close_lists();
            if (inner.empty()) inner = "<br>";
            if (level) {
                out += "<h" + std::to_string(level) + ">" + inner +
                       "</h" + std::to_string(level) + ">\n";
            } else if (para.leftIndent > 0.f) {
                out += "<blockquote><p>" + inner + "</p></blockquote>\n";
            } else {
                out += "<p>" + inner;
                in_p = true;
            }
        }
    }
    close_pre();
    close_lists();
    return out;
}

static int index_of_leaf(const std::vector<HtmlText *> &leaves, HtmlText *ht) {
    for (int i = 0; i < (int)leaves.size(); ++i)
        if (leaves[i] == ht) return i;
    return -1;
}

/* Anchor and focus ordered in document order. False when they coincide
 * or either leaf is no longer in the tree. */
static bool order_leaves(HtmlDocument *doc, Widget *anchor, size_t ap, size_t ac,
                         Widget *focus, size_t fp, size_t fc,
                         HtmlText *&lo, size_t &lp, size_t &lc,
                         HtmlText *&hi, size_t &hp, size_t &hc,
                         std::vector<HtmlText *> &leaves) {
    auto *a = dynamic_cast<HtmlText *>(anchor);
    auto *f = dynamic_cast<HtmlText *>(focus);
    if (!a || !f || (a == f && ap == fp && ac == fc)) return false;
    leaves.clear();
    collect_text_leaves(doc, leaves);
    int ia = index_of_leaf(leaves, a);
    int ib = index_of_leaf(leaves, f);
    if (ia < 0 || ib < 0) return false;
    lo = a; lp = ap; lc = ac;
    hi = f; hp = fp; hc = fc;
    if (ia > ib || (ia == ib && (ap > fp || (ap == fp && ac > fc)))) {
        std::swap(lo, hi);
        std::swap(lp, hp);
        std::swap(lc, hc);
    }
    return true;
}

static HtmlText *find_caret_leaf(const HtmlDocument *doc) {
    std::vector<HtmlText *> leaves;
    collect_text_leaves(const_cast<HtmlDocument *>(doc), leaves);
    for (HtmlText *ht : leaves)
        if (ht->m_have_caret) return ht;
    return nullptr;
}

static HtmlText *need_caret_leaf(HtmlDocument *doc) {
    if (HtmlText *ht = find_caret_leaf(doc)) return ht;
    std::vector<HtmlText *> leaves;
    collect_text_leaves(doc, leaves);
    if (leaves.empty()) return nullptr;
    leaves.front()->place_caret(0, 0);
    return leaves.front();
}

void HtmlDocument::set_editable(bool on) { m_editable = on; }

void HtmlDocument::note_leaf_source(Widget *leaf, size_t b, size_t e,
                                    bool block, bool ok) {
    SrcLeaf s;
    s.leaf = leaf;
    s.b = b;
    s.e = e;
    s.block = block;
    s.ok = ok && b <= e && e <= m_source_html.size();
    m_src_leaves.push_back(std::move(s));
}

/* A changed leaf, in place of its source span.  A span that began with
 * block markup gets block markup back; text that sat inline (in a <td>,
 * after a <br>) stays inline so it does not gain paragraph margins. */
static std::string leaf_replacement(HtmlText *ht, bool block) {
    if (!block) {
        bool plain = true;
        for (const auto &pp : ht->m_doc.paragraphs)
            if (pp->isImage || pp->isRule || pp->isBullet ||
                pp->headerLevel || pp->leftIndent > 0.f)
                plain = false;
        if (plain) {
            std::string out;
            for (size_t i = 0; i < ht->m_doc.paragraphs.size(); ++i) {
                const Paragraph &p = *ht->m_doc.paragraphs[i];
                if (i) out += p.softBreak ? "<br>" : "<br><br>";
                out += inline_to_html(p, false);
            }
            return out;
        }
    }
    return leaves_to_html({ ht });
}

bool HtmlDocument::splice_edited(std::string &out) const {
    if (m_src_leaves.empty()) return false;
    std::vector<HtmlText *> leaves;
    collect_text_leaves(const_cast<HtmlDocument *>(this), leaves);
    std::vector<const SrcLeaf *> spans;
    for (HtmlText *ht : leaves) {
        const SrcLeaf *found = nullptr;
        for (const SrcLeaf &s : m_src_leaves)
            if (s.leaf == ht) { found = &s; break; }
        if (!found || !found->ok) return false;
        spans.push_back(found);
    }
    std::sort(spans.begin(), spans.end(),
              [](const SrcLeaf *a, const SrcLeaf *b) { return a->b < b->b; });
    const std::string &src = m_source_html;
    size_t pos = 0;
    out.clear();
    out.reserve(src.size() + 256);
    for (const SrcLeaf *s : spans) {
        if (s->b < pos) return false;            // overlapping spans
        out.append(src, pos, s->b - pos);
        HtmlText *ht = static_cast<HtmlText *>(s->leaf);
        if (leaves_to_html({ ht }) == s->snap)
            out.append(src, s->b, s->e - s->b);  // untouched: original bytes
        else
            out += leaf_replacement(ht, s->block);
        pos = s->e;
    }
    out.append(src, pos, std::string::npos);
    return true;
}

std::string HtmlDocument::edited_html() const {
    if (!m_edit_dirty) return m_source_html;
    std::string spliced;
    if (splice_edited(spliced)) return spliced;
    std::vector<HtmlText *> leaves;
    collect_text_leaves(const_cast<HtmlDocument *>(this), leaves);
    return "<!DOCTYPE html>\n<html><body>\n" + leaves_to_html(leaves) +
           "</body></html>\n";
}

void HtmlDocument::toggle_inline_style(InlineStyle style) {
    if (!m_editable) return;
    HtmlText *ht = need_caret_leaf(this);
    if (!ht) return;
    if (style == InlineStyle::Bold) ht->toggle_inline(&Style::bold);
    else if (style == InlineStyle::Italic) ht->toggle_inline(&Style::italic);
    else ht->toggle_inline(&Style::underline);
}

void HtmlDocument::toggle_header(int level) {
    if (!m_editable) return;
    if (HtmlText *ht = need_caret_leaf(this)) ht->toggle_header_level(level);
}

void HtmlDocument::toggle_bullet() {
    if (!m_editable) return;
    if (HtmlText *ht = need_caret_leaf(this)) ht->toggle_bullet_para();
}

void HtmlDocument::toggle_code() {
    if (!m_editable) return;
    if (HtmlText *ht = need_caret_leaf(this)) ht->toggle_code_para();
}

Style HtmlDocument::caret_style() const {
    if (HtmlText *ht = find_caret_leaf(this)) return ht->style_for_insert();
    Style s;
    s.fontSize = 17.f;
    s.fgColor = m_text;
    return s;
}

int HtmlDocument::caret_header() const {
    HtmlText *ht = find_caret_leaf(this);
    if (!ht || ht->m_caret_para >= ht->m_doc.paragraphs.size()) return 0;
    return ht->m_doc.paragraphs[ht->m_caret_para]->headerLevel;
}

bool HtmlDocument::caret_bullet() const {
    HtmlText *ht = find_caret_leaf(this);
    if (!ht || ht->m_caret_para >= ht->m_doc.paragraphs.size()) return false;
    return ht->m_doc.paragraphs[ht->m_caret_para]->isBullet;
}

bool HtmlDocument::caret_code() const {
    HtmlText *ht = find_caret_leaf(this);
    if (!ht || ht->m_caret_para >= ht->m_doc.paragraphs.size()) return false;
    const Paragraph *p = ht->m_doc.paragraphs[ht->m_caret_para].get();
    if (ht->m_typing_on && p->byte_length() == 0) return ht->m_typing.monospace;
    bool any = false;
    for (const Text &r : p->runs) {
        if (r.isImageRun || r.content.empty()) continue;
        any = true;
        if (!r.style.monospace) return false;
    }
    return any;
}

void HtmlDocument::focus_editor() {
    HtmlText *ht = find_caret_leaf(this);
    if (!ht) {
        std::vector<HtmlText *> leaves;
        collect_text_leaves(this, leaves);
        if (leaves.empty()) return;
        ht = leaves.front();
        ht->place_caret(0, 0);
    }
    ht->request_focus();
}

void HtmlDocument::note_edit() { touch_edit(); }

void HtmlDocument::caret_moved() { notify_caret(); }

void HtmlDocument::touch_edit() {
    m_edit_dirty = true;
    /* An edit is new content, not layout oscillation: refill the reflow
     * budget, or after a few keystrokes request_reflow() goes quiet and
     * the blocks below a grown paragraph stay where they were. */
    m_reflow_budget = kReflowBudgetMax;
    notify_caret();
}

void HtmlDocument::notify_caret() {
    if (on_caret) on_caret();
}

void HtmlDocument::set_text_caret(Widget *leaf, size_t para, size_t col, bool extend) {
    if (!extend || !m_anchor_leaf) {
        m_anchor_leaf = leaf;
        m_anchor_para = para;
        m_anchor_col = col;
    }
    m_focus_leaf = leaf;
    m_focus_para = para;
    m_focus_col = col;
}

bool HtmlDocument::has_text_selection() const {
    auto *a = dynamic_cast<HtmlText *>(m_anchor_leaf);
    auto *f = dynamic_cast<HtmlText *>(m_focus_leaf);
    if (!a || !f) return false;
    return a != f || m_anchor_para != m_focus_para || m_anchor_col != m_focus_col;
}

bool HtmlDocument::leaf_selection(const Widget *leaf, size_t &p0, size_t &c0,
                                  size_t &p1, size_t &c1) const {
    HtmlText *lo = nullptr, *hi = nullptr;
    size_t lp = 0, lc = 0, hp = 0, hc = 0;
    std::vector<HtmlText *> leaves;
    if (!order_leaves(const_cast<HtmlDocument *>(this),
                      m_anchor_leaf, m_anchor_para, m_anchor_col,
                      m_focus_leaf, m_focus_para, m_focus_col,
                      lo, lp, lc, hi, hp, hc, leaves))
        return false;
    auto *me = dynamic_cast<HtmlText *>(const_cast<Widget *>(leaf));
    int im = index_of_leaf(leaves, me);
    int il = index_of_leaf(leaves, lo);
    int ih = index_of_leaf(leaves, hi);
    if (im < 0 || im < il || im > ih) return false;
    if (me->m_doc.paragraphs.empty()) {
        p0 = c0 = p1 = c1 = 0;
        return im != il && im != ih;
    }
    size_t last = me->m_doc.paragraphs.size() - 1;
    if (im == il && im == ih) {
        p0 = lp; c0 = lc; p1 = hp; c1 = hc;
    } else if (im == il) {
        p0 = lp; c0 = lc;
        p1 = last;
        c1 = me->m_doc.paragraphs[last]->byte_length();
    } else if (im == ih) {
        p0 = 0; c0 = 0; p1 = hp; c1 = hc;
    } else {
        p0 = 0; c0 = 0;
        p1 = last;
        c1 = me->m_doc.paragraphs[last]->byte_length();
        return true;
    }
    return p0 != p1 || c0 != c1;
}

void HtmlDocument::select_word_at(Widget *leaf, size_t para, size_t col) {
    auto *ht = dynamic_cast<HtmlText *>(leaf);
    if (!ht) return;
    if (ht->m_doc.paragraphs.empty() || para >= ht->m_doc.paragraphs.size()) {
        ht->place_caret(0, 0, false);
        return;
    }
    Paragraph *p = ht->m_doc.paragraphs[para].get();
    if (p->isImage || p->isRule || p->byte_length() == 0) {
        ht->place_caret(para, 0, false);
        return;
    }
    std::string text = p->plain_text();
    size_t c = col > text.size() ? text.size() : col;
    auto is_word = [](char ch) {
        return std::isalnum((unsigned char)ch) || ch == '_' || (ch & 0x80);
    };
    bool word = is_word(text[c == text.size() ? c - 1 : c]);
    size_t start = c, end = c;
    while (start > 0 && is_word(text[start - 1]) == word) --start;
    while (end < text.size() && is_word(text[end]) == word) ++end;
    m_anchor_leaf = ht;
    m_anchor_para = para;
    m_anchor_col = start;
    ht->place_caret(para, end, true);
}

void HtmlDocument::select_paragraph_at(Widget *leaf, size_t para) {
    auto *ht = dynamic_cast<HtmlText *>(leaf);
    if (!ht) return;
    if (ht->m_doc.paragraphs.empty()) {
        ht->place_caret(0, 0, false);
        return;
    }
    if (para >= ht->m_doc.paragraphs.size())
        para = ht->m_doc.paragraphs.size() - 1;
    m_anchor_leaf = ht;
    m_anchor_para = para;
    m_anchor_col = 0;
    ht->place_caret(para, ht->m_doc.paragraphs[para]->byte_length(), true);
}

void HtmlDocument::select_all_text() {
    std::vector<HtmlText *> leaves;
    collect_text_leaves(this, leaves);
    if (leaves.empty()) return;
    HtmlText *first = leaves.front();
    HtmlText *last = leaves.back();
    first->place_caret(0, 0, false);
    size_t para = 0, col = 0;
    if (!last->m_doc.paragraphs.empty()) {
        para = last->m_doc.paragraphs.size() - 1;
        col = last->m_doc.paragraphs[para]->byte_length();
    }
    if (first != last || para != 0 || col != 0)
        last->place_caret(para, col, true);
    last->request_focus();
    if (Screen *s = screen()) s->redraw();
}

void HtmlDocument::copy_selection() {
    HtmlText *lo = nullptr, *hi = nullptr;
    size_t lp = 0, lc = 0, hp = 0, hc = 0;
    std::vector<HtmlText *> leaves;
    if (!order_leaves(this, m_anchor_leaf, m_anchor_para, m_anchor_col,
                      m_focus_leaf, m_focus_para, m_focus_col,
                      lo, lp, lc, hi, hp, hc, leaves))
        return;
    int il = index_of_leaf(leaves, lo);
    int ih = index_of_leaf(leaves, hi);
    std::string out;
    bool started = false;
    auto append_para = [&](HtmlText *ht, size_t pi, size_t a, size_t b) {
        if (started) out.push_back('\n');
        started = true;
        if (!ht || pi >= ht->m_doc.paragraphs.size()) return;
        std::string t = ht->m_doc.paragraphs[pi]->plain_text();
        if (a > t.size()) a = t.size();
        if (b > t.size()) b = t.size();
        if (b > a) out.append(t, a, b - a);
    };
    for (int i = il; i <= ih; ++i) {
        HtmlText *ht = leaves[i];
        if (ht->m_doc.paragraphs.empty()) {
            append_para(ht, 0, 0, 0);
            continue;
        }
        size_t last = ht->m_doc.paragraphs.size() - 1;
        size_t p0, c0, p1, c1;
        if (i == il && i == ih) {
            p0 = lp; c0 = lc; p1 = hp; c1 = hc;
        } else if (i == il) {
            p0 = lp; c0 = lc; p1 = last;
            c1 = ht->m_doc.paragraphs[last]->byte_length();
        } else if (i == ih) {
            p0 = 0; c0 = 0; p1 = hp; c1 = hc;
        } else {
            p0 = 0; c0 = 0; p1 = last;
            c1 = ht->m_doc.paragraphs[last]->byte_length();
        }
        if (p0 > p1) continue;
        for (size_t pi = p0; pi <= p1 && pi < ht->m_doc.paragraphs.size(); ++pi) {
            size_t a = pi == p0 ? c0 : 0;
            size_t b = pi == p1 ? c1 : ht->m_doc.paragraphs[pi]->byte_length();
            append_para(ht, pi, a, b);
        }
    }
    if (Screen *s = screen())
        glfwSetClipboardString(s->glfw_window(), out.c_str());
}

void HtmlDocument::paste_clipboard() {
    if (!m_editable) return;
    Screen *s = screen();
    const char *cb = s ? glfwGetClipboardString(s->glfw_window()) : nullptr;
    if (!cb || !*cb) return;
    std::string norm;
    norm.reserve(std::strlen(cb));
    for (size_t i = 0; cb[i]; ++i) {
        if (cb[i] == '\r') {
            norm.push_back('\n');
            if (cb[i + 1] == '\n') ++i;
        } else {
            norm.push_back(cb[i]);
        }
    }
    if (norm.empty()) return;
    HtmlText *ht = dynamic_cast<HtmlText *>(m_focus_leaf);
    if (!ht) ht = find_caret_leaf(this);
    if (!ht) {
        std::vector<HtmlText *> leaves;
        collect_text_leaves(this, leaves);
        if (leaves.empty()) return;
        ht = leaves.front();
        ht->place_caret(0, 0, false);
    }
    ht->request_focus();
    ht->insert_text(norm);
}

Widget *HtmlDocument::delete_selection() {
    if (!m_editable || !has_text_selection())
        return m_focus_leaf;
    HtmlText *lo = nullptr, *hi = nullptr;
    size_t lp = 0, lc = 0, hp = 0, hc = 0;
    std::vector<HtmlText *> leaves;
    if (!order_leaves(this, m_anchor_leaf, m_anchor_para, m_anchor_col,
                      m_focus_leaf, m_focus_para, m_focus_col,
                      lo, lp, lc, hi, hp, hc, leaves))
        return m_focus_leaf;
    int il = index_of_leaf(leaves, lo);
    int ih = index_of_leaf(leaves, hi);
    if (il == ih) {
        lo->erase_span(lp, lc, hp, hc);
        lo->place_caret(lo->m_caret_para, lo->m_caret_col, false);
        lo->after_edit();
        return lo;
    }
    lo->erase_to_end(lp, lc);
    hi->erase_from_start(hp, hc);
    for (int i = il + 1; i < ih; ++i) {
        leaves[i]->m_doc.paragraphs.clear();
        leaves[i]->m_doc.addParagraph();
        leaves[i]->mark_dirty_leaf();
    }
    hi->mark_dirty_leaf();
    lo->place_caret(lo->m_caret_para, lo->m_caret_col, false);
    lo->after_edit();
    return lo;
}

void HtmlDocument::restyle_selection(bool Style::*flag) {
    if (!m_editable || !has_text_selection()) return;
    HtmlText *lo = nullptr, *hi = nullptr;
    size_t lp = 0, lc = 0, hp = 0, hc = 0;
    std::vector<HtmlText *> leaves;
    if (!order_leaves(this, m_anchor_leaf, m_anchor_para, m_anchor_col,
                      m_focus_leaf, m_focus_para, m_focus_col,
                      lo, lp, lc, hi, hp, hc, leaves))
        return;
    int il = index_of_leaf(leaves, lo);
    int ih = index_of_leaf(leaves, hi);

    auto range_for = [&](int i, HtmlText *ht, size_t &p0, size_t &c0,
                         size_t &p1, size_t &c1) -> bool {
        if (ht->m_doc.paragraphs.empty()) return false;
        size_t last = ht->m_doc.paragraphs.size() - 1;
        if (i == il && i == ih) {
            p0 = lp; c0 = lc; p1 = hp; c1 = hc;
        } else if (i == il) {
            p0 = lp; c0 = lc; p1 = last;
            c1 = ht->m_doc.paragraphs[last]->byte_length();
        } else if (i == ih) {
            p0 = 0; c0 = 0; p1 = hp; c1 = hc;
        } else {
            p0 = 0; c0 = 0; p1 = last;
            c1 = ht->m_doc.paragraphs[last]->byte_length();
        }
        return p0 < p1 || (p0 == p1 && c0 < c1);
    };
    auto touch_run = [&](const Paragraph *p, size_t lo_c, size_t hi_c,
                         bool &any, bool &all_set) {
        size_t acc = 0;
        for (const Text &r : p->runs) {
            if (r.isImageRun) continue;
            size_t n = r.content.size();
            size_t rlo = acc, rhi = acc + n;
            acc = rhi;
            if (rhi <= lo_c || rlo >= hi_c || r.content.empty()) continue;
            any = true;
            if (!(r.style.*flag)) all_set = false;
        }
    };

    bool any = false, all_set = true;
    for (int i = il; i <= ih; ++i) {
        size_t p0, c0, p1, c1;
        if (!range_for(i, leaves[i], p0, c0, p1, c1)) continue;
        for (size_t pi = p0; pi <= p1 && pi < leaves[i]->m_doc.paragraphs.size(); ++pi) {
            size_t a = pi == p0 ? c0 : 0;
            size_t b = pi == p1 ? c1 : leaves[i]->m_doc.paragraphs[pi]->byte_length();
            touch_run(leaves[i]->m_doc.paragraphs[pi].get(), a, b, any, all_set);
        }
    }
    bool value = any ? !all_set : true;
    for (int i = il; i <= ih; ++i) {
        HtmlText *ht = leaves[i];
        size_t p0, c0, p1, c1;
        if (!range_for(i, ht, p0, c0, p1, c1)) continue;
        for (size_t pi = p0; pi <= p1 && pi < ht->m_doc.paragraphs.size(); ++pi) {
            Paragraph *p = ht->m_doc.paragraphs[pi].get();
            size_t a = pi == p0 ? c0 : 0;
            size_t b = pi == p1 ? c1 : p->byte_length();
            if (a > b) continue;
            size_t ri_lo = p->split_run_at(a);
            size_t ri_hi = p->split_run_at(b);
            for (size_t ri = ri_lo; ri < ri_hi && ri < p->runs.size(); ++ri) {
                if (p->runs[ri].isImageRun) continue;
                p->runs[ri].style.*flag = value;
            }
        }
        ht->m_doc.markLayoutDirty();
        ht->m_measured_w = -1;
        ht->m_natural_w = -1;
        ht->m_min_w = -1;
    }
    note_edit();
    request_reflow();
    if (auto *f = dynamic_cast<HtmlText *>(m_focus_leaf))
        f->scroll_caret();
    if (Screen *s = screen()) s->redraw();
}

bool HtmlDocument::keyboard_event(int key, int, int action, int mods) {
    if ((mods & SYSTEM_COMMAND_MOD) == 0) return false;
    if (action != GLFW_PRESS &&
        !(action == GLFW_REPEAT && key == GLFW_KEY_V))
        return false;
    switch (key) {
    case GLFW_KEY_A:
        select_all_text();
        return true;
    case GLFW_KEY_C:
        copy_selection();
        return true;
    case GLFW_KEY_X:
        if (m_editable) {
            copy_selection();
            delete_selection();
        }
        return true;
    case GLFW_KEY_V:
        if (m_editable) paste_clipboard();
        return true;
    default:
        return false;
    }
}

void HtmlDocument::set_html(const std::string &html) {
    /* Kept until the first keystroke so an unedited draft round-trips. */
    m_source_html = html;
    m_edit_dirty = false;
    clear();

    if (!html_is_parseable(html)) {
        set_plain("This message could not be displayed: its formatting is "
                  "too large or too deeply nested to render safely.");
        return;
    }

    /* Light text on dark background -> dark mode link/code colors. */
    bool dark_text_is_light = (m_text.r + m_text.g + m_text.b) > 1.5f;
    Builder B;
    B.view = this;
    B.accent = dark_text_is_light ? nvgRGBA(110, 160, 255, 255)
                                  : nvgRGBA(10, 80, 220, 255);
    B.meta = m_meta;
    B.code_bg = dark_text_is_light ? nvgRGBA(50, 52, 62, 255)
                                   : nvgRGBA(228, 229, 236, 255);
    B.dark = dark_text_is_light;

    m_track_src = m_editable;
    GumboOutput *out = gumbo_parse(html.c_str());
    if (!out || !out->root) { relayout(); return; }
    elem_memo_clear(); // memo + GumboNode map scoped to this set_html build
    std::string css;
    collect_style_text(out->root, css);
    parse_stylesheet(css, B.sheet);
    Style base;
    base.fontSize = kHtmlBaseFontSize;
    base.fgColor  = m_text;
    build_children(this, &out->root->v.document.children, base, B, 0,
                   TextAlignment::Left);
    elem_memo_clear();
    gumbo_destroy_output(&kGumboDefaultOptions, out);
    for (SrcLeaf &sl : m_src_leaves)
        sl.snap = leaves_to_html({ static_cast<HtmlText *>(sl.leaf) });

    if (m_children.empty())
        new HtmlText(this, Document(), NVGcolor{ { { 0, 0, 0, 0 } } });
#ifdef DEBUG
    if (debug_draw()) {
        fprintf(stderr, "[trace] set_html done %p children=%zu parent=%p css_rules=%zu\n",
                (void *)this, m_children.size(), (void *)m_parent,
                B.sheet.rules.size());
        fprintf(stderr, "%s", debug_summary().c_str());
    }
#endif
    relayout();
}

void HtmlDocument::set_plain(const std::string &text) {
    clear();
    Document doc;
    Style normal;
    normal.fontSize = 17.0f;
    normal.fgColor  = m_text;

    std::string line;
    Paragraph *cur = nullptr;
    for (size_t i = 0; i <= text.size(); ++i) {
        char c = (i < text.size()) ? text[i] : '\n';
        if (c != '\n') { line += c; continue; }
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) { cur = nullptr; continue; }
        if (!cur) cur = doc.addParagraph();
        else      cur->addText(" ", normal);
        cur->addText(line, normal);
        line.clear();
    }
    if (doc.paragraphs.empty())
        doc.addParagraph();
    new HtmlText(this, std::move(doc), NVGcolor{ { { 0, 0, 0, 0 } } });
    relayout();
}

void HtmlDocument::set_document(Document &&doc) {
    clear();
    new HtmlText(this, std::move(doc), NVGcolor{ { { 0, 0, 0, 0 } } });
    relayout();
}

std::string HtmlDocument::debug_summary() const {
    std::string out;
    std::function<void(const Widget *, int)> walk = [&](const Widget *w, int d) {
        char line[256];
        std::snprintf(line, sizeof(line), "%*s(%d,%d %dx%d)",
                      d * 2, "", w->position().x(), w->position().y(),
                      w->size().x(), w->size().y());
        out += line;
        if (auto *hb = dynamic_cast<const HtmlBlock *>(w)) {
            char extra[96];
            std::snprintf(extra, sizeof(extra), "  [bg.a=%.2f r=%.0f]",
                          hb->m_bg.a, hb->m_radius);
            out += extra;
            if (!hb->m_link_url.empty())
                out += "  href=\"" + hb->m_link_url + "\"";
        }
        if (auto *ht = dynamic_cast<const HtmlText *>(w)) {
            std::string t;
            for (const auto &p : ht->m_doc.paragraphs) {
                if (p->isRule) { t += "<hr>"; continue; }
                if (p->isImage) { t += "<img>"; continue; }
                if (p->isBullet) t += "* ";
                t += p->plain_text();
                for (const Text &r : p->runs) {
                    char rs[200];
                    std::snprintf(rs, sizeof(rs),
                        " [fg=%.2f,%.2f,%.2f,%.2f bg=%.2f,%.2f,%.2f,%.2f %s%s%s%s%s sz=%.1f pad=%.0f,%.0f brd=%.1f]",
                        r.style.fgColor.r, r.style.fgColor.g,
                        r.style.fgColor.b, r.style.fgColor.a,
                        r.style.bgColor.r, r.style.bgColor.g,
                        r.style.bgColor.b, r.style.bgColor.a,
                        r.style.bold ? "b" : "", r.style.italic ? "i" : "",
                        r.style.underline ? "u" : "",
                        r.style.monospace ? "m" : "",
                        !r.linkUrl.empty() ? "L" : "",
                        r.style.fontSize, r.style.padX, r.style.padY,
                        r.style.borderWidth);
                    if (r.style.superscript) t += " sup";
                    t += rs;
                    if (!r.linkUrl.empty())
                        t += " href=\"" + r.linkUrl + "\"";
                }
                t += " | ";
            }
            if (t.size() > 2000) t = t.substr(0, 2000) + "...";
            out += "  \"" + t + "\"";
        }
        out += "\n";
        for (const Widget *c : w->children()) walk(c, d + 1);
    };
    walk(this, 0);
    return out;
}

void HtmlDocument::request_reflow() {
    // Coalesce: if already pending, don't spam redraw
    if (m_reflow_pending) return;
    // Oscillating content (see kReflowBudgetMax comment): stop asking for
    // more relayouts once the budget for this width/content is spent.
    if (m_reflow_budget <= 0) return;
    m_reflow_pending = true;
    if (Screen *s = screen())
        s->redraw();
}

void HtmlDocument::draw(NVGcontext *ctx) {
    if (nvgIsRecordingDisplayList(ctx))
        return;
    trace_draw("HtmlDocument", this);
    if (m_size.x() != m_reflow_budget_w) {
        // A real width change (resize/zoom) — give self-correction a
        // fresh budget to settle into the new width.
        m_reflow_budget_w = m_size.x();
        m_reflow_budget = kReflowBudgetMax;
    }
    if (m_reflow_pending) {
#ifdef DEBUG
        if (debug_draw()) fprintf(stderr, "[trace] HtmlDocument reflow\n");
#endif
        /* A leaf's measured height changed during the last paint.  Re-run
         * the ScrollPanel's layout BEFORE painting our subtree so every
         * widget below paints with consistent geometry (never relayout
         * mid-paint). */
        m_reflow_pending = false;
        --m_reflow_budget;
        if (m_parent) {
            /* Measure layout at logical 1.0 scale, never under a
             * ZoomScrollPanel's active zoom transform. */
            nvgSave(ctx);
            nvgResetTransform(ctx);
            m_parent->perform_layout(ctx);
            nvgRestore(ctx);
        }
    }
    /* Clip to our rect in parent (ScrollPanel) space. Widget::draw would
     * add another 2 saves per nested table; walk children ourselves. */
    int depth0 = nvgStateDepth(ctx);
    nvgSave(ctx);
    if (nvgStateDepth(ctx) <= depth0)
        return;
    nvgIntersectScissor(ctx, (float)m_pos.x(), (float)m_pos.y(),
                        (float)m_size.x(), (float)m_size.y());
    if (m_bg.a > 0.0f) {
        nvgBeginPath(ctx);
        nvgRect(ctx, (float)m_pos.x(), (float)m_pos.y(),
                (float)m_size.x(), (float)m_size.y());
        nvgFillColor(ctx, m_bg);
        nvgFill(ctx);
    }
    /* Visible Y window in HtmlDocument-local coordinates for viewport culling
     * when hosted in a ScrollPanel or ZoomScrollPanel (32px safety margin). */
    bool cull = false;
    int vis_y0 = 0, vis_y1 = 0;
    if (m_parent && m_parent->size().y() > 0) {
        if (auto *zsp = dynamic_cast<const ZoomScrollPanel *>(m_parent)) {
            double z = std::max(zsp->zoom(), 0.05);
            double py = zsp->pan_offset().y();
            vis_y0 = (int)std::floor(-py / z) - m_pos.y() - 32;
            vis_y1 = (int)std::ceil(((double)m_parent->size().y() - py) / z) - m_pos.y() + 32;
            cull = true;
        } else if (dynamic_cast<const ScrollPanel *>(m_parent)) {
            vis_y0 = -m_pos.y() - 32;
            vis_y1 = -m_pos.y() + m_parent->size().y() + 32;
            cull = true;
        }
    }
    nvgTranslate(ctx, (float)m_pos.x(), (float)m_pos.y());
    for (Widget *c : m_children) {
        if (!c->visible())
            continue;
        if (auto *hb = dynamic_cast<HtmlBlock *>(c)) {
            hb->draw_culled(ctx, vis_y0, vis_y1, cull);
        } else {
            if (cull && c->size().y() > 0 &&
                (c->position().y() + c->size().y() < vis_y0 ||
                 c->position().y() > vis_y1))
                continue;
            c->draw(ctx);
        }
    }
    nvgRestore(ctx);
}
