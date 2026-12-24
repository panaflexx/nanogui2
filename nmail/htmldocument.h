/*
 * nmail/htmldocument.h — HtmlDocument: HTML e-mail viewer widget.
 *
 * Parses a text/html part with Gumbo and builds a widget tree:
 * block containers are plain Widgets driven by FlexLayout (column for
 * normal flow, row for table rows), inline/text content is collected
 * into HtmlText leaves that render a nanogui::Document (styled runs,
 * headings, bullets, <pre>, <hr>, images).
 *
 * Host widgets: `<nmail-widget id="...">` (or `data-nmail-widget`) is a
 * slot. During the Gumbo walk the host factory is asked to parent a live
 * Widget at that point in the tree — attachment chips, the header's
 * Edit-for-send button, etc. Unknown ids are ignored; sender HTML cannot
 * spawn widgets on its own.
 *
 * `data-nmail-chrome` marks that header. Those elements stay left-aligned,
 * and the root card stays full width, when the message is right-aligned.
 *
 * Host it in a ScrollPanel; it reports its laid-out content height as
 * its preferred size.
 */
#pragma once

#include <nanogui/widget.h>
#include <nanogui/document.h>
#include <functional>
#include <string>
#include <utility>
#include <vector>

/* Arguments passed to HtmlDocument::embed_widget for one host slot. */
struct HtmlEmbedSpec {
    std::string id;
    std::vector<std::pair<std::string, std::string>> attrs;
};

/* A resolved <img>: an NVG image id plus its intrinsic pixel size.
 * id == 0 means "unresolved" (caller draws a placeholder). */
struct HtmlImageInfo {
    int   id = 0;
    float w  = 0.0f, h = 0.0f;
};

/* False when the markup is too large or too deeply nested to hand to Gumbo,
 * which has no nesting cap of its own and is superlinear in depth.  Callers
 * holding a text/plain alternative should prefer it over set_html(). */
bool html_is_parseable(const std::string &html);

class HtmlDocument : public nanogui::Widget {
public:
    explicit HtmlDocument(nanogui::Widget *parent);

    /* Parse + rebuild the widget tree from an HTML fragment/document.
     * The original string is kept until the user types; edited_html()
     * returns it unchanged until then. */
    void set_html(const std::string &html);
    /* text/plain fallback: blank-line separated paragraphs, no markup. */
    void set_plain(const std::string &text);
    /* Show a pre-built Document (used for Markdown bodies). */
    void set_document(nanogui::Document &&doc);
    void clear();

    void set_colors(NVGcolor text, NVGcolor meta) { m_text = text; m_meta = meta; }
    /* Default page colour.  A message's own <body> background overrides it
     * only until the next set_html()/set_plain()/set_document(). */
    void set_background(NVGcolor bg) { m_base_bg = m_bg = bg; }
    /* Per-document override (from <body>); reset by clear(). */
    void set_page_background(NVGcolor bg) { m_bg = bg; }

    NVGcolor text_color() const { return m_text; }
    NVGcolor meta_color() const { return m_meta; }

    /* Resolve an <img> src (cid: or http:) to an NVG image.  Called on the
     * GUI thread while building.  Return id == 0 for the placeholder. */
    std::function<HtmlImageInfo(const std::string &src)> image_resolver;

    /* True if the last set_html() saw any http(s) <img> (drives the
     * "Load remote images" button in MailApp). */
    bool has_remote_images() const { return m_has_remote; }
    void note_remote_image() { m_has_remote = true; }

    /* Re-query image_resolver for placeholder <img> blocks (id == 0) and
     * bind any textures that have arrived, without re-parsing HTML.
     * Returns how many images were newly bound. */
    int bind_loaded_images();

    /* Called by HtmlText/HtmlBlock when the hovered link changes.
     * url == "" means the pointer left any link. */
    void set_hover_url(const std::string &url);
    std::function<void(const std::string &url)> on_link_hover;

    /* Called when a link is clicked, before the URL is handed to the
     * platform browser.  Return true to say "handled, do not open" — this
     * is how the host claims its own private schemes.  A false return (or
     * no callback) leaves the normal http/https/mailto behaviour alone. */
    std::function<bool(const std::string &url)> on_link_click;

    /* Host-widget factory.  Invoked from the Gumbo walk when a slot is
     * found; `parent` is the current block container.  Return the new
     * child (already parented) or nullptr to skip.  Not cleared by
     * set_html() / clear(). */
    std::function<nanogui::Widget *(nanogui::Widget *parent,
                                    const HtmlEmbedSpec &spec)> embed_widget;
    /* Walk up from a leaf widget and offer the click to the owning
     * document; returns true when the host consumed it. */
    bool notify_link_click(const std::string &url);

    virtual bool mouse_enter_event(const nanogui::Vector2i &p, bool enter) override;
    virtual void draw(NVGcontext *ctx) override;
    virtual nanogui::Vector2i preferred_size(NVGcontext *ctx) const override;
    virtual nanogui::Vector2i preferred_size_for_width(NVGcontext *ctx, int avail_w) const override;

    /* Re-run layout + schedule a repaint after content changes. */
    void relayout();

    /* Called by leaf widgets when their measured height changes during
     * paint: schedule one clean relayout at the top of the next draw
     * (never re-enter layout mid-paint — that corrupts the geometry of
     * widgets already drawn this frame). */
    void request_reflow();

