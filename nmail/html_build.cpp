/*
 * nmail/html_build.cpp — Gumbo DOM walk, inline Flow builder, and
 * HTML table / email layout heuristics.
 */
#include "html_internal.h"

namespace nmail_html {

// ---------------------------------------------------------------------------
// Flow: accumulates inline content into one Document (one HtmlText leaf).
// ---------------------------------------------------------------------------
struct Flow {
    Document       doc;
    Paragraph     *cur = nullptr;
    bool           cur_has_text = false;
    bool           pre = false;
    TextAlignment  align = TextAlignment::Left;
    /* Heading level of the element currently being walked. brk() keeps
     * it so a <br> inside <h1> starts another heading paragraph. */
    int            pending_header = 0;
    /* The last thing walked was a <br>: the next paragraph is a soft line
     * break (Paragraph::softBreak), not a new block. */
    bool           pending_br = false;

    Paragraph *para() {
        if (!cur) {
            cur = doc.addParagraph();
            cur->alignment = align;
            cur->headerLevel = pending_header;
            cur->softBreak = pending_br;
            cur_has_text = false;
            pending_br = false;
        }
        return cur;
    }
    /* End the current block: the next text starts a new paragraph.
     * Does not clear pending_header. */
    void brk() { cur = nullptr; cur_has_text = false; pending_br = false; }

    /* <br>: the next text goes on a new line of the same block, with no
     * paragraph gap.  The second <br> of <br><br> leaves a blank line in
     * the surrounding font, as browsers do.  A <br> right after a block
     * boundary keeps the existing paragraph gap and adds nothing. */
    void lineBreak(const Style &st) {
        if (!cur && !pending_br)
            return;
        if (!cur)
            para()->addText(Text("", st));
        brk();
        pending_br = true;
    }

    /* Inline image run (a small icon next to text) — see Text::image. */
    void emitImage(int image, float w, float h, std::string src) {
        Text t;
        t.isImageRun = true;
        t.image      = image;  // resolved id; commonly 0 (not loaded yet)
        t.image_w    = w;
        t.image_h    = h;
        t.image_src  = std::move(src);
        para()->addText(t);
        cur_has_text = true;
    }

    void emit(const std::string &raw0, const Style &st) {
        /* Zero-width format characters (ZWSP/ZWNJ/ZWJ/word joiner/BOM,
         * U+200B-200D, U+2060, U+FEFF) have no glyph in the UI font and
         * drew as a wide gap: LinkedIn's "1&zwnj;000 West Maude Avenue". */
        std::string raw;
        raw.reserve(raw0.size());
        for (size_t i = 0; i < raw0.size(); ++i) {
            const unsigned char *p = (const unsigned char *)raw0.data() + i;
            if (i + 2 < raw0.size() &&
                ((p[0] == 0xE2 && p[1] == 0x80 && p[2] >= 0x8B && p[2] <= 0x8D) ||
                 (p[0] == 0xE2 && p[1] == 0x81 && p[2] == 0xA0) ||
                 (p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF))) {
                i += 2;
                continue;
            }
            raw += raw0[i];
        }
        std::string t;
        if (pre) {
            t = raw;
        } else {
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
            /* No leading space at the start of a paragraph. */
            if (!cur_has_text && !t.empty() && t.front() == ' ')
                t.erase(0, 1);
        }
        if (t.empty()) return;
        if (st.allCaps) {
            for (char &c : t) c = (char)std::toupper((unsigned char)c);
        }
        Text text(t, st);
        if (!st.linkUrl.empty()) text.linkUrl = st.linkUrl;
        para()->addText(text);
        cur_has_text = true;
    }

