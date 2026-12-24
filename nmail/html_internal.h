/*
 * nmail/html_internal.h — Internal declarations shared across the
 * HtmlDocument modules:
 *   - html_css.cpp     : CSS color/length/rule parsing, selector matching, cascade
 *   - html_widgets.cpp : HtmlText & HtmlBlock rendering/hit-testing, URL opener
 *   - html_build.cpp   : Gumbo walk, Flow builder, table/column heuristics
 *   - html_edit.cpp    : HtmlText caret, selection, keyboard editing
 *   - htmldocument.cpp : HtmlDocument public facade & edited_html() splicer
 */
#pragma once

#include "htmldocument.h"

#include <nanogui/layout.h>
#include <nanogui/screen.h>
#include <nanogui/scrollpanel.h>
#include <nanogui/zoomscrollpanel.h>
#include <GLFW/glfw3.h>
#include "gumbo.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace nmail_html {

using namespace nanogui;

// ---------------------------------------------------------------------------
// Debug draw tracing (NMAIL_DEBUG_DRAW=1 in Debug builds)
// ---------------------------------------------------------------------------
#ifdef DEBUG
bool debug_draw();
void trace_draw(const char *what, const Widget *w, const char *text = nullptr);
#else
inline bool debug_draw() { return false; }
inline void trace_draw(const char *, const Widget *, const char * = nullptr) {}
#endif

// ---------------------------------------------------------------------------
// CSS / Style types
// ---------------------------------------------------------------------------
/* NanoVG / Fontstash sizes fonts by (ascender - descender) rather than CSS
 * EM-square (Roboto-Regular's ratio is 2701/2048 = 1.32), so raw CSS px
 * renders ~24% smaller than Chrome/Firefox.  Scale absolute HTML CSS font
 * sizes by 1.25x to match browser readability while keeping box dimensions
 * (padding, width, border) in exact CSS pixels. */
inline constexpr float kCssRootPx        = 16.0f;
inline constexpr float kCssFontScale     = 1.25f;
inline constexpr float kHtmlBaseFontSize = kCssRootPx * kCssFontScale; // 20.0
inline constexpr float kHtmlMinFontSize  = 9.0f * kCssFontScale;       // 11.25
inline constexpr float kHtmlMaxFontSize  = 72.0f * kCssFontScale;      // 90.0

enum class ApplyMode { All, NonImportant, Important };

/* Block/replaced-element metrics from CSS + style="" (not typography). */
struct BoxProps {
    float width_pct     = 0.0f;
    float width_px      = 0.0f;
    float max_width_px  = 0.0f;
    float max_height_px = 0.0f;
    float height_px     = 0.0f;
    float radius_px     = 0.0f;
    bool  table_cell    = false;
    bool  center        = false;
    float pad_x         = 0.0f;
    float pad_y         = 0.0f;
    float pad_l = 0.0f, pad_t = 0.0f, pad_r = 0.0f, pad_b = 0.0f;
    float min_width_px  = 0.0f;
    float min_height_px = 0.0f;
    bool  border_box    = false;
    bool  overflow_hidden = false;
    bool  inline_flex   = false;
    bool  is_inline_flex = false;
    bool  align_middle  = false;
    bool  float_left    = false;
    bool  display_block = false;
    char  cell_valign   = 0;
    bool  zero_line_height = false;
    std::string bg_image_url;
};

enum PropId {
    P_NONE, P_COLOR, P_BG, P_BG_COLOR, P_BG_IMAGE, P_FONT_SIZE, P_FONT_WEIGHT, P_FONT_STYLE,
    P_TEXT_DECOR, P_FONT_FAMILY, P_FONT, P_DISPLAY, P_MSO_HIDE, P_TEXT_ALIGN, P_LINE_HEIGHT, P_VERT_ALIGN,
    P_FLOAT, P_PADDING, P_PADDING_TOP, P_PADDING_RIGHT, P_PADDING_BOTTOM, P_PADDING_LEFT,
    P_WIDTH, P_MAX_WIDTH, P_HEIGHT, P_MAX_HEIGHT, P_MIN_WIDTH, P_MIN_HEIGHT,
    P_BORDER, P_BORDER_WIDTH, P_BORDER_COLOR, P_BORDER_STYLE, P_BORDER_RADIUS,
    P_LETTER_SPACING, P_TEXT_TRANSFORM, P_OPACITY, P_WHITE_SPACE, P_BOX_SIZING,
    P_OVERFLOW, P_OVERFLOW_X, P_OVERFLOW_Y, P_MARGIN, P_MARGIN_LEFT, P_MARGIN_RIGHT
};

struct ParsedDecl {
    PropId      pid = P_NONE;
    std::string val;     // trimmed, lowercased, !important stripped
    std::string val_raw; // original case for URL-bearing props (P_BG / P_BG_IMAGE)
};