    /* One line per leaf widget: rect + text snippet (test harnesses). */
    std::string debug_summary() const;

    /* Compose editing. Off for the reading pane. While editable, a click
     * places a caret and keyboard input changes the text. edited_html()
     * returns the source passed to set_html() until the first edit.
     * After that, only the text blocks that changed are rewritten (as
     * paragraphs, headings, lists, links, and images); every other part of
     * the source, tables and CSS included, is kept byte for byte.  When the
     * source cannot be mapped back (set_plain/set_document, or markup the
     * parser reordered), the whole document is rewritten that way instead.
     *
     * An element with a data-nmail-edit attribute is always an editable
     * text block, even when empty: a reply puts one above the quote.
     *
     * Both the reader and the editor can select text (drag, double-click
     * a word, triple-click a paragraph, Ctrl/Cmd+A). Ctrl/Cmd+C copies
     * the selection as plain text. Paste and cut run only while editable. */
    enum class InlineStyle { Bold, Italic, Underline };
    void set_editable(bool on);
    bool editable() const { return m_editable; }
    std::string edited_html() const;
    void toggle_inline_style(InlineStyle style);
    void toggle_header(int level);
    void toggle_bullet();
    void toggle_code();
    nanogui::Style caret_style() const;
    int caret_header() const;
    bool caret_bullet() const;
    bool caret_code() const;
    /* Put keyboard focus on the leaf that owns the caret. */
    void focus_editor();
    /* An edit (dirty, then the toolbar callback). A caret move only
     * fires the callback. */
    void note_edit();
    void caret_moved();
    /* Fired when the caret moves or the text changes, so a toolbar can
     * refresh. Not cleared by set_html() / clear(). */
    std::function<void()> on_caret;

    /* `leaf` is the HtmlText under the caret. extend keeps the anchor. */
    void set_text_caret(nanogui::Widget *leaf, size_t para, size_t col, bool extend);
    bool has_text_selection() const;
    /* Range of the selection that falls in `leaf`, in paragraph order.
     * False when this leaf is outside the selection. */
    bool leaf_selection(const nanogui::Widget *leaf, size_t &p0, size_t &c0,
                        size_t &p1, size_t &c1) const;
    void select_word_at(nanogui::Widget *leaf, size_t para, size_t col);
    void select_paragraph_at(nanogui::Widget *leaf, size_t para);
    void select_all_text();
    void copy_selection();
    void paste_clipboard();
    /* Removes the selected text. Returns the leaf that now holds the caret. */
    nanogui::Widget *delete_selection();
    /* Flip one inline flag across the selection. No selection: no-op. */
    void restyle_selection(bool nanogui::Style::*flag);
    bool keyboard_event(int key, int scancode, int action, int modifiers) override;

private:
    void touch_edit();
    void notify_caret();
    /* Source spans of the text leaves, recorded by set_html() while
     * editable so edited_html() can splice changed leaves back into the
     * original markup.  `snap` is the leaf as serialized at load. */
    struct SrcLeaf {
        nanogui::Widget *leaf = nullptr;
        size_t b = 0, e = 0;
        bool   block = true;
        bool   ok = true;
        std::string snap;
    };
    std::vector<SrcLeaf> m_src_leaves;
    bool m_track_src = false;
    bool splice_edited(std::string &out) const;
public:
    /* Builder hook (set_html internals). */
    bool tracking_source() const { return m_track_src; }
    void note_leaf_source(nanogui::Widget *leaf, size_t b, size_t e,
                          bool block, bool ok);
private:
    NVGcolor m_text = NVGcolor{ { { 0.f, 0.f, 0.f, 1.f } } };
    NVGcolor m_meta = NVGcolor{ { { 0.45f, 0.45f, 0.5f, 1.f } } };
    NVGcolor m_bg   = NVGcolor{ { { 0.f, 0.f, 0.f, 0.f } } };
    NVGcolor m_base_bg = NVGcolor{ { { 0.f, 0.f, 0.f, 0.f } } };
    bool     m_has_remote = false;
    bool     m_reflow_pending = false;
    bool     m_editable = false;
    bool     m_edit_dirty = false;
    std::string m_source_html;
    /* Selection anchor and focus. Equal means a caret, or no selection
     * in the reader. Leaves are HtmlText widgets; cleared in clear(). */
    nanogui::Widget *m_anchor_leaf = nullptr;
    size_t  m_anchor_para = 0;
    size_t  m_anchor_col  = 0;
    nanogui::Widget *m_focus_leaf = nullptr;
    size_t  m_focus_para = 0;
    size_t  m_focus_col  = 0;
    std::string m_last_hover_url;

    /* Some HTML tables produce a preferred-size measurement that never
     * settles (a leaf's cross-frame width/height keeps flip-flopping
     * between two values under the FlexLayout solver). Cap consecutive
     * self-correcting relayouts so such content degrades to "one frame
     * slightly off" instead of pegging a core forever. Refilled whenever
     * new content loads or our own width actually changes. */
    static constexpr int kReflowBudgetMax = 6;
    int      m_reflow_budget = kReflowBudgetMax;
    int      m_reflow_budget_w = -1;
};