    /* Anything worth turning into a widget? (whitespace-only runs between
     * block elements must not create empty leaves.) */
    bool has_content() const {
        for (const auto &p : doc.paragraphs) {
            if (p->isRule || p->isImage)
                return true;
            for (const Text &r : p->runs) {
                if (r.isImageRun)
                    return true;
                for (char c : r.content)
                    if (!std::isspace((unsigned char)c))
                        return true;
            }
        }
        return false;
    }
};

/* Custom / unknown tag name, lowercased. HTML5 slots like <nmail-widget>
 * arrive as GUMBO_TAG_UNKNOWN; original_tag holds the source spelling. */
std::string gumbo_tag_name(GumboElement *el) {
    if (el->tag != GUMBO_TAG_UNKNOWN) {
        const char *n = gumbo_normalized_tagname(el->tag);
        return n ? n : "";
    }
    GumboStringPiece t = el->original_tag;
    gumbo_tag_from_original_text(&t);
    if (!t.data || t.length == 0)
        return "";
    std::string n(t.data, t.length);
    for (char &c : n)
        c = (char)std::tolower((unsigned char)c);
    return n;
}

/* Host slot: <nmail-widget id="..."> or any element with data-nmail-widget. */
bool host_embed_id(GumboElement *el, std::string &id) {
    if (const char *d = attr(el, "data-nmail-widget")) {
        id = d;
        return !id.empty();
    }
    if (el->tag == GUMBO_TAG_UNKNOWN && gumbo_tag_name(el) == "nmail-widget") {
        const char *v = attr(el, "id");
        id = v ? v : "";
        return true;
    }
    return false;
}

void try_host_embed(Widget *container, GumboElement *el, const std::string &id,
                    Builder &B) {
    if (!B.view || !B.view->embed_widget)
        return;
    HtmlEmbedSpec spec;
    spec.id = id;
    for (unsigned i = 0; i < el->attributes.length; ++i) {
        GumboAttribute *a = (GumboAttribute *)el->attributes.data[i];
        if (a && a->name)
            spec.attrs.emplace_back(a->name, a->value ? a->value : "");
    }
    B.view->embed_widget(container, spec);
}

/* Column weight for grouping consecutive siblings into one flex row, or
 * 0 if `el` isn't a column at all:
 *  - MJML/CSS `width:N%` with N<100 — weight is the percentage.
 *  - `.mj-column-per-NN` class — weight is NN.
 *  - `display:table-cell` (CSS-table email layout, e.g. Unlayer's
 *    `.u-col-*`) — weight is the cascaded pixel width, which is usually
 *    set !important by a `@media (min-width:...)` block and can exceed
 *    99, unlike the percentage cases above.  A missing width still
 *    counts as a column (equal share) since the display alone is a
 *    deliberate side-by-side signal. */
float flex_column_pct(GumboElement *el, const Builder &B) {
    const BoxProps &box = elem_self_cascade(el, B).self_box;
    if (box.width_pct > 0.0f && box.width_pct < 99.0f)
        return box.width_pct;
    if (box.table_cell) {
        if (box.width_px > 0.0f) return box.width_px;
        // Unlayer: class "u-col-20" / "u-col-28" / "u-col-32" encodes % weight.
        // Also "u-col-25p33" -> 25.33 . Use it as weight so MENU/CATERING/ABOUT/LOCATIONS split 20/28/20/32.
        const char *cls = attr(el, "class");
        if (cls) {
            std::string s = trim_lower(cls);
            size_t q = s.find("u-col-");
            if (q != std::string::npos) {
                std::string tail = s.substr(q + 6);
                std::string num;
                for (char c : tail) { if (std::isdigit((unsigned char)c) || c=='p' || c=='.') num+=c; else break; }
                for (char &c : num) if (c=='p') c='.';
                char *e=nullptr; float v=strtof(num.c_str(), &e);
                if (e!=num.c_str() && css_finite(v) && v > 0.f && v < 200.f) return v;
            }
        }
        return 1.0f;
    }
    const char *cls = attr(el, "class");
    if (cls) {
        std::string s = trim_lower(cls);
        size_t p = s.find("mj-column-per-");
        if (p != std::string::npos) {
            int n = atoi(s.c_str() + p + 14);
            if (n > 0 && n < 100)
                return (float)n;
        }
        size_t q = s.find("u-col-");
        if (q != std::string::npos) {
            std::string tail = s.substr(q + 6);
            std::string num;
            for (char c : tail) { if (std::isdigit((unsigned char)c) || c=='p' || c=='.') num+=c; else break; }
            for (char &c : num) if (c=='p') c='.';
            char *e=nullptr; float v=strtof(num.c_str(), &e);
            if (e!=num.c_str() && css_finite(v) && v > 0.f) return v;
        }
    }
    return 0.0f;
}

/* PennyMac-style header nav: <ul><li style="float:left; width:N%">.
 * Two or more floated or %-width items belong on one row, not as a
 * vertical bullet list.  Also suppress bullets for nav rows so tiny
 * header links don't get stray bullets. */
bool list_is_nav_row(GumboElement *ul, const Builder &B) {
    int n = 0, side = 0;
    for (unsigned i = 0; i < ul->children.length; ++i) {
        GumboNode *cn = (GumboNode *)ul->children.data[i];
        if (cn->type != GUMBO_NODE_ELEMENT) continue;
        if (cn->v.element.tag != GUMBO_TAG_LI) continue;
        const ElemMemo &sc = elem_self_cascade(&cn->v.element, B);
        if (sc.self_display_none) continue;
        const BoxProps &box = sc.self_box;
        if (box.float_left || (box.width_pct > 0.0f && box.width_pct < 99.0f))
            ++side;
        ++n;
    }
    if (n >= 2 && side >= 2) return true;
    return n >= 2 && side >= 1 && n <= 6;
}

// Unused helper kept for reference; tight spacing now handled in Document::draw
// (image→short text / empty paragraph).  HtmlDocument root gap is 0 — inter-row
// spacing comes from per-row v-container-padding paddings only.

/* Marketing emails commonly ship each image twice: an Outlook-only copy
 * inside a plain "<!--[if mso]>...<![endif]-->" comment (invisible to
 * every real HTML parser, since a standard comment ends at the first
 * "-->") carrying real width/height, paired with a "downlevel-revealed"
 * "<!--[if !mso]><!-->...<!--<![endif]-->" wrapper around the <img> that
 * actually renders — whose own width/height rely on `height:auto` plus
 * the browser fetching the image to learn its natural size.  Mining the
 * mso-only copy's attributes as a size hint lets layout reserve the
 * right space before (or without) fetching the real bytes. */
bool mso_comment_img_size(const std::string &comment, float &w, float &h) {
    if (comment.find("mso") == std::string::npos)
        return false;
    size_t img = comment.find("<img");
    if (img == std::string::npos)
        return false;
    size_t tag_end = comment.find('>', img);
    std::string tag = comment.substr(img, (tag_end == std::string::npos
                                            ? comment.size() : tag_end) - img);
    auto find_num = [&](const char *key) -> float {
        size_t p = tag.find(key);
        if (p == std::string::npos) return 0.0f;
        p += std::strlen(key);
        while (p < tag.size() && (tag[p] == '"' || tag[p] == '\''))
            ++p;
        char *e = nullptr;
        float v = strtof(tag.c_str() + p, &e);
        if (e == tag.c_str() + p || !css_finite(v) || v <= 0.f || v > 5000.f) return 0.f;
        return v;
    };
    w = find_num("width=");
    h = find_num("height=");
    return w > 0.0f && h > 0.0f;
}

/* Scan the (few) siblings immediately before `node` for the mso-only
 * comment described above.  The downlevel-reveal trick puts an empty
 * "[if !mso]><!" comment directly before the real <img>, so the actual
 * "[if mso]" comment sits one step further back. */
bool mso_size_hint(GumboNode *node, float &w, float &h) {
    GumboNode *parent = node->parent;
    if (!parent || parent->type != GUMBO_NODE_ELEMENT)
        return false;
    GumboVector *kids = &parent->v.element.children;
    size_t idx = node->index_within_parent;
    for (size_t back = 1; back <= 3 && back <= idx; ++back) {
        GumboNode *sib = (GumboNode *)kids->data[idx - back];
        if (sib->type == GUMBO_NODE_WHITESPACE)
            continue;
        if (sib->type != GUMBO_NODE_COMMENT)
            break;
        if (mso_comment_img_size(sib->v.text.text, w, h))
            return true;
    }
    return false;
}

/* hint_w/hint_h: intrinsic size mined from a paired Outlook-only
 * "[if mso]" comment (see mso_comment_img_size) when the real <img> only
 * gives a width and leans on `height:auto` + the browser's own fetch to
 * learn the rest.  Used only as a last resort, below the real attributes
 * and any loaded pixels. */
void size_html_image(GumboElement *el, const Builder &B,
                     const HtmlImageInfo &ri, float &pw, float &ph,
                     float hint_w = 0.0f, float hint_h = 0.0f,
                     bool *display_block = nullptr,
                     float *radius = nullptr) {
    BoxProps box;
    Style dummy;
    TextAlignment a = TextAlignment::Left;
    apply_cascade(el, dummy, a, B, &box);
    if (display_block)
        *display_block = box.display_block;
    if (radius)
        *radius = box.radius_px;

    const char *wattr = attr(el, "width");
    const char *hattr = attr(el, "height");
    auto safe_parse = [](const char *s)->float{
        if(!s||!*s) return 0.f;
        char *e=nullptr; float v=strtof(s,&e);
        if(e==s || !css_finite(v) || v<0.f || v>5000.f) return 0.f;
        return v;
    };
    float aw = safe_parse(wattr);
    float ah = safe_parse(hattr);
    if (box.width_px > 0.0f)  aw = box.width_px;
    if (box.height_px > 0.0f) ah = box.height_px;

    float aspect = 0.0f;
    if (ri.w > 0.0f && ri.h > 0.0f)
        aspect = ri.h / ri.w;
    else if (aw > 0.0f && ah > 0.0f)
        aspect = ah / aw;
    else if (hint_w > 0.0f && hint_h > 0.0f)
        aspect = hint_h / hint_w;

    float maxw = box.max_width_px;
    float maxh = box.max_height_px;
    if (aw > 0.0f && maxw > 0.0f && aw > maxw) {
        if (aspect > 0.0f) ah = maxw * aspect;
        aw = maxw;
    }
    if (ah > 0.0f && maxh > 0.0f && ah > maxh) {
        if (aspect > 0.0f) aw = maxh / aspect;
        ah = maxh;
    }
    if (aw <= 0.0f && ah > 0.0f && aspect > 0.0f)
        aw = ah / aspect;
    if (ah <= 0.0f && aw > 0.0f && aspect > 0.0f)
        ah = aw * aspect;

    if (aw <= 0.0f && ah <= 0.0f) {
        if (ri.w > 0.0f && ri.h > 0.0f) {
            aw = ri.w;
            ah = ri.h;
            if (aw > 600.0f) {
                ah *= 600.0f / aw;
                aw = 600.0f;
            }
        } else if (hint_w > 0.0f && hint_h > 0.0f) {
            aw = hint_w;
            ah = hint_h;
            if (aw > 600.0f) {
                ah *= 600.0f / aw;
                aw = 600.0f;
            }
        } else {
            aw = 160.0f;
            ah = 100.0f;
        }
        /* max-width/max-height bound the intrinsic size too: priceline's
         * width="auto" icons (max-width:24px; max-height:24px) drew at
         * their full bitmap size. */
        if (aspect <= 0.0f && aw > 0.0f)
            aspect = ah / aw;
        if (maxw > 0.0f && aw > maxw) {
            ah = aspect > 0.0f ? maxw * aspect : ah;
            aw = maxw;
        }
        if (maxh > 0.0f && ah > maxh) {
            aw = aspect > 0.0f ? maxh / aspect : aw;
            ah = maxh;
        }
    }
    pw = aw;
    ph = ah;
}

bool element_is_hidden(GumboElement *el, const Builder &B) {
    return elem_self_cascade(el, B).self_display_none;
}

/* Chromium maps a NON-table element's align="center"/"right" attribute to
 * text-align:-webkit-center / -webkit-right, which — unlike plain CSS
 * text-align — also aligns BLOCK-level children that don't span the full
 * width (the max-width wrapper div around a centered logo or emoji strip,
 * the 188px security stamp table inside a 367px align="right" cell).
 * align= on a <table> means margin:auto instead (handled in the TABLE
 * case), and any CSS text-align on an element overrides the inherited
 * -webkit- value, so only the attribute on non-table ancestors counts.
 * Walk up from `node` and let the nearest such signal decide. */
enum class WebkitAlign { None, Center, Right };
WebkitAlign ancestor_webkit_align(GumboNode *node) {
    for (GumboNode *p = node->parent; p; p = p->parent) {
        if (p->type != GUMBO_NODE_ELEMENT)
            continue;
        GumboElement *pe = &p->v.element;
        GumboTag t = pe->tag;
        if (t == GUMBO_TAG_TABLE || t == GUMBO_TAG_THEAD ||
            t == GUMBO_TAG_TBODY || t == GUMBO_TAG_TFOOT)
            continue;   /* table align= is margin:auto, not inherited */
        const char *style = attr(pe, "style");
        if (style && std::string(style).find("text-align") != std::string::npos)
            return WebkitAlign::None;   /* plain CSS text-align beats the attribute */
        if (const char *a = attr(pe, "align")) {
            std::string v = trim_lower(a);
            if (v == "center")
                return WebkitAlign::Center;
            if (v == "right")
                return WebkitAlign::Right;
            return WebkitAlign::None;
        }
    }
    return WebkitAlign::None;
}

void walk_inline(GumboNode *node, Style st, Flow &F, Builder &B,
                 int list_depth, int depth=0);
NVGcolor block_background(GumboElement *el, const Builder &B);

void walk_inline_children(GumboVector *kids, Style st, Flow &F, Builder &B,
                          int list_depth, int depth) {
    if (depth > 80) return;
    for (unsigned i = 0; i < kids->length; ++i)
        walk_inline((GumboNode *)kids->data[i], st, F, B, list_depth, depth+1);
}

/* Tags whose subtree is a real container widget (handled in
 * build_children, never inside a text flow). */
bool is_container_tag(GumboTag t) {
    switch (t) {
    case GUMBO_TAG_DIV:     case GUMBO_TAG_SECTION: case GUMBO_TAG_ARTICLE:
    case GUMBO_TAG_HEADER:  case GUMBO_TAG_FOOTER:  case GUMBO_TAG_MAIN:
    case GUMBO_TAG_ASIDE:   case GUMBO_TAG_NAV:     case GUMBO_TAG_CENTER:
    case GUMBO_TAG_FIGURE:  case GUMBO_TAG_FIGCAPTION:
    case GUMBO_TAG_FIELDSET: case GUMBO_TAG_FORM:   case GUMBO_TAG_DL:
    case GUMBO_TAG_TABLE:   case GUMBO_TAG_TBODY:   case GUMBO_TAG_THEAD:
    case GUMBO_TAG_TFOOT:   case GUMBO_TAG_TR:      case GUMBO_TAG_TD:
    case GUMBO_TAG_TH:      case GUMBO_TAG_CAPTION:
    case GUMBO_TAG_HTML:    case GUMBO_TAG_BODY:
    case GUMBO_TAG_UL:      case GUMBO_TAG_OL:
        return true;
    default:
        return false;
    }
}

bool is_skipped_tag(GumboTag t) {
    switch (t) {
    case GUMBO_TAG_SCRIPT:   case GUMBO_TAG_STYLE:  case GUMBO_TAG_HEAD:
    case GUMBO_TAG_TITLE:    case GUMBO_TAG_NOSCRIPT: case GUMBO_TAG_TEMPLATE:
    case GUMBO_TAG_IFRAME:   case GUMBO_TAG_OBJECT: case GUMBO_TAG_EMBED:
    case GUMBO_TAG_APPLET:   case GUMBO_TAG_BASE:   case GUMBO_TAG_LINK:
    case GUMBO_TAG_META:
        return true;
    default:
        return false;
    }
}

/* `<a>` is normally inline (a run of styled/underlined text handled by
 * walk_inline), but HTML5 also allows it to wrap block content — email
 * templates use exactly that to make a whole photo tile clickable
 * (`<a href=..><div style="width:...;background-image:..."></div></a>`).
 * walk_inline has no Widget to hang a box on, so a div nested that way
 * would silently lose its size/background and get flattened into the
 * surrounding text flow (only its own inline children survive).  Detect
 * that shape so build_children can route it like a <div> instead. */
bool element_has_block_child(GumboElement *el) {
    for (unsigned i = 0; i < el->children.length; ++i) {
        GumboNode *cn = (GumboNode *)el->children.data[i];
        if (cn->type != GUMBO_NODE_ELEMENT)
            continue;
        GumboTag ct = cn->v.element.tag;
        if (is_container_tag(ct) && !is_skipped_tag(ct))
            return true;
    }
    return false;
}

void walk_inline(GumboNode *node, Style st, Flow &F, Builder &B,
                 int list_depth, int depth) {
    if (depth > 80) return;
    if (node->type == GUMBO_NODE_TEXT || node->type == GUMBO_NODE_CDATA) {
        F.emit(node->v.text.text, st);
        return;
    }
    if (node->type == GUMBO_NODE_WHITESPACE) {
        F.emit(" ", st);
        return;
    }
    if (node->type == GUMBO_NODE_DOCUMENT) {
        walk_inline_children(&node->v.document.children, st, F, B, list_depth, depth+1);
        return;
    }
    if (node->type != GUMBO_NODE_ELEMENT)
        return;   // comments, doctypes

    GumboElement *el = &node->v.element;
    GumboTag tag = el->tag;

    if (is_skipped_tag(tag))
        return;
    if (element_is_hidden(el, B))
        return;

    switch (tag) {
    case GUMBO_TAG_BR:
        F.lineBreak(st);
        return;
    case GUMBO_TAG_HR: {
        F.brk();
        Paragraph *rp = F.doc.addParagraph();
        rp->isRule = true;
        /* An HTML <hr> spans its container, painted in its CSS color
         * (LinkedIn's footer: height:1px; background-color:#e0dfdd). */
        rp->ruleWidth = 1.0f;
        Style hs;
        TextAlignment ha = TextAlignment::Left;
        BoxProps hb;
        apply_cascade(el, hs, ha, B, &hb);
        NVGcolor bg = block_background(el, B);
        if (bg.a > 0.0f)
            rp->ruleColor = bg;
        else if (hs.borderWidth > 0.0f && hs.borderColor.a > 0.0f)
            rp->ruleColor = hs.borderColor;
        if (hb.height_px > 0.0f && hb.height_px <= 8.0f)
            rp->ruleThickness = hb.height_px;
        F.brk();
        return;
    }
    case GUMBO_TAG_IMG: {
        const char *src = attr(el, "src");
        const char *alt = attr(el, "alt");
        /* Strip surrounding whitespace/newlines like a real URL parser:
         * marketing mail generators emit <img src="\n\nhttps://...\n\n">
         * and the untrimmed string silently failed every scheme check
         * below, so the image never fetched or painted (backmarket hero
         * banner). */
        std::string s = src ? trim(src) : std::string();
        if (!s.empty()) {
            /* width="0" height="0" read-receipt pixel: skip it entirely —
             * the unknown-size fallback in size_html_image() would
             * otherwise draw a stray 160x100 placeholder box. */
            const char *w0 = attr(el, "width");
            const char *h0 = attr(el, "height");
            if (w0 && h0 && trim(w0) == "0" && trim(h0) == "0")
                return;
            if (s.rfind("http://", 0) == 0 || s.rfind("https://", 0) == 0)
                B.view->note_remote_image();
            HtmlImageInfo ri;
            if (B.view->image_resolver)
                ri = B.view->image_resolver(s);

            float hint_w = 0.0f, hint_h = 0.0f;
            mso_size_hint(node, hint_w, hint_h);
            float pw = 0.0f, ph = 0.0f, radius = 0.0f;
            bool display_block = false;
            size_html_image(el, B, ri, pw, ph, hint_w, hint_h, &display_block,
                            &radius);

            /* Icons stay in the text flow, and so do other short images
             * that aren't display:block: a browser sets LinkedIn's App
             * Store / Google Play badges (120x40, 134x40) side by side on
             * one line, not one per line. */
            constexpr float kInlineIconMaxPx = 32.0f;
            constexpr float kInlineMaxH = 48.0f, kInlineMaxW = 200.0f;
            if (pw > 0.0f && ph > 0.0f &&
                ((pw <= kInlineIconMaxPx && ph <= kInlineIconMaxPx) ||
                 (!display_block && pw <= kInlineMaxW && ph <= kInlineMaxH))) {
                /* The run carries the surrounding inline style: a line's
                 * pill background is painted from its first run, and
                 * priceline's green "✓ Added" pill starts with the
                 * checkmark image. */
                const BoxProps &img_box = elem_self_cascade(el, B).self_box;
                if (F.cur_has_text && img_box.pad_l > 0.5f)
                    F.emit(" ", st);
                Text t(std::string(), st);
                t.isImageRun = true;
                t.image = ri.id; t.image_w = pw; t.image_h = ph; t.image_src = s;
                t.image_radius = radius;
                /* display:block, vertical-align:bottom, or a parent cell with
                 * line-height:0 suppresses the trailing line-box gap under an
                 * inline image (USAA's 8x29 lock slices, Instagram's 21x8 red
                 * pointer triangle sitting flush on top of its pill). */
                bool parent_zero_lh = node->parent &&
                    node->parent->type == GUMBO_NODE_ELEMENT &&
                    elem_self_cascade(&node->parent->v.element, B).self_box.zero_line_height;
                if (display_block || parent_zero_lh || img_box.cell_valign == 'b')
                    t.style.lineHeight = ph;
                if (!st.linkUrl.empty()) t.linkUrl = st.linkUrl;
                F.para()->addText(t); F.cur_has_text = true;
                if (img_box.pad_r > 0.5f)
                    F.emit(" ", st);
                return;
            }

            F.brk();
            Paragraph *ip = F.doc.addParagraph();
            ip->isImage   = true;
            ip->alignment = F.align;
            ip->image     = ri.id;
            ip->image_w   = pw;
            ip->image_h   = ph;
            ip->image_radius = radius;
            ip->image_src = std::move(s);
            if (!st.linkUrl.empty()) ip->linkUrl = st.linkUrl;
            F.brk();
            return;
        }
        Style ms = st;
        ms.fgColor = B.meta;
        if (alt && alt[0])
            F.emit(std::string("[image: ") + alt + "]", ms);
        return;
    }
    default:
        break;
    }

    /* Block-level text elements handled inside the flow: paragraph break
     * before and after, style adjustments for the subtree. */
    bool block = false;
    TextAlignment save_align = F.align;
    switch (tag) {
    case GUMBO_TAG_P:    case GUMBO_TAG_ADDRESS:
    case GUMBO_TAG_DT:   case GUMBO_TAG_DD:
    case GUMBO_TAG_H1:   case GUMBO_TAG_H2:  case GUMBO_TAG_H3:
    case GUMBO_TAG_H4:   case GUMBO_TAG_H5:  case GUMBO_TAG_H6:
    case GUMBO_TAG_PRE:  case GUMBO_TAG_BLOCKQUOTE:
    case GUMBO_TAG_UL:   case GUMBO_TAG_OL:  case GUMBO_TAG_LI:
    case GUMBO_TAG_LISTING:
        block = true;
        break;
    default:
        break;
    }
    if (block) F.brk();

    int saved_header = F.pending_header;
    switch (tag) {
    case GUMBO_TAG_B: case GUMBO_TAG_STRONG:
        st.bold = true; break;
    case GUMBO_TAG_I: case GUMBO_TAG_EM: case GUMBO_TAG_CITE: case GUMBO_TAG_DFN:
        st.italic = true; break;
    case GUMBO_TAG_U: case GUMBO_TAG_INS:
        st.underline = true; break;
    case GUMBO_TAG_S: case GUMBO_TAG_STRIKE: case GUMBO_TAG_DEL:
        st.strike = true; break;
    case GUMBO_TAG_CODE: case GUMBO_TAG_TT: case GUMBO_TAG_KBD:
    case GUMBO_TAG_SAMP: case GUMBO_TAG_VAR:
        st.monospace = true;
        st.bgColor = B.code_bg;
        break;
    case GUMBO_TAG_PRE: case GUMBO_TAG_LISTING: {
        st.monospace = true;
        st.bgColor = B.code_bg;
        apply_cascade(el, st, F.align, B, nullptr, node);
        bool pre_save = F.pre;
        F.pre = true;
        walk_inline_children(&el->children, st, F, B, list_depth, depth+1);
        F.pre = pre_save;
        F.brk();
        return;
    }
    case GUMBO_TAG_A: {
        st.fgColor = B.accent;
        st.underline = true;
        const char *href = attr(el, "href");
        if (href && href[0]) st.linkUrl = href;
        break;
    }
    case GUMBO_TAG_H1: st.bold = true; st.fontSize *= 1.6f; F.pending_header = 1; break;
    case GUMBO_TAG_H2: st.bold = true; st.fontSize *= 1.4f; F.pending_header = 2; break;
    case GUMBO_TAG_H3: st.bold = true; st.fontSize *= 1.2f; F.pending_header = 3; break;
    case GUMBO_TAG_H4: st.bold = true; st.fontSize *= 1.1f; F.pending_header = 4; break;
    case GUMBO_TAG_H5: st.bold = true; st.fontSize *= 1.1f; F.pending_header = 5; break;
    case GUMBO_TAG_H6: st.bold = true; st.fontSize *= 1.1f; F.pending_header = 6; break;
    case GUMBO_TAG_BLOCKQUOTE:
        st.italic = true;
        st.fgColor = B.meta;
        break;
    case GUMBO_TAG_SUP:
        st.superscript = true;
        st.fontSize *= 0.65f;
        break;
    case GUMBO_TAG_SMALL: st.fontSize *= 0.85f; break;
    case GUMBO_TAG_BIG:   st.fontSize *= 1.2f;  break;
    case GUMBO_TAG_UL:
    case GUMBO_TAG_OL:
        list_depth++;
        break;
    case GUMBO_TAG_LI:
        F.para();
        F.cur->isBullet   = true;
        F.cur->leftIndent = 16.0f * (float)std::max(list_depth, 1);
        break;
    case GUMBO_TAG_FONT: {
        const char *col = attr(el, "color");
        if (col) {
            bool ok = false;
            NVGcolor c = parse_html_color(col, ok);
            if (ok) st.fgColor = c;
        }
        const char *sz = attr(el, "size");
        if (sz && sz[0]) {
            /* Legacy 1..7 scale, 3 ~ base size. */
            int n = atoi(sz);
            static const float scale[8] = { 0, 0.65f, 0.8f, 1.0f, 1.2f,
                                            1.45f, 1.8f, 2.2f };
            if (n >= 1 && n <= 7)
                st.fontSize = kHtmlBaseFontSize * scale[n];
        }
        break;
    }
    default:
        break;
    }

    apply_cascade(el, st, F.align, B, nullptr, node);
    if (tag == GUMBO_TAG_SPAN || tag == GUMBO_TAG_FONT ||
        tag == GUMBO_TAG_LABEL) {
        const char *css = attr(el, "style");
        if (css) {
            std::string l = trim_lower(css);
            if (l.find("vertical-align:top") != std::string::npos ||
                l.find("vertical-align: top") != std::string::npos ||
                l.find("vertical-align:super") != std::string::npos)
                st.superscript = true;
            // else: apply_cascade already handled vertical-align:middle → st.verticalMiddle
        }
    }

    // P0-4: inline <a>/<span> that paints a pill (bg + pad/border/radius) must
    // become a block box to get FlexLayout Center/Center.  Otherwise
    // background is per-word and sits on baseline.
    bool inline_pill = (tag == GUMBO_TAG_A || tag == GUMBO_TAG_SPAN || tag == GUMBO_TAG_FONT || tag == GUMBO_TAG_LABEL)
        && st.bgColor.a > 0.02f && (st.padX > 0.5f || st.padY > 0.5f || st.borderWidth > 0.5f);
    // Also promote if width/height or border-radius was set via CSS box
    if (!inline_pill && (tag == GUMBO_TAG_A || tag == GUMBO_TAG_SPAN)) {
        BoxProps bp; Style d2; TextAlignment aa = TextAlignment::Left;
        apply_cascade(el, d2, aa, B, &bp, node);
        if (d2.bgColor.a > 0.02f && (bp.radius_px > 0.5f || bp.pad_x > 0.5f || bp.pad_y > 0.5f))
            inline_pill = true;
    }
    if (inline_pill && !block) {
        // Flush current flow into its own HtmlText, then create a centered pill block
        // NOTE: walk_inline has no container Widget — the pill must live inside the
        // current Flow's HtmlText would not get centering.  Instead we force a
        // break so the pill's box is handled by build_children's default:
        // when this node returns, its children will have been emitted as text.
        // To get block centering we mark the paragraph's alignment and use a
        // pill Style that produces a single-run pill.  For now, keep it inline but
        // ensure verticalMiddle is set so Document centers it in lineHeight.
        st.verticalMiddle = true;
        if (st.lineHeight == 0.f) {
            float lh = st.fontSize + st.padY * 2.f + st.borderWidth * 2.f;
            st.lineHeight = std::max(lh, st.fontSize * 1.0f + 8.f);
        }
    }

    walk_inline_children(&el->children, st, F, B, list_depth, depth+1);

    F.pending_header = saved_header;
    F.align = save_align;
    if (block) F.brk();
}

/* Create a container widget (column flex by default) under `parent`. */
HtmlBlock *make_block(Widget *parent, FlexDirection dir, int gap,
                      AlignItems align = AlignItems::Stretch) {
    HtmlBlock *w = new HtmlBlock(parent);
    w->set_layout(new FlexLayout(dir, JustifyContent::FlexStart,
                                 align, 0, gap));
    /* set_layout() makes any container a retained display-list cache root.
     * HTML content is far too dynamic for that: baked packets (text, link
     * underlines, bg rects, baked child scissor rects) were being replayed
     * at stale coordinates all over the window.  Live-paint every frame
     * instead, like the TextEditor viewer did. */
    w->set_live(true);
    return w;
}

/* Presentational background for a block: CSS rules, bgcolor attribute,
 * and inline style="". */
NVGcolor block_background(GumboElement *el, const Builder &B) {
    return elem_self_cascade(el, B).self_bg;
}

int count_row_cells(GumboElement *tr) {
    int n = 0;
    for (unsigned i = 0; i < tr->children.length; ++i) {
        GumboNode *cn = (GumboNode *)tr->children.data[i];
        if (cn->type != GUMBO_NODE_ELEMENT) continue;
        GumboTag t = cn->v.element.tag;
        if (t == GUMBO_TAG_TD || t == GUMBO_TAG_TH)
            ++n;
    }
    return n;
}

/* True if a cell has no element children and no non-whitespace text —
 * an Outlook/table-shim spacer <td></td>.  These must not compete for
 * an equal share of auto_grow: a content cell sitting next to two empty
 * ones (a common "icon | spacer | spacer" pattern) would otherwise get
 * squeezed to a third of the row instead of its own natural size. */
bool cell_is_empty(GumboElement *ce) {
    for (unsigned i = 0; i < ce->children.length; ++i) {
        GumboNode *cn = (GumboNode *)ce->children.data[i];
        if (cn->type == GUMBO_NODE_ELEMENT)
            return false;
        if (cn->type == GUMBO_NODE_TEXT) {
            for (const char *p = cn->v.text.text; *p; ++p)
                if (!std::isspace((unsigned char)*p))
                    return false;
        }
    }
    return true;
}

/* True if `el`'s HTML `width=` attribute explicitly asks for shrink-to-
 * content sizing: a fixed pixel value, or the literal "auto".  This is
 * the author's own signal that the table isn't meant to stretch — e.g.
 * a `width="342px"` avatar wrapper or a `width="auto"` notification
 * "pill" — as opposed to a table with no width attribute at all, which
 * usually holds flowing paragraph text that needs the row's full width
 * to wrap (HtmlText reports 0 preferred width and relies on being
 * *stretched*, so shrink-wrapping it via AlignItems::Center would
 * collapse it to nothing). */
bool has_explicit_shrink_width(GumboElement *el) {
    const char *w = attr(el, "width");
    if (!w || !w[0])
        return false;
    std::string v = trim_lower(w);
    if (v.empty())
        return false;  // whitespace-only width attribute: v.back() would be UB
    return v.back() != '%' && v != "100";  // bare "100" means 100%, not 100px
}

/* True if `td` contains nothing but a single nested <table> — the
 * "double table" idiom some email templates use to re-center content
 * for Outlook (<table width=N style="margin:auto"><tr><td><table>...
 * real content...</table></td></tr></table>).  Such a cell has no
 * layout identity of its own; it's a transparent re-wrap of its one
 * child table. */
bool cell_is_table_passthrough(GumboElement *td) {
    GumboNode *only = nullptr;
    for (unsigned i = 0; i < td->children.length; ++i) {
        GumboNode *cn = (GumboNode *)td->children.data[i];
        if (cn->type == GUMBO_NODE_WHITESPACE || cn->type == GUMBO_NODE_COMMENT)
            continue;
        if (cn->type == GUMBO_NODE_TEXT) {
            for (const char *p = cn->v.text.text; *p; ++p)
                if (!std::isspace((unsigned char)*p)) return false;
            continue;
        }
        if (cn->type != GUMBO_NODE_ELEMENT || only)
            return false;
        only = cn;
    }
    return only && only->v.element.tag == GUMBO_TAG_TABLE;
}

/* True if any <tr> belonging to THIS table (not a nested <table>, which
 * has its own independent layout context — e.g. the pill's tiny inner
 * icon+"1" table) has more than one real cell: a column grid (a photo
 * row, a caption's own layout table) whose cells are sized by
 * proportional flex-grow at *layout* time, not by summing children
 * bottom-up.  Their reported preferred size is near zero (grow-based
 * cells carry flex-basis 0), so shrink-wrapping the table via
 * AlignItems::Center — fine for a single-column table like an avatar or
 * a notification "pill" — collapses a grid to a sliver.
 *
 * A cell that's nothing but a re-wrapping <table> (see
 * cell_is_table_passthrough) isn't a real boundary — keep looking inside
 * it for the grid it forwards to, instead of stopping and reporting "no
 * grid here" for what is really just an Outlook centering wrapper. */
int cell_px_width(GumboElement *el, const Builder &B);

/* Every cell of every row of this table (not nested ones) has a pixel
 * width — its width is just their sum, so shrink-wrapping it can't
 * collapse anything (priceline's 58/20/58px social icon strip). */
bool table_cells_all_fixed(GumboNode *node, const Builder &B, int depth = 0) {
    if (node->type != GUMBO_NODE_ELEMENT || depth > 4)
        return false;
    GumboElement *el = &node->v.element;
    bool any = false;
    for (unsigned i = 0; i < el->children.length; ++i) {
        GumboNode *cn = (GumboNode *)el->children.data[i];
        if (cn->type != GUMBO_NODE_ELEMENT)
            continue;
        GumboElement *ce = &cn->v.element;
        if (ce->tag == GUMBO_TAG_TBODY || ce->tag == GUMBO_TAG_THEAD ||
            ce->tag == GUMBO_TAG_TFOOT) {
            if (!table_cells_all_fixed(cn, B, depth + 1))
                return false;
            any = true;
        } else if (ce->tag == GUMBO_TAG_TR) {
            for (unsigned j = 0; j < ce->children.length; ++j) {
                GumboNode *td = (GumboNode *)ce->children.data[j];
                if (td->type != GUMBO_NODE_ELEMENT)
                    continue;
                GumboTag t = td->v.element.tag;
                if (t != GUMBO_TAG_TD && t != GUMBO_TAG_TH)
                    continue;
                if (cell_px_width(&td->v.element, B) <= 0)
                    return false;
                any = true;
            }
        }
    }
    return any;
}

bool table_has_multicell_row(GumboNode *node, bool is_root = true, int depth = 0) {
    if (node->type != GUMBO_NODE_ELEMENT || depth > 200)
        return false;
    GumboElement *el = &node->v.element;
    if (!is_root && el->tag == GUMBO_TAG_TABLE)
        return false;
    if (el->tag == GUMBO_TAG_TR && count_row_cells(el) > 1)
        return true;
    if ((el->tag == GUMBO_TAG_TD || el->tag == GUMBO_TAG_TH) &&
        cell_is_table_passthrough(el)) {
        for (unsigned i = 0; i < el->children.length; ++i) {
            GumboNode *cn = (GumboNode *)el->children.data[i];
            if (cn->type == GUMBO_NODE_ELEMENT && cn->v.element.tag == GUMBO_TAG_TABLE)
                return table_has_multicell_row(cn, true, depth + 1);
        }
        return false;
    }
    for (unsigned i = 0; i < el->children.length; ++i)
        if (table_has_multicell_row((GumboNode *)el->children.data[i], false, depth + 1))
            return true;
    return false;
}

bool container_is_column(const Widget *w) {
    if (!w || !w->layout())
        return true;
    if (auto *fl = dynamic_cast<const FlexLayout *>(w->layout())) {
        FlexDirection d = fl->direction();
        return d == FlexDirection::Column || d == FlexDirection::ColumnReverse;
    }
    return true;
}

bool element_is_full_width(GumboElement *el, const Builder &B) {
    const char *w = attr(el, "width");
    if (w) {
        std::string v = trim_lower(w);
        if (v == "100%" || v == "100")
            return true;
    }
    return elem_self_cascade(el, B).self_box.width_pct >= 99.0f;
}

/* An inline-block whose content is a width=100% table: the table asks to
 * fill, so the box is as wide as its container rather than shrink-wrapped
 * (LinkedIn wraps every post card in <a style="display:inline-block">;
 * shrink-wrapping let the card's text push it past the 512px column). */
bool wraps_full_width_table(GumboElement *el, const Builder &B) {
    for (unsigned i = 0; i < el->children.length; ++i) {
        GumboNode *cn = (GumboNode *)el->children.data[i];
        if (cn->type != GUMBO_NODE_ELEMENT)
            continue;
        return cn->v.element.tag == GUMBO_TAG_TABLE &&
               element_is_full_width(&cn->v.element, B);
    }
    return false;
}

void element_box(GumboElement *el, const Builder &B, BoxProps &box) {
    box = elem_self_cascade(el, B).self_box;
}

/* <td style="line-height:0">&nbsp;</td>: an Outlook spacer whose only
 * line box is 0px tall, so the cell is exactly its height= (the 7px
 * bottom row of the USAA stamp).  Built as a text leaf, the &nbsp; made
 * it a full line of body text. */
bool cell_is_zero_line_spacer(GumboElement *ce, const Builder &B) {
    for (unsigned i = 0; i < ce->children.length; ++i) {
        GumboNode *cn = (GumboNode *)ce->children.data[i];
        if (cn->type == GUMBO_NODE_ELEMENT)
            return false;
        if (cn->type != GUMBO_NODE_TEXT)
            continue;
        for (const unsigned char *p = (const unsigned char *)cn->v.text.text; *p; ++p) {
            if (p[0] == 0xC2 && p[1] == 0xA0) { ++p; continue; }  // &nbsp;
            if (!std::isspace(*p))
                return false;
        }
    }
    return elem_self_cascade(ce, B).self_box.zero_line_height;
}

/* display:inline-block (inline-table, inline-flex) box with its own
 * pixel width — flows beside its siblings (see InlineFlowLayout). */
bool is_sized_inline_block(GumboElement *e, const Builder &B) {
    if (!is_container_tag(e->tag) || is_skipped_tag(e->tag) ||
        e->tag == GUMBO_TAG_TD || e->tag == GUMBO_TAG_TH || e->tag == GUMBO_TAG_TR)
        return false;
    BoxProps b;
    element_box(e, B, b);
    if (!b.inline_flex)
        return false;
    if (b.width_px > 0.0f && b.width_pct <= 0.0f)
        return true;
    if (b.width_pct > 0.0f)
        return false;
    const char *w = attr(e, "width");
    if (!w)
        return false;
    char *end = nullptr;
    float v = std::strtof(w, &end);
    std::string unit = end ? trim_lower(end) : std::string();
    return end != w && v > 1.0f && (unit.empty() || unit == "px");
}

/* A visible CSS border on the element itself (see decorate_block). */
bool element_has_border(GumboElement *el, const Builder &B) {
    const ElemMemo &sc = elem_self_cascade(el, B);
    return sc.self_border_w > 0.0f && sc.self_border_color.a > 0.0f;
}

int element_height_px(GumboElement *el, const BoxProps &box) {
    if (box.height_px > 1.0f)
        return (int)box.height_px;
    const char *h = attr(el, "height");
    if (h && h[0]) {
        char *e=nullptr; float fv=strtof(h, &e);
        if (e!=h && css_finite(fv) && fv > 1.f) return (int)fv;
    }
    return 0;
}

/* Pixel width of a table cell.  -1 = auto/%;  0 = collapse (width="0"). */
int cell_px_width(GumboElement *el, const Builder &B) {
    const char *w = attr(el, "width");
    if (w && w[0]) {
        std::string v = trim_lower(w);
        if (!v.empty() && v.back() != '%') {
            char *e=nullptr; float fv=strtof(v.c_str(), &e);
            if (e!=v.c_str() && css_finite(fv) && fv >= 0.f && fv < 2000.f) return (int)fv;
        }
        return -1;
    }
    BoxProps box;
    element_box(el, B, box);
    if (box.width_px > 0.0f && box.width_px < 2000.0f && box.width_pct <= 0.0f)
        return (int)box.width_px;
    return -1;
}

TextAlignment element_align(GumboElement *el, TextAlignment inherited,
                            bool &changed, const Builder &B);

/* Pixel width of a cell's actual content, for a <td> that has no width
 * of its own but wraps a single explicitly-sized element (a common
 * photo-grid idiom: <td><a><div style="width:130px;...">tile</div></a>
 * </td>).  Real browsers auto-size table columns to content, so such a
 * cell sits snugly against its siblings instead of stretching to an
 * equal share of the row — drill through single-element "passthrough"
 * wrappers (<a>, <center>, ...) to find the sized element.  -1 if the
 * cell holds more than one thing or nothing definite.
 *
 * A cell whose OWN alignment is center/right (align="right", a common
 * "logo left, avatar right" header idiom) wants to stay a growing cell
 * even though its content is small — align is exactly the signal that
 * there's slack space to push the content into. Shrinking it to content
 * width here packed the avatar right next to the logo instead of at the
 * far edge. */
int cell_content_px_width(GumboElement *td, const Builder &B) {
    bool changed = false;
    TextAlignment ta = element_align(td, TextAlignment::Left, changed, B);
    if (ta == TextAlignment::Center || ta == TextAlignment::Right)
        return -1;
    GumboElement *el = td;
    for (int guard = 0; guard < 8; ++guard) {
        GumboNode *only = nullptr;
        for (unsigned i = 0; i < el->children.length; ++i) {
            GumboNode *cn = (GumboNode *)el->children.data[i];
            if (cn->type == GUMBO_NODE_WHITESPACE || cn->type == GUMBO_NODE_COMMENT)
                continue;
            if (cn->type == GUMBO_NODE_TEXT) {
                bool blank = true;
                for (const char *p = cn->v.text.text; *p; ++p)
                    if (!std::isspace((unsigned char)*p)) { blank = false; break; }
                if (!blank) return -1;
                continue;
            }
            if (cn->type != GUMBO_NODE_ELEMENT || only)
                return -1;
            only = cn;
        }
        if (!only) return -1;
        el = &only->v.element;
        int px = cell_px_width(el, B);
        if (px > 0)
            return px;
    }
    return -1;
}

/* Percentage width of a cell from width="N%" or CSS width:N%.  0 if the
 * cell is auto/px.  Values >= 99% are treated as "just fill the row"
 * rather than a column weight (same cutoff as the grow assignment). */
float cell_width_pct(GumboElement *el, const Builder &B) {
    const char *w = attr(el, "width");
    if (w && w[0]) {
        std::string v = trim_lower(w);
        if (!v.empty() && v.back() == '%') {
            char *e=nullptr; float pct=strtof(v.c_str(), &e);
            if (e!=v.c_str() && css_finite(pct) && pct > 0.0f && pct < 99.0f)
                return pct;
        }
    }
    BoxProps box;
    element_box(el, B, box);
    if (box.width_pct > 0.0f && box.width_pct < 99.0f)
        return box.width_pct;
    return 0.0f;
}

/* A row whose extra cells are empty shims with no pixel width (Meta's
 * notification pill: `<td>heart 1</td><td></td><td></td>`).  Treated as
 * a 3-column flex row those empty cells still consume `gap`, so the
 * icon+"1" pack to the left of a too-wide chip.  Flatten to a column
 * instead — but keep a real [20px | content | 20px] spacer row. */
bool row_collapses_to_column(GumboElement *tr, const Builder &B) {
    int content = 0, wide_empty = 0;
    int th_count = 0, td_count = 0;
    int with_width = 0;
    int with_block_display = 0;
    for (unsigned i = 0; i < tr->children.length; ++i) {
        GumboNode *cn = (GumboNode *)tr->children.data[i];
        if (cn->type != GUMBO_NODE_ELEMENT) continue;
        GumboElement *ce = &cn->v.element;
        if (ce->tag != GUMBO_TAG_TD && ce->tag != GUMBO_TAG_TH)
            continue;
        if (ce->tag == GUMBO_TAG_TH) th_count++; else td_count++;
        if (cell_px_width(ce, B) >= 0 || cell_width_pct(ce, B) > 0.0f)
            with_width++;
        const char *st = attr(ce, "style");
        if (st) {
            std::string l = trim_lower(st);
            if (l.find("display:block") != std::string::npos ||
                l.find("display: block") != std::string::npos ||
                l.find("inline-block") != std::string::npos)
                with_block_display++;
        }
        if (cell_is_empty(ce)) {
            if (cell_px_width(ce, B) > 0)
                wide_empty++;
        } else {
            content++;
        }
    }
    if (content <= 1 && wide_empty == 0)
        return true;
    // MyHeritage-style card: single <tr> with 3 <th display:block/inline-block>
    // and no widths.  Intended as a vertical stack (image on top, title,
    // blurb) not 3 side-by-side columns.  As a Row the 480px image is
    // flex-shrunk to ~20px and then Document scales the bitmap to that
    // cell width, so on every relayout/scroll the image appears to
    // "resize".  Collapse to Column so each <th> is a full-width row.
    // Guard: only TH-only rows with no explicit widths and at least one
    // block/inline-block display — leaves real 50/50 TD columns alone.
    if (th_count >= 2 && td_count == 0 && with_width == 0 && with_block_display > 0)
        return true;
    // Also catch TH-only rows with no widths even without explicit display
    // (some templates rely on default block stacking for TH).
    if (th_count >= 3 && td_count == 0 && with_width == 0 && content == th_count)
        return true;
    return false;
}

void decorate_block(HtmlBlock *b, GumboElement *el, const Builder &B) {
    const ElemMemo &sc = elem_self_cascade(el, B);
    const BoxProps &box = sc.self_box;
    /* overflow:hidden/clip — HtmlBlock::draw intersects the scissor to this
     * box's rect so children cannot paint outside it. */
    if (box.overflow_hidden)
        b->m_clip = true;
    const float bw = sc.self_border_w;
    const NVGcolor border_color = sc.self_border_color;
    /* Horizontal / vertical padding+border totals (per side, see
     * BoxProps::pad_l). */
    const float padW = box.pad_l + box.pad_r, padH = box.pad_t + box.pad_b;
    /* The widget's size is its border box (FlexLayout padding sits
     * inside it).  border-box CSS widths are that size as-is; content-box
     * ones grow by padding+border.  A <table>'s width is always its border
     * box in browsers — priceline's width:115px JOIN VIP pill with 5px
     * padding grew to 127px and slid over the Manage pill. */
    const bool border_box = box.border_box || el->tag == GUMBO_TAG_TABLE;
    if (box.max_width_px > 80.0f && box.max_width_px < 4000.0f)
        b->set_max_width((int)box.max_width_px);
    if (box.min_width_px > 0.5f)
        b->set_min_width((int)std::lround(box.min_width_px));
    if (box.width_px > 0.0f && box.width_px < 4000.0f &&
        box.width_pct <= 0.0f) {
        float outer = box.width_px;
        if (border_box) outer = std::max(outer, padW + 2.f*bw);
        else outer += padW + 2.f*bw;
        int w = (int)std::lround(std::max(outer, 1.f));
        b->set_min_width(std::max(b->min_size().x(), w));
        if (box.min_width_px <= 0.5f) b->set_max_width(w);
        else b->set_max_width(std::max(b->max_size().x(), w));
    } else if (box.min_width_px > 0.5f && b->max_size().x() <= 0) {
        // min-width only: ensure at least that
        b->set_min_width((int)std::lround(box.min_width_px));
    }
    if (box.min_height_px > 0.5f)
        b->set_min_height((int)std::lround(box.min_height_px));
    if (box.radius_px > 0.0f)
        b->m_radius = box.radius_px;
    int h = element_height_px(el, box);
    if (h > 1) {
        if (border_box) h = std::max(h, (int)std::lround(padH + 2.f*bw));
        else h += (int)std::lround(padH) + (int)std::lround(2.f*bw);
        b->set_min_height(std::max(b->min_size().y(), h));
    }
    /* CSS border on the box itself (the LinkedIn post cards' 1px #e6e6e6
     * frame, the "View all posts" outline): HtmlBlock paints it, and like
     * padding it insets the children. */
    int bwi = 0;
    if (bw > 0.f && bw < 20.f && border_color.a > 0.f) {
        b->m_border_w = bw;
        b->m_border_color = border_color;
        bwi = std::max(1, (int)std::lround(bw));
    }
    if (auto *fl = dynamic_cast<FlexLayout *>(b->layout())) {
        /* reset_box_style() strips padding from descendant runs; this is
         * where CSS padding actually insets the widget's children. */
        if (padW > 0.5f || padH > 0.5f || bwi > 0)
            fl->set_padding((int)std::lround(box.pad_l) + bwi,
                            (int)std::lround(box.pad_t) + bwi,
                            (int)std::lround(box.pad_r) + bwi,
                            (int)std::lround(box.pad_b) + bwi);
        /* Instagram's notification chip is `display:inline-flex;
         * vertical-align:middle; text-align:center` — a painted pill
         * whose heart+"1" must sit in the geometric middle, not at
         * flex-start (top-left) of the padding box. Only true
         * inline-flex carries that centering intent — inline-block
         * (checked via the broader inline_flex flag elsewhere for its
         * shared shrink-to-content sizing) is a layout-flow convention
         * MJML columns use for side-by-side placement, not a request to
         * center their children (that centered a schwab.com email's
         * whole header row instead of stretching it). */
        if (box.is_inline_flex || (box.align_middle && b->m_bg.a > 0.0f)) {
            fl->set_align_items(AlignItems::Center);
            fl->set_justify_content(JustifyContent::Center);
            fl->set_gap(0);
        } else if (h >= 24 && b->m_bg.a > 0.0f) {
            fl->set_justify_content(JustifyContent::Center);
        }
    }
    if (!box.bg_image_url.empty()) {
        /* Unlike an inline <img>, the box's own size comes from CSS
         * width/height (already applied above) — the image is fit into
         * it via draw()'s cover-scale, not the other way around. */
        b->m_bg_image_src = box.bg_image_url;
        if (box.bg_image_url.rfind("http://", 0) == 0 ||
            box.bg_image_url.rfind("https://", 0) == 0)
            B.view->note_remote_image();
        if (B.view->image_resolver) {
            HtmlImageInfo ri = B.view->image_resolver(box.bg_image_url);
            b->m_bg_image   = ri.id;
            b->m_bg_image_w = ri.w;
            b->m_bg_image_h = ri.h;
        }
    }
}

/* cellpadding= of the table that owns row `tr` (0 if none). */
int table_cellpadding(GumboNode *tr) {
    for (GumboNode *p = tr->parent; p && p->type == GUMBO_NODE_ELEMENT;
         p = p->parent) {
        if (p->v.element.tag != GUMBO_TAG_TABLE)
            continue;
        const char *cp = attr(&p->v.element, "cellpadding");
        int n = cp ? atoi(cp) : 0;
        return (n > 0 && n <= 32) ? n : 0;
    }
    return 0;
}

/* HTML table-cell behavior the CSS box doesn't cover: the table's
 * cellpadding= insets a cell with no CSS padding of its own, and the
 * content sits at the cell's vertical-align — CSS, else valign= on the
 * cell or its row, else the HTML default of middle.  The USAA security
 * stamp's text column needs both to sit centered and clear of the lock. */
void decorate_cell(HtmlBlock *cell, GumboElement *td, GumboNode *tr,
                   const Builder &B, bool place_vertically = true) {
    auto *fl = dynamic_cast<FlexLayout *>(cell->layout());
    if (!fl)
        return;
    const BoxProps &box = elem_self_cascade(td, B).self_box;
    if (box.pad_x <= 0.5f && box.pad_y <= 0.5f) {
        int n = table_cellpadding(tr);
        if (n > 0)
            fl->set_padding(n, n);
    }
    if (!place_vertically)
        return;
    char va = box.cell_valign;
    if (!va) {
        const char *a = attr(td, "valign");
        if (!a)
            a = attr(&tr->v.element, "valign");
        std::string v = a ? trim_lower(a) : std::string("middle");
        va = (v == "top" || v == "baseline") ? 't' : (v == "bottom") ? 'b' : 'm';
    }
    fl->set_justify_content(va == 'm' ? JustifyContent::Center
                            : va == 'b' ? JustifyContent::FlexEnd
                                        : JustifyContent::FlexStart);
}

/* Only introduce a widget when the element actually paints a background.
 * Transparent wrappers are the save-stack bomb in the NMAIL_DEBUG_DRAW log. */
Widget *wrap_if_bg(Widget *parent, GumboElement *el, int gap, const Builder &B) {
    NVGcolor bg = block_background(el, B);
    if (bg.a <= 0.0f)
        return parent;
    /* Nested spacer tables often repeat the same bgcolor. A second fill
     * of the same color is a no-op and must not add another save frame. */
    if (auto *hb = dynamic_cast<HtmlBlock *>(parent)) {
        if (hb->m_bg.a > 0.0f &&
            hb->m_bg.r == bg.r && hb->m_bg.g == bg.g && hb->m_bg.b == bg.b)
            return parent;
    }
    HtmlBlock *b = make_block(parent, FlexDirection::Column, gap);
    b->m_bg = bg;
    decorate_block(b, el, B);
    return b;
}

TextAlignment element_align(GumboElement *el, TextAlignment inherited,
                            bool &changed, const Builder &B) {
    const ElemMemo &sc = elem_self_cascade(el, B);
    TextAlignment a = sc.self_has_align ? sc.self_align : inherited;
    changed = (a != inherited);
    return a;
}

/* flex-grow hint from width="N%" or colspan. */
float cell_grow(GumboElement *el) {
    const char *w = attr(el, "width");
    if (w) {
        std::string v = trim_lower(w);
        if (!v.empty() && v.back() == '%') {
            float pct = strtof(v.c_str(), nullptr);
            if (pct > 0.0f)
                return pct;
        }
    }
    const char *cs = attr(el, "colspan");
    if (cs) {
        int n = atoi(cs);
        if (n > 1)
            return (float)n;
    }
    return 1.0f;
}

/* Byte span [b, e) of a node in the source handed to gumbo_parse.
 * Implied tags (no original_tag) take their span from their children.
 * False when nothing in the subtree came from the source. */
static bool node_src_span(GumboNode *n, size_t &b, size_t &e, int depth = 0) {
    if (depth > 200) return false;
    switch (n->type) {
    case GUMBO_NODE_TEXT: case GUMBO_NODE_WHITESPACE:
    case GUMBO_NODE_CDATA: case GUMBO_NODE_COMMENT:
        if (!n->v.text.original_text.data || !n->v.text.original_text.length)
            return false;
        b = n->v.text.start_pos.offset;
        e = b + n->v.text.original_text.length;
        return true;
    case GUMBO_NODE_ELEMENT: case GUMBO_NODE_TEMPLATE: {
        GumboElement *el = &n->v.element;
        bool have = false;
        auto take = [&](size_t x, size_t y) {
            if (!have) { b = x; e = y; have = true; }
            else { b = std::min(b, x); e = std::max(e, y); }
        };
        if (el->original_tag.length)
            take(el->start_pos.offset, el->start_pos.offset + el->original_tag.length);
        for (unsigned i = 0; i < el->children.length; ++i) {
            size_t x, y;
            if (node_src_span((GumboNode *)el->children.data[i], x, y, depth + 1))
                take(x, y);
        }
        if (el->original_end_tag.length)
            take(el->end_pos.offset, el->end_pos.offset + el->original_end_tag.length);
        return have;
    }
    default:
        return false;
    }
}

static bool is_block_source_tag(GumboTag t) {
    switch (t) {
    case GUMBO_TAG_P: case GUMBO_TAG_DIV: case GUMBO_TAG_H1: case GUMBO_TAG_H2:
    case GUMBO_TAG_H3: case GUMBO_TAG_H4: case GUMBO_TAG_H5: case GUMBO_TAG_H6:
    case GUMBO_TAG_UL: case GUMBO_TAG_OL: case GUMBO_TAG_LI: case GUMBO_TAG_DL:
    case GUMBO_TAG_BLOCKQUOTE: case GUMBO_TAG_PRE: case GUMBO_TAG_TABLE:
    case GUMBO_TAG_HR: case GUMBO_TAG_ADDRESS: case GUMBO_TAG_SECTION:
    case GUMBO_TAG_ARTICLE: case GUMBO_TAG_HEADER: case GUMBO_TAG_FOOTER:
        return true;
    default:
        return false;
    }
}

/* Record which source bytes kids[first..last] produced `leaf` from. */
static void note_leaf_nodes(Builder &B, Widget *leaf, GumboVector *kids,
                            int first, int last) {
    if (!B.view->tracking_source()) return;
    bool ok = first >= 0 && last >= first;
    size_t b = 0, e = 0;
    bool have = false, block = false, seen = false;
    for (int i = first; ok && i <= last; ++i) {
        GumboNode *n = (GumboNode *)kids->data[i];
        size_t x, y;
        if (node_src_span(n, x, y)) {
            if (!have) { b = x; e = y; have = true; }
            else if (x < e) ok = false;          // parser reordered
            else e = y;
        }
        if (!seen && n->type != GUMBO_NODE_WHITESPACE &&
            n->type != GUMBO_NODE_COMMENT) {
            seen = true;
            block = n->type == GUMBO_NODE_ELEMENT &&
                    is_block_source_tag(n->v.element.tag);
        }
    }
    B.view->note_leaf_source(leaf, b, e, block, ok && have);
}

void build_children(Widget *container, GumboVector *kids, Style st,
                    Builder &B, int list_depth, TextAlignment align, int depth) {
    if (depth > 80) return;
    Flow F;
    F.align = align;
    /* kids[] indices walked into F since the last flush. */
    int run_first = -1, run_last = -1;
    auto into_flow = [&](unsigned i) {
        if (run_first < 0) run_first = (int)i;
        run_last = (int)i;
    };

    auto flush = [&]() {
        if (F.has_content()) {
            auto *ht = new HtmlText(container, std::move(F.doc), NVGcolor{ { { 0,0,0,0 } } });
            note_leaf_nodes(B, ht, kids, run_first, run_last);
        }
        F = Flow();
        F.align = align;
        run_first = run_last = -1;
    };

    for (unsigned i = 0; i < kids->length; ++i) {
        GumboNode *node = (GumboNode *)kids->data[i];
        if (node->type != GUMBO_NODE_ELEMENT) {
            into_flow(i);
            walk_inline(node, st, F, B, list_depth, depth+1);
            continue;
        }
        GumboElement *el = &node->v.element;
        GumboTag tag = el->tag;

        /* Host widget slot: flush the text flow and ask the factory to
         * parent a live child here. Unknown ids (and sender-injected tags
         * the host did not register) are skipped. */
        std::string embed_id;
        if (host_embed_id(el, embed_id)) {
            flush();
            try_host_embed(container, el, embed_id, B);
            continue;
        }

        /* Compose area (a reply's new text above the quote): always one
         * editable leaf, even when empty.  Its source span is the element's
         * inner markup, so an edit rewrites only what is inside it. */
        if (attr(el, "data-nmail-edit")) {
            flush();
            Flow EF;
            EF.align = align;
            walk_inline_children(&el->children, st, EF, B, list_depth, depth+1);
            if (!EF.has_content()) {
                /* Empty: one blank line per child element (<p><br></p>),
                 * so the caller can open with spare lines before what
                 * follows.  At least one, for the caret. */
                EF = Flow();
                EF.align = align;
                int lines = 0;
                for (unsigned k = 0; k < el->children.length; ++k)
                    if (((GumboNode *)el->children.data[k])->type == GUMBO_NODE_ELEMENT)
                        ++lines;
                lines = std::max(lines, 1);
                for (int k = 0; k < lines; ++k) {
                    Paragraph *bp = EF.doc.addParagraph();
                    bp->alignment = align;
                    bp->addText(Text("", st));
                }
            }
            auto *ht = new HtmlText(container, std::move(EF.doc),
                                    NVGcolor{ { { 0, 0, 0, 0 } } });
            if (B.view->tracking_source()) {
                const bool ok = el->original_tag.length && el->original_end_tag.length;
                const size_t b = el->start_pos.offset + el->original_tag.length;
                const size_t e = el->end_pos.offset;
                B.view->note_leaf_source(ht, b, e, true, ok && e >= b);
            }
            continue;
        }

        bool block_anchor = tag == GUMBO_TAG_A && element_has_block_child(el);
        /* <a style="display:block; padding:12px 8px"> around plain text is
         * a padded block box, not inline text: priceline's Change Flight
         * button is that padding inside a blue rounded table, and walked
         * inline it collapsed to a 16px stripe. */
        if (tag == GUMBO_TAG_A && !block_anchor) {
            BoxProps ab;
            element_box(el, B, ab);
            block_anchor = ab.display_block &&
                           ab.pad_l + ab.pad_r + ab.pad_t + ab.pad_b > 0.5f;
        }
        /* Apple Mail wraps a whole forwarded HTML message in
         * <blockquote type="cite">.  Walked inline, its tables flattened
         * into one paragraph of text; with block content it is a box. */
        bool block_quote = tag == GUMBO_TAG_BLOCKQUOTE && element_has_block_child(el);

        if ((!is_container_tag(tag) || is_skipped_tag(tag)) && !block_anchor &&
            !block_quote) {
            into_flow(i);
            walk_inline(node, st, F, B, list_depth, depth+1);
            continue;
        }

        /* Container-level element: close the current text flow first. */
        flush();
        if (element_is_hidden(el, B))
            continue;

        /* MJML / inline-block columns: consecutive width:N% (<100) siblings
         * become one flex row (cover | details). */
        if (tag != GUMBO_TAG_TABLE && tag != GUMBO_TAG_TBODY &&
            tag != GUMBO_TAG_THEAD && tag != GUMBO_TAG_TFOOT &&
            tag != GUMBO_TAG_TR && tag != GUMBO_TAG_TD &&
            tag != GUMBO_TAG_TH && tag != GUMBO_TAG_HTML &&
            tag != GUMBO_TAG_BODY) {
            float pct0 = flex_column_pct(el, B);
            if (pct0 > 0.0f) {
                std::vector<GumboElement *> cols;
                cols.push_back(el);
                unsigned k = i + 1;
                while (k < kids->length) {
                    GumboNode *n2 = (GumboNode *)kids->data[k];
                    if (n2->type == GUMBO_NODE_WHITESPACE ||
                        n2->type == GUMBO_NODE_COMMENT) {
                        ++k;
                        continue;
                    }
                    if (n2->type != GUMBO_NODE_ELEMENT)
                        break;
                    GumboElement *e2 = &n2->v.element;
                    if (is_skipped_tag(e2->tag) || element_is_hidden(e2, B)) {
                        ++k;
                        continue;
                    }
                    if (!is_container_tag(e2->tag))
                        break;
                    float p2 = flex_column_pct(e2, B);
                    if (p2 <= 0.0f)
                        break;
                    cols.push_back(e2);
                    ++k;
                }
                if (cols.size() >= 2) {
                    HtmlBlock *row = make_block(container, FlexDirection::Row, 0);
                    // Vertically center columns when they have unequal height (e.g. madeleine banner logo 82 vs buttons 61).
                    if (auto *rfl = dynamic_cast<FlexLayout*>(row->layout())) rfl->set_align_items(AlignItems::Center);
                    for (GumboElement *ce : cols) {
                        HtmlBlock *cell = make_block(row, FlexDirection::Column, 0);
                        cell->m_bg = block_background(ce, B);
                        float grow = flex_column_pct(ce, B);
                        if (grow <= 0.0f) grow = 1.0f;
                        build_children(cell, &ce->children, st, B, list_depth, align, depth+1);
                        if (auto *fl = dynamic_cast<FlexLayout *>(row->layout()))
                            fl->set_flex_item(cell,
                                              FlexLayout::FlexItem(grow, 1.0f, 0));
                    }
                    i = k - 1;
                    continue;
                }
            }
        }

        /* Consecutive pixel-width inline-blocks flow side by side and wrap
         * (see InlineFlowLayout).  Each keeps its own column box so a
         * table's rows stay together. */
        if (is_sized_inline_block(el, B)) {
            std::vector<GumboNode *> items;
            items.push_back(node);
            unsigned k = i + 1;
            while (k < kids->length) {
                GumboNode *n2 = (GumboNode *)kids->data[k];
                if (n2->type == GUMBO_NODE_WHITESPACE ||
                    n2->type == GUMBO_NODE_COMMENT) {
                    ++k;
                    continue;
                }
                if (n2->type != GUMBO_NODE_ELEMENT ||
                    !is_sized_inline_block(&n2->v.element, B))
                    break;
                items.push_back(n2);
                ++k;
            }
            if (items.size() >= 2) {
                /* Sibling inline-blocks flow left to right and wrap across
                 * lines per text-align (priceline's footer nav is eight
                 * 270px inline-block tables, two to a line). */
                JustifyContent jc = align == TextAlignment::Center ? JustifyContent::Center
                                  : align == TextAlignment::Right  ? JustifyContent::FlexEnd
                                                                   : JustifyContent::FlexStart;
                HtmlBlock *flowbox = make_block(container, FlexDirection::Row, 4,
                                                AlignItems::Stretch);
                if (auto *fl = dynamic_cast<FlexLayout *>(flowbox->layout())) {
                    fl->set_justify_content(jc);
                    fl->set_flex_wrap(FlexWrap::Wrap);
                    fl->set_cross_gap(0);
                }
                for (GumboNode *it : items) {
                    HtmlBlock *item = make_block(flowbox, FlexDirection::Column, 0);
                    GumboVector one;
                    void *slot = it;
                    one.data = &slot;
                    one.length = 1;
                    one.capacity = 1;
                    build_children(item, &one, st, B, list_depth, align, depth+1);
                }
                i = k - 1;
                continue;
            }
        }

        // Block-anchor <a> wrapping a div/table: propagate href to the wrapper block
        // so the whole block is clickable (and shows Hand), not just inline text.
        std::string anchor_href;
        if (block_anchor) {
            const char *href = attr(el, "href");
            if (href && href[0]) anchor_href = href;
        }
        // Remember container's child count to tag the newly created block
        size_t anchor_before = container->children().size();

        switch (tag) {
        case GUMBO_TAG_TABLE:
        case GUMBO_TAG_TBODY:
        case GUMBO_TAG_THEAD:
        case GUMBO_TAG_TFOOT: {
            bool save_fw = B.in_full_width;
            bool save_sized = B.in_sized_table;
            std::vector<float> save_cols;
            int save_row_min_w = B.table_row_min_w;
            if (tag == GUMBO_TAG_TABLE) {
                B.in_full_width = element_is_full_width(el, B);
                B.in_sized_table = false;
                save_cols = B.table_col_grow;
                B.table_col_grow.clear();
            }
            Widget *target = container;
            if (tag == GUMBO_TAG_TABLE) {
                BoxProps box;
                element_box(el, B, box);
                NVGcolor bg = block_background(el, B);
                /* Legacy `align="center"` on <table> is the pre-CSS
                 * equivalent of `margin:auto` — real browsers shrink-wrap
                 * and center such a table exactly like margin:auto does. */
                const char *align_attr = attr(el, "align");
                if (align_attr && trim_lower(align_attr) == "center")
                    box.center = true;
                bool cap = box.max_width_px > 80.0f && box.max_width_px < 4000.0f;
                /* Email convention: max-width:600px (even with width:100%)
                 * is a centered column, not a shrink-wrapped align=center
                 * cell — that path collapsed Amazon's 33/67 rows.
                 * `margin:auto` plus an explicit non-% width= is the
                 * other common centering idiom (a lone avatar, a
                 * notification "pill") — shrink-wrap and center it too,
                 * unless it's actually a column grid in disguise.
                 * A table with NO width signal anywhere (attribute or
                 * CSS) is the same idiom by default: real "auto" table
                 * layout shrinks to content unless told to fill. */
                bool has_width_attr = attr(el, "width") && attr(el, "width")[0];
                bool has_any_width_signal = has_width_attr ||
                                            box.width_px > 0.0f ||
                                            box.width_pct > 0.0f;
                bool center_shrink = !cap && box.center &&
                                     (has_explicit_shrink_width(el) ||
                                      !has_any_width_signal) &&
                                     (!table_has_multicell_row(node) ||
                                      table_cells_all_fixed(node, B));
                /* align="center"/"right" on a non-table ancestor
                 * (-webkit-center/-webkit-right) also block-aligns a
                 * shrink-wrapped table as a whole: the classic icon strip
                 * (<td align="center"><table width="173px">…social
                 * icons…) and the USAA security stamp (<td align="right"
                 * width="367"><table style="width:188px">…).  Rows align
                 * individually (Center/FlexEnd) since the table builds no
                 * single widget of its own; a CSS width:Npx pins them to
                 * the exact width via B.table_row_min_w. */
                /* align="left"/"right" on the table itself floats it to
                 * that side, which overrides an inherited -webkit-center:
                 * aa.html's greeting row is a <table width="600px"
                 * align="left"> under <td align="center">.  Centering it
                 * shrink-wrapped the row to its text, and the 55%/45%
                 * cells then flip-flopped between two widths on every
                 * layout pass (the view shook while scrolling). */
                const char *talign = attr(el, "align");
                const std::string talign_v = talign ? trim_lower(talign) : std::string();
                const bool table_floats = talign_v == "left" || talign_v == "right";
                WebkitAlign wc_table = WebkitAlign::None;
                if (!cap && !center_shrink && !box.center && !table_floats &&
                    (has_explicit_shrink_width(el) ||
                     (box.width_px > 0.0f && box.width_pct <= 0.0f)))
                    wc_table = ancestor_webkit_align(node);
                /* Only a clean pixel width ("600" / "600px") — HubSpot's
                 * width="100% !important" is a percentage — and only when
                 * no CSS width overrides the attribute (priceline's
                 * width="650" style="width:100%" fills its column). */
                int attr_w = 0;
                if (box.width_px > 0.0f && box.width_pct <= 0.0f)
                    attr_w = (int)std::lround(box.width_px);  // CSS px wins
                const char *wa = (box.width_px <= 0.0f && box.width_pct <= 0.0f)
                                     ? attr(el, "width") : nullptr;
                if (wa) {
                    char *e = nullptr;
                    float v = std::strtof(wa, &e);
                    std::string unit = e ? trim_lower(e) : std::string();
                    if (e != wa && css_finite(v) && v > 1.0f &&
                        (unit.empty() || unit == "px") && trim_lower(wa) != "100")
                        attr_w = (int)std::lround(v);
                }
                B.in_sized_table = attr_w > 0 ||
                                   (box.width_px > 0.0f && box.width_pct <= 0.0f);
                const bool centered_whole = cap || center_shrink ||
                                            wc_table != WebkitAlign::None;
                if (centered_whole) {
                    /* `outer` centers the TABLE AS A WHOLE within its own
                     * parent (the shrink-wrap/margin:auto semantic) — its
                     * own ROWS must stay flush against each other
                     * (AlignItems::Stretch), not individually re-center
                     * relative to `outer`.  Center here collapsed a
                     * multi-row table (e.g. a paragraph row next to a
                     * narrower single-cell button row) into staggered
                     * left edges instead of one shared left margin. */
                    /* A max-width table keeps its own width (its inner box
                     * below), so it is placed as a whole: margin:auto or an
                     * inherited align centers it, like priceline's
                     * max-width:286px "Add Protection" button in a
                     * <td align="center">. */
                    WebkitAlign place_tbl = wc_table;
                    if (cap && place_tbl == WebkitAlign::None)
                        place_tbl = box.center ? WebkitAlign::Center
                                               : ancestor_webkit_align(node);
                    /* align="center" / margin:auto with no width: shrink to
                     * content and center (its rows go in the inner box). */
                    if (center_shrink)
                        place_tbl = WebkitAlign::Center;
                    HtmlBlock *outer = make_block(container, FlexDirection::Column,
                                                  0, place_tbl == WebkitAlign::Center
                                                         ? AlignItems::Center
                                                     : place_tbl == WebkitAlign::Right
                                                         ? AlignItems::FlexEnd
                                                         : AlignItems::Stretch);
                    target = outer;
                    /* The width= attribute form (the 173px social strip)
                     * stays content-sized — its measured content
                     * legitimately exceeds the nominal attribute. */
                    if (wc_table != WebkitAlign::None && box.width_px > 80.0f &&
                        box.width_px < 4000.0f)
                        B.table_row_min_w = (int)std::lround(box.width_px);
                    else
                        B.table_row_min_w = 0;
                }
                /* A centered width="N" table gets its own box too, so the
                 * width attribute can floor the table as a whole (see
                 * HtmlBlock::m_soft_min_w). */
                if (bg.a > 0.0f || cap || box.radius_px > 0.0f ||
                    box.pad_l + box.pad_r + box.pad_t + box.pad_b > 0.5f ||
                    (centered_whole && attr_w > 0) || center_shrink) {
                    HtmlBlock *inner = make_block(target, FlexDirection::Column, 0);
                    inner->m_bg = bg;
                    decorate_block(inner, el, B);
                    inner->m_soft_min_w = attr_w;
                    target = inner;
                }
            }
            /* The table's own inheritable CSS (LinkedIn's footer
             * <table style="font-size:12px">, Instagram's notification table
             * <table style="text-align:center">) reaches its cells.  HTML
             * align= on a <table> places the table itself and does not
             * inherit into cells. */
            Style tst = st;
            TextAlignment table_align = align;
            if (tag == GUMBO_TAG_TABLE) {
                TextAlignment ignored = align;
                apply_cascade(el, tst, ignored, B);
                /* Inherit CSS text-align (stylesheet + inline style), skipping
                 * any HTML align= attribute on the <table>. */
                Style dummy;
                ElemMemo &tmm = elem_memo_mut(el);
                ensure_inline_parsed(tmm, el);
                bool css_ha = false;
                TextAlignment css_align = align;
                apply_css(el, dummy, css_align, B.sheet, B.dark, nullptr,
                          ApplyMode::NonImportant, node, &css_ha);
                if (!tmm.inline_normal.empty())
                    apply_parsed_decls(tmm.inline_normal, dummy, css_align, css_ha);
                apply_css(el, dummy, css_align, B.sheet, B.dark, nullptr,
                          ApplyMode::Important, node, &css_ha);
                if (!tmm.inline_important.empty())
                    apply_parsed_decls(tmm.inline_important, dummy, css_align, css_ha);
                if (css_ha)
                    table_align = css_align;
                tst.superscript = st.superscript;
                reset_box_style(tst);
            }
            build_children(target, &el->children, tst, B, list_depth, table_align, depth+1);
            B.in_full_width = save_fw;
            B.in_sized_table = save_sized;
            B.table_row_min_w = save_row_min_w;
            if (tag == GUMBO_TAG_TABLE)
                B.table_col_grow = std::move(save_cols);
            break;
        }
        case GUMBO_TAG_TR: {
            if (row_collapses_to_column(el, B) && container_is_column(container)) {
                Widget *target = wrap_if_bg(container, el, 2, B);
                for (unsigned j = 0; j < el->children.length; ++j) {
                    GumboNode *cn = (GumboNode *)el->children.data[j];
                    if (cn->type != GUMBO_NODE_ELEMENT) continue;
                    GumboElement *ce = &cn->v.element;
                    if (ce->tag != GUMBO_TAG_TD && ce->tag != GUMBO_TAG_TH)
                        continue;
                    if (element_is_hidden(ce, B))
                        continue;
                    Widget *cell = target;
                    BoxProps box;
                    element_box(ce, B, box);
                    int h = element_height_px(ce, box);
                    bool paint = B.in_full_width || B.in_sized_table ||
                                 element_is_full_width(ce, B);
                    /* Shrink-wrapped chip tables (Learn More): the TD's
                     * text-align:center is for a content-sized table, not
                     * a stretched HtmlText across the 67% column. */
                    TextAlignment ta = align;
                    if (paint) {
                        bool ch = false;
                        ta = element_align(ce, align, ch, B);
                    }
                    if (paint)
                        cell = wrap_if_bg(target, ce, 2, B);
                    /* Stacked cells have no row height to place within,
                     * but cellpadding still insets them (the USAA stamp's
                     * one-cell text table), and so do the cell's own CSS
                     * padding and border (every LinkedIn card and spacer
                     * is a one-cell table with padding:16px/24px). */
                    const bool cpad = table_cellpadding(node) > 0;
                    const bool boxed = box.pad_l + box.pad_r + box.pad_t +
                                       box.pad_b > 0.5f || element_has_border(ce, B);
                    if (cell == target && (h > 1 || box.radius_px > 0.0f ||
                                           box.max_width_px > 80.0f || cpad || boxed)) {
                        HtmlBlock *sp = make_block(target, FlexDirection::Column, 0);
                        sp->m_bg = block_background(ce, B);
                        decorate_block(sp, ce, B);
                        cell = sp;
                    }
                    if (cell != target && cpad)
                        if (auto *hb = dynamic_cast<HtmlBlock *>(cell))
                            decorate_cell(hb, ce, node, B, false);
                    Style cst = st;
                    TextAlignment cascade_align = ta;
                    apply_cascade(ce, cst, cascade_align, B);
                    if (paint)
                        ta = cascade_align;
                    cst.superscript = st.superscript;
                    reset_box_style(cst);
                    if (ce->tag == GUMBO_TAG_TH)
                        cst.bold = true;
                    build_children(cell, &ce->children, cst, B, list_depth, ta, depth+1);
                }
                break;
            }
            /* cellspacing / border-collapse: honor explicit gaps, default 0 for email */
            int row_gap = 0;
            {
                const char *cs = attr(el, "cellspacing");
                if (cs && *cs) {
                    int v = atoi(cs);
                    if (v >= 0 && v <= 32) row_gap = v;
                } else {
                    // Check style attrs for border-collapse:separate or border-spacing
                    const char *st = attr(el, "style");
                    if (st) {
                        const char *p = std::strstr(st, "border-spacing");
                        if (p) {
                            p += 14;
                            while (*p && (*p == ':' || std::isspace((unsigned char)*p))) ++p;
                            char *e = nullptr;
                            float n = strtof(p, &e);
                            if (e != p && n >= 0 && n <= 32) row_gap = (int)n;
                        }
                    }
                }
            }
            HtmlBlock *row = make_block(container, FlexDirection::Row, row_gap);
            row->m_bg = block_background(el, B);
            /* CSS width:Npx on a block-aligned table pins every row to the
             * exact width (the 188px USAA stamp inside a 367px cell). */
            if (B.table_row_min_w > 0)
                row->set_min_width(B.table_row_min_w);
            float explicit_sum = 0.0f;
            int auto_cells = 0;
            for (unsigned j = 0; j < el->children.length; ++j) {
                GumboNode *cn = (GumboNode *)el->children.data[j];
                if (cn->type != GUMBO_NODE_ELEMENT) continue;
                GumboTag ct = cn->v.element.tag;
                if (ct != GUMBO_TAG_TD && ct != GUMBO_TAG_TH) continue;
                if (cell_px_width(&cn->v.element, B) >= 0)
                    continue;
                if (cell_content_px_width(&cn->v.element, B) > 0)
                    continue;
                if (cell_is_empty(&cn->v.element))
                    continue;
                float pct = cell_width_pct(&cn->v.element, B);
                if (pct > 0.0f)
                    explicit_sum += pct;
                else
                    auto_cells++;
            }
            float auto_grow = auto_cells > 0
                ? std::max(100.0f - explicit_sum, 5.0f) / (float)auto_cells
                : 1.0f;
            std::vector<float> row_grows;
            struct ContentCell { HtmlBlock *cell; int px; size_t idx; };
            std::vector<ContentCell> content_cells;
            bool any_grow = false, any_explicit = false;
            int col_i = 0;
            for (unsigned j = 0; j < el->children.length; ++j) {
                GumboNode *cn = (GumboNode *)el->children.data[j];
                if (cn->type != GUMBO_NODE_ELEMENT) continue;
                GumboElement *ce = &cn->v.element;
                if (ce->tag != GUMBO_TAG_TD && ce->tag != GUMBO_TAG_TH)
                    continue;
                if (element_is_hidden(ce, B))
                    continue;
                HtmlBlock *cell = make_block(row, FlexDirection::Column, 0);
                cell->m_bg = block_background(ce, B);
                decorate_block(cell, ce, B);
                decorate_cell(cell, ce, node, B);
                bool ch = false;
                TextAlignment ta = element_align(ce, align, ch, B);
                Style cst = st;
                apply_cascade(ce, cst, ta, B);
                cst.superscript = st.superscript;
                reset_box_style(cst);
                if (ce->tag == GUMBO_TAG_TH)
                    cst.bold = true;
                if (!cell_is_zero_line_spacer(ce, B))
                    build_children(cell, &ce->children, cst, B, list_depth, ta, depth+1);
                int px = cell_px_width(ce, B);
                bool content_sized = false;
                if (px < 0) {
                    px = cell_content_px_width(ce, B);
                    content_sized = px > 0;
                }
                float grow = auto_grow;
                float shrink = 1.0f;
                /* -1 ("auto"): FlexLayout::preferred_size() falls back to
                 * the cell's own clamped preferred size when basis < 0,
                 * vs. reporting a literal 0px — needed so a real (grow-
                 * distributed) content cell still contributes its true
                 * width to the row/table's bottom-up preferred size,
                 * e.g. when an ancestor shrink-wraps via
                 * AlignItems::Center (see GUMBO_TAG_TABLE's
                 * center_shrink). Full-width tables use basis 0 so
                 * grow (including a column template from the header)
                 * owns the width and every row's columns line up. */
                int basis = -1;
                if (px > 0) {
                    /* A content-drilled width measures the CONTENT box
                     * only — the cell's own horizontal padding sits
                     * outside it.  The social-icon cells (padding:0 0 0
                     * 15px around a 32px <img>) otherwise pinned the cell
                     * to 32px and squeezed the icon into the 2px
                     * remainder. */
                    BoxProps cbox;
                    element_box(ce, B, cbox);
                    const int cpad = (int)std::lround(cbox.pad_l + cbox.pad_r);
                    int min_px = px;
                    if (content_sized) {
                        px += cpad;
                        min_px = px;
                        content_cells.push_back({cell, px, row_grows.size()});
                    } else {
                        any_explicit = true;
                        /* A cell's width is its content box, like any
                         * content-box CSS width: priceline's icon cell
                         * (width:24px; padding:0 10px) is 44px wide, not a
                         * 4px slot that squeezed the icon.  Rows whose
                         * explicit widths already fill the table can
                         * shrink the padding back out. */
                        if (!cbox.border_box && cpad > 0) {
                            px += cpad;
                            shrink = 1.0f;
                        }
                    }
                    grow = 0.0f;
                    if (min_px == px)
                        shrink = 0.0f;
                    basis = px;
                    cell->set_min_width(min_px);
                    cell->set_max_width(px);
                } else if (px == 0 || cell_is_empty(ce)) {
                    grow = 0.0f;
                    shrink = 0.0f;
                    basis = 0;
                    cell->set_max_width(0);
                } else {
                    float pct = cell_width_pct(ce, B);
                    if (pct > 0.0f)
                        grow = pct;
                    else if (const char *cs = attr(ce, "colspan"))
                        grow = auto_grow * (float)std::max(atoi(cs), 1);
                    if (!B.table_col_grow.empty() &&
                        col_i < (int)B.table_col_grow.size())
                        grow = B.table_col_grow[col_i];
                    if (B.in_full_width)
                        basis = 0;
                }
                if (grow > 0.0f)
                    any_grow = true;
                row_grows.push_back(grow);
                col_i++;
                if (auto *fl = dynamic_cast<FlexLayout *>(row->layout()))
                    fl->set_flex_item(cell, FlexLayout::FlexItem(grow, shrink, basis));
            }
            /* A full-width table hands leftover width to its auto-width
             * columns: usaa2's header puts a logo cell with no width
             * beside a width="180" security-zone cell, and a browser
             * pushes the zone to the far right.  When nothing else grows,
             * let the content-sized cells absorb the slack instead of the
             * fixed cell hugging them.  (All-content-sized rows, the photo
             * grid case, stay snug.) */
            if (B.in_full_width && !any_grow && any_explicit) {
                if (auto *fl = dynamic_cast<FlexLayout *>(row->layout())) {
                    for (const ContentCell &cc : content_cells) {
                        cc.cell->set_max_width(0);
                        fl->set_flex_item(cc.cell, FlexLayout::FlexItem(1.0f, 0.0f, cc.px));
                        row_grows[cc.idx] = 1.0f;
                    }
                }
            }
            if (B.table_col_grow.empty() && row_grows.size() >= 2)
                B.table_col_grow = std::move(row_grows);
            break;
        }
        case GUMBO_TAG_TD:
        case GUMBO_TAG_TH: {
            Style cst = st;
            if (tag == GUMBO_TAG_TH)
                cst.bold = true;
            /* Orphaned cell in a column (after a flattened 1-col table):
             * don't wrap unless it paints a background. In a row, keep
             * a cell widget so flex-grow can share width. */
            if (container_is_column(container)) {
                Widget *cell = container;
                if (B.in_full_width || element_is_full_width(el, B))
                    cell = wrap_if_bg(container, el, 2, B);
                build_children(cell, &el->children, cst, B, list_depth, align, depth+1);
            } else {
                HtmlBlock *cell = make_block(container, FlexDirection::Column, 0);
                cell->m_bg = block_background(el, B);
                build_children(cell, &el->children, cst, B, list_depth, align, depth+1);
                if (auto *fl = dynamic_cast<FlexLayout *>(container->layout()))
                    fl->set_flex_item(cell, FlexLayout::FlexItem(cell_grow(el), 1.0f, 0));
            }
            break;
        }
        case GUMBO_TAG_UL:
        case GUMBO_TAG_OL: {
            if (list_is_nav_row(el, B)) {
                HtmlBlock *row = make_block(container, FlexDirection::Row, 0);
                for (unsigned j = 0; j < el->children.length; ++j) {
                    GumboNode *cn = (GumboNode *)el->children.data[j];
                    if (cn->type != GUMBO_NODE_ELEMENT) continue;
                    GumboElement *ce = &cn->v.element;
                    if (ce->tag != GUMBO_TAG_LI) continue;
                    if (element_is_hidden(ce, B)) continue;
                    HtmlBlock *cell = make_block(row, FlexDirection::Column, 0,
                                                 AlignItems::Center);
                    decorate_block(cell, ce, B);
                    bool ch = false;
                    TextAlignment ta = element_align(ce, align, ch, B);
                    Style cst = st;
                    apply_cascade(ce, cst, ta, B);
                    cst.superscript = st.superscript;
                    reset_box_style(cst);
                    build_children(cell, &ce->children, cst, B, 0, ta, depth+1);
                    float grow = flex_column_pct(ce, B);
                    if (grow <= 0.0f) grow = 1.0f;
                    int basis = B.in_full_width ? 0 : -1;
                    if (auto *fl = dynamic_cast<FlexLayout *>(row->layout()))
                        fl->set_flex_item(cell,
                                          FlexLayout::FlexItem(grow, 1.0f, basis));
                }
            } else {
                Flow listF;
                listF.align = align;
                walk_inline(node, st, listF, B, list_depth, depth+1);
                if (listF.has_content()) {
                    auto *ht = new HtmlText(container, std::move(listF.doc),
                                            NVGcolor{ { { 0, 0, 0, 0 } } });
                    note_leaf_nodes(B, ht, kids, (int)i, (int)i);
                }
            }
            break;
        }
        case GUMBO_TAG_CENTER: {
            /* Alignment is a Document property, not a widget. Nested
             * <center> in HTML mail must not add a save frame. */
            Widget *target = wrap_if_bg(container, el, 4, B);
            build_children(target, &el->children, st, B, list_depth, TextAlignment::Center, depth+1);
            break;
        }
        case GUMBO_TAG_CAPTION: {
            Widget *target = wrap_if_bg(container, el, 4, B);
            Style cst = st;
            cst.italic = true;
            cst.fgColor = B.meta;
            build_children(target, &el->children, cst, B, list_depth, TextAlignment::Center, depth+1);
            break;
        }
        case GUMBO_TAG_BLOCKQUOTE: {
            /* Only block content gets here (see block_quote above).  The
             * browser default margin is 1em 40px; CSS padding replaces it. */
            HtmlBlock *q = make_block(container, FlexDirection::Column, 0);
            q->m_bg = block_background(el, B);
            decorate_block(q, el, B);
            if (auto *fl = dynamic_cast<FlexLayout *>(q->layout())) {
                if (fl->padding_x() == 0 && fl->padding_right() == 0) {
                    int em2 = (int)std::lround(st.fontSize * 0.5f);
                    fl->set_padding(40, em2, 40, em2);
                }
            }
            Style cst = st;
            TextAlignment ta = align;
            apply_cascade(el, cst, ta, B);
            cst.superscript = st.superscript;
            reset_box_style(cst);
            build_children(q, &el->children, cst, B, list_depth, ta, depth+1);
            break;
        }
        case GUMBO_TAG_HTML:
        case GUMBO_TAG_BODY: {
            NVGcolor bg = block_background(el, B);
            if (tag == GUMBO_TAG_BODY && bg.a > 0.0f) {
                if (auto *hb = dynamic_cast<HtmlBlock *>(container))
                    hb->m_bg = bg;
                B.view->set_page_background(bg);
            }
            build_children(container, &el->children, st, B, list_depth, align, depth+1);
            break;
        }
        default: {
            bool align_changed = false;
            TextAlignment child_align = element_align(el, align, align_changed, B);
            NVGcolor bg = block_background(el, B);
            BoxProps box;
            element_box(el, B, box);
            /* A lone (ungrouped) table-cell's max-width is a fallback
             * bound, not a "center me as a column" hint — see BoxProps.
             * table_cell.  Using it here shrank single-column email rows
             * (e.g. a hero image row) down to their cell's mobile bound. */
            int cap = (!box.table_cell && box.max_width_px > 80.0f &&
                       box.max_width_px < 4000.0f)
                          ? (int)box.max_width_px : 0;
            /* An explicit pixel width (CSS `width:Npx`, e.g. an anchor
             * sized to a fixed button width) is a hard constraint too,
             * not just max-width — a block-anchor <a style="width:370px">
             * wrapping a wider inner table must still cap to 370, not
             * silently pass through and stretch to fill its container. */
            bool has_width_px = box.width_px > 0.0f && box.width_pct <= 0.0f;
            if (bg.a <= 0.0f && !align_changed && cap <= 0 &&
                box.radius_px <= 0.0f && !box.center &&
                !box.inline_flex && box.pad_x <= 0.5f && box.pad_y <= 0.5f &&
                !has_width_px && box.bg_image_url.empty()) {
                Style cst = st;
                TextAlignment ta = child_align;
                apply_cascade(el, cst, ta, B);
                cst.superscript = st.superscript;
                reset_box_style(cst);
                build_children(container, &el->children, cst, B, list_depth, ta, depth+1);
            } else {
                Widget *host = container;
                /* Shrink-wrap inline-flex chips (the notification pill)
                 * and max-width columns so they don't stretch full-width
                 * with the icon sitting at the top-left of a red bar.
                 * max-width alone is a ceiling (PennyMac .header-menu is
                 * 610px inside a 600px column) — only margin:auto is a
                 * "center me as a page column" hint.
                 * inline-flex/inline-block normally means "shrink to
                 * content", but an explicit width:100% contradicts that
                 * (an MJML column uses display:inline-block purely to
                 * sit side-by-side, not to shrink) — width wins. */
                bool cap_triggered = cap > 0 && box.center;
                bool shrink = (box.inline_flex && box.width_pct < 99.0f &&
                               !wraps_full_width_table(el, B)) ||
                              (box.center && box.width_px > 0.0f &&
                               box.width_pct < 99.0f);
                /* align="center"/"right" on a non-table ancestor
                 * (-webkit-center/-webkit-right): a width-capped block
                 * like the max-width:114px emoji wrapper aligns as a
                 * whole instead of hugging the left edge of its
                 * stretched cell. */
                WebkitAlign wc_align = WebkitAlign::None;
                if (!cap_triggered && !shrink && (cap > 0 || has_width_px))
                    wc_align = ancestor_webkit_align(node);
                bool parent_centers = false;
                if (auto *pfl = dynamic_cast<FlexLayout *>(container->layout()))
                    parent_centers = pfl->align_items() == AlignItems::Center;
                if ((cap_triggered || shrink || wc_align != WebkitAlign::None) &&
                    !parent_centers) {
                    /* Two different reasons land here, and they want
                     * opposite child alignment. `cap_triggered` (a
                     * max-width/no-width centered column, e.g. a
                     * max-width:768px page wrapper) wraps FLOWING
                     * content — its own children (a <table>'s rows) must
                     * stretch flush against each other, not individually
                     * re-center (this collapsed a schwab.com email's
                     * header row into a narrow 3-line column). `shrink`
                     * (a true inline-flex chip, or margin:auto plus an
                     * explicit small pixel width) wraps a SINGLE small
                     * thing that must stay centered at its own size,
                     * not stretch to fill whatever width an ancestor
                     * hands `outer` (this turned the Instagram
                     * notification pill into a full-width red bar). */
                    /* A shrink-wrapped inline-block/inline-flex box is
                     * inline-level: like text, it sits where the parent's
                     * text-align puts it (LinkedIn's "View all posts"
                     * button in a <td align="left">), not always centered. */
                    AlignItems place = AlignItems::Center;
                    if (shrink && box.inline_flex && !box.center &&
                        wc_align == WebkitAlign::None)
                        place = align == TextAlignment::Right ? AlignItems::FlexEnd
                              : align == TextAlignment::Center ? AlignItems::Center
                                                               : AlignItems::FlexStart;
                    /* cap_triggered: a max-width + margin:auto column.  Its
                     * block keeps the max width (HtmlBlock::preferred_size)
                     * and its own children stretch inside it, so centering
                     * the block as a whole no longer collapses rows. */
                    HtmlBlock *outer = make_block(container, FlexDirection::Column,
                                                  0, cap_triggered
                                                         ? AlignItems::Center
                                                     : wc_align == WebkitAlign::Right
                                                         ? AlignItems::FlexEnd
                                                         : place);
                    host = outer;
                }
                HtmlBlock *blk = make_block(host, FlexDirection::Column, 0);
                blk->m_bg = bg;
                decorate_block(blk, el, B);
                Style cst = st;
                TextAlignment ta = child_align;
                apply_cascade(el, cst, ta, B);
                cst.superscript = st.superscript;
                reset_box_style(cst);
                build_children(blk, &el->children, cst, B, list_depth, ta, depth+1);
            }
            break;
        }
        }
        // Tag the newly created wrapper(s) for block <a> so the whole tile is clickable
        if (!anchor_href.empty() && container->children().size() > anchor_before) {
            for (size_t ai = anchor_before; ai < container->children().size(); ++ai) {
                Widget *aw = container->children()[ai];
                if (auto *ab = dynamic_cast<HtmlBlock*>(aw)) {
                    if (ab->m_link_url.empty()) ab->m_link_url = anchor_href;
                }
                // If the block_anchor created an inner wrapper (e.g. outer Center), tag its child too
                for (Widget *inner : aw->children())
                    if (auto *ib = dynamic_cast<HtmlBlock*>(inner))
                        if (ib->m_link_url.empty()) ib->m_link_url = anchor_href;
            }
        }
    }
    flush();
}

} // namespace nmail_html