enum class CssMedia { Any, Dark, Light, Skip };
enum class SelPseudo : uint8_t { None, FirstChild, LastChild };

struct SimpleSel {
    std::string tag;
    std::string id;
    std::vector<std::string> classes;
    SelPseudo pseudo = SelPseudo::None;
    bool direct_child = false; // for ancestor links: true = '>', false = ' '
};

struct CssSel {
    SimpleSel target;                 // rightmost simple selector (indexed)
    std::vector<SimpleSel> ancestors; // right-to-left: [0] is nearest parent/ancestor
    int spec = 0;
};

struct CssRule {
    CssSel                  sel;
    std::vector<ParsedDecl> normal_decls;
    std::vector<ParsedDecl> important_decls;
    int                     order = 0;
    CssMedia                media = CssMedia::Any;
};

struct Stylesheet {
    std::vector<CssRule> rules;
    mutable std::unordered_map<std::string, std::vector<const CssRule*>> by_id;
    mutable std::unordered_map<std::string, std::vector<const CssRule*>> by_class;
    mutable std::unordered_map<std::string, std::vector<const CssRule*>> by_tag;
    mutable bool indexed = false;
    void build_index() const;
};

struct ElemMemo {
    GumboNode  *node = nullptr;
    std::string tag;         // lower
    std::string id;          // lower, empty if none
    std::string classes_buf; // lowercased "a b c" (single alloc)
    struct Span { uint32_t off, len; };
    std::vector<Span> classes;

    std::vector<ParsedDecl> inline_normal;
    std::vector<ParsedDecl> inline_important;
    bool inline_parsed = false;

    std::vector<const CssRule *> matched_rules;
    bool rules_matched = false;

    bool          self_cached = false;
    BoxProps      self_box;
    bool          self_display_none = false;
    float         self_border_w = 0.0f;
    NVGcolor      self_border_color = NVGcolor{ { { 0.f, 0.f, 0.f, 0.f } } };
    NVGcolor      self_bg = NVGcolor{ { { 0.f, 0.f, 0.f, 0.f } } };
    bool          self_has_align = false;
    TextAlignment self_align = TextAlignment::Left;

    bool has_class(std::string_view need) const {
        for (Span s : classes) {
            if (s.len != need.size()) continue;
            if (std::memcmp(classes_buf.data() + s.off, need.data(), s.len) == 0)
                return true;
        }
        return false;
    }
};

struct Builder {
    HtmlDocument *view;
    NVGcolor      accent;
    NVGcolor      meta;
    NVGcolor      code_bg;
    bool          dark = false;
    Stylesheet    sheet;
    bool          in_full_width = true;
    bool          in_sized_table = false;
    std::vector<float> table_col_grow;
    int           table_row_min_w = 0;
};

inline const char *attr(GumboElement *el, const char *name) {
    GumboAttribute *a = gumbo_get_attribute(&el->attributes, name);
    return (a && a->value) ? a->value : nullptr;
}

inline bool css_finite(float v) { return std::isfinite(v) && std::fabs(v) < 1e6f; }

// ---------------------------------------------------------------------------
// Widgets (html_widgets.cpp + html_edit.cpp)
// ---------------------------------------------------------------------------
class HtmlText : public Widget {
public:
    Document m_doc;
    NVGcolor m_bg;
    int      m_measured_h = 0;
    int      m_measured_w = -1;
    int      m_natural_w  = -1;  // cached max-content width
    int      m_min_w      = -1;  // cached min-content width (widest word/image)
    mutable std::string m_hover_url;

    bool   m_have_caret = false;
    size_t m_caret_para = 0;
    size_t m_caret_col  = 0;
    bool   m_typing_on = false;
    Style  m_typing;
    double m_last_click = -1.0;
    int    m_clicks = 0;
    Vector2i m_down_pt;
    bool   m_press_dragged = false;
    int    m_press_travel = 0;
    bool   m_press_shift = false;
    std::string m_press_url;

    HtmlText(Widget *parent, Document &&doc, NVGcolor bg);

    int min_content_width(NVGcontext *ctx);
    HtmlDocument *owner() const;
    bool editing() const;
    void ensure_layout(NVGcontext *ctx);
    void solo_caret();
    void place_caret(size_t para, size_t col, bool extend = false);
    Style style_for_insert() const;
    void insert_text(const std::string &s);
    void insert_newline(bool soft = false);
    void tab_key(bool back);
    void ensure_text_para();
    void break_paragraph();
    void delete_backward();
    void delete_forward();
    void move_caret(int key, int mods);
    void move_to_leaf(HtmlText *ht, bool at_end, bool extend = false);
    void erase_span(size_t p0, size_t c0, size_t p1, size_t c1);
    void erase_to_end(size_t para, size_t col);
    void erase_from_start(size_t para, size_t col);
    void mark_dirty_leaf();
    void draw_selection(NVGcontext *ctx);
    void toggle_inline(bool Style::*flag);
    void toggle_header_level(int level);
    void toggle_bullet_para();
    void toggle_code_para();
    void after_edit();
    void after_move();
    void scroll_caret();

    bool keyboard_event(int key, int scancode, int action, int mods) override;
    bool keyboard_character_event(unsigned int codepoint) override;
    bool mouse_drag_event(const Vector2i &p, const Vector2i &rel,
                          int button, int mods) override;

    Vector2i preferred_size(NVGcontext *ctx) const override;
    Vector2i preferred_size_for_width(NVGcontext *ctx, int avail_w) const override;
    void measure(NVGcontext *ctx, int w);
    void draw(NVGcontext *ctx) override;
    std::string hit_url(const Vector2i &p) const;
    void notify_hover(const std::string &url);
    bool mouse_motion_event(const Vector2i &p, const Vector2i &rel, int b, int m) override;
    bool mouse_enter_event(const Vector2i &p, bool enter) override;
    bool mouse_button_event(const Vector2i &p, int button, bool down, int mods) override;
};

class HtmlBlock : public Widget {
public:
    NVGcolor    m_bg = NVGcolor{ { { 0.f, 0.f, 0.f, 0.f } } };
    float       m_radius = 0.0f;
    float       m_border_w = 0.0f;
    NVGcolor    m_border_color = NVGcolor{ { { 0.f, 0.f, 0.f, 0.f } } };
    int         m_bg_image   = 0;
    float       m_bg_image_w = 0.0f;
    float       m_bg_image_h = 0.0f;
    std::string m_bg_image_src;
    std::string m_link_url;
    int         m_soft_min_w = 0;
    bool        m_clip = false;

    explicit HtmlBlock(Widget *parent);

    Vector2i preferred_size(NVGcontext *ctx) const override;
    Vector2i preferred_size_for_width(NVGcontext *ctx, int avail_w) const override;
    void notify_hover_block(const std::string &url);
    bool mouse_motion_event(const Vector2i &p, const Vector2i &rel, int b, int m) override;
    bool mouse_enter_event(const Vector2i &p, bool enter) override;
    bool mouse_button_event(const Vector2i &p, int button, bool down, int mods) override;
    void draw(NVGcontext *ctx) override;
    void draw_culled(NVGcontext *ctx, int vis_y0, int vis_y1, bool cull);
};

// ---------------------------------------------------------------------------
// CSS / Cascade (html_css.cpp)
// ---------------------------------------------------------------------------
NVGcolor parse_html_color(const char *s, bool &ok);
std::string trim_lower(const std::string &in);
std::string trim(const std::string &in);
bool parse_css_len(const std::string &val, float &px, float &pct);
void parse_style_decls(const char *css,
                       std::vector<ParsedDecl> &normal_out,
                       std::vector<ParsedDecl> &important_out);
void apply_parsed_decls(const std::vector<ParsedDecl> &decls,
                        Style &st, TextAlignment &align,
                        bool &has_align, BoxProps *box = nullptr);
void apply_style_attr(const char *css, Style &st,
                      TextAlignment &align, bool &has_align,
                      BoxProps *box = nullptr,
                      ApplyMode mode = ApplyMode::All);
void collect_style_text(GumboNode *node, std::string &out, int depth = 0);
void parse_stylesheet(const std::string &css, Stylesheet &ss);
ElemMemo &elem_memo_mut(GumboElement *el);
const ElemMemo &elem_memo(GumboElement *el);
void ensure_inline_parsed(ElemMemo &mm, GumboElement *el);
void elem_memo_clear();
void apply_css(GumboElement *el, Style &st, TextAlignment &align,
               const Stylesheet &sheet, bool dark, BoxProps *box,
               ApplyMode mode, GumboNode *node = nullptr,
               bool *out_has_align = nullptr);
void reset_box_style(Style &st);
void apply_cascade(GumboElement *el, Style &st, TextAlignment &align,
                   const Builder &B, BoxProps *box = nullptr,
                   GumboNode *node = nullptr,
                   bool *out_has_align = nullptr);
const ElemMemo &elem_self_cascade(GumboElement *el, const Builder &B);

// ---------------------------------------------------------------------------
// DOM -> Widget builder (html_build.cpp)
// ---------------------------------------------------------------------------
void build_children(Widget *container, GumboVector *kids, Style st,
                    Builder &B, int list_depth, TextAlignment align, int depth = 0);

// ---------------------------------------------------------------------------
// Editing helpers (html_edit.cpp)
// ---------------------------------------------------------------------------
void collect_text_leaves(Widget *w, std::vector<HtmlText *> &out);

} // namespace nmail_html
