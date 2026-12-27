/*
 * fourty-two/css.h — CSS parser, selector engine, CSS custom properties (var()),
 * Flexbox & box model cascade operating directly on DomNode*.
 */
#pragma once

#include "dom.h"
#include <nanogui/document.h>
#include <nanovg.h>

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace ft {

inline constexpr float kCssRootPx    = 16.0f;
inline constexpr float kCssFontScale = 1.15f; // NanoVG ascender+descender vs CSS em-box
inline constexpr float kBaseFontPx   = kCssRootPx * kCssFontScale;

enum class Display : uint8_t {
    Block,
    Inline,
    InlineBlock,
    Flex,
    InlineFlex,
    Table,
    TableRow,
    TableCell,
    ListItem,
    Contents,
    None
};

enum class FlexDir : uint8_t { Row, Column, RowReverse, ColumnReverse };
enum class FlexJustify : uint8_t { FlexStart, Center, FlexEnd, SpaceBetween, SpaceAround };
enum class FlexAlign : uint8_t { Stretch, FlexStart, Center, FlexEnd };
enum class Position : uint8_t { Static, Relative, Absolute, Fixed, Sticky };
enum class FloatSide : uint8_t { None, Left, Right };

struct ComputedStyle {
    // Inherited typography
    nanogui::Style text;
    nanogui::TextAlignment text_align = nanogui::TextAlignment::Left;
    bool has_text_align = false;
    bool list_style_none = false;
    bool visibility_hidden = false;

    // Box / display / positioning / float
    Display   display = Display::Block;
    bool      display_explicit = false;
    Position  position = Position::Static;
    FloatSide float_side = FloatSide::None;
    bool      clear_float = false;
    bool      clip_sr_only = false;
    bool      offscreen_hidden = false;
    bool      height_zero = false;
    bool      has_z_index = false;
    int       z_index = 0;
    int       grid_cols = 0;
    NVGcolor  background_color = NVGcolor{{{0, 0, 0, 0}}};
    bool      bg_current_color = false;
    std::string background_image_url;
    std::string mask_image_url;

    float width_px = 0.0f;
    float width_pct = 0.0f;
    float min_width_px = 0.0f;
    float max_width_px = 0.0f;
    float height_px = 0.0f;
    float min_height_px = 0.0f;
    float max_height_px = 0.0f;

    float pad_t = 0.0f, pad_r = 0.0f, pad_b = 0.0f, pad_l = 0.0f;
    bool  has_author_pad = false;
    float mar_t = 0.0f, mar_r = 0.0f, mar_b = 0.0f, mar_l = 0.0f;
    bool  margin_auto_x = false;
    bool  margin_auto_l = false;
    bool  margin_auto_r = false;
    bool  has_author_margin = false;

    float border_w = 0.0f;
    float border_t = 0.0f, border_r = 0.0f, border_b = 0.0f, border_l = 0.0f;
    NVGcolor border_color = NVGcolor{{{0, 0, 0, 0}}};
    float border_radius = 0.0f;

    bool overflow_hidden = false;
    bool border_box = false;

    // Flexbox
    FlexDir     flex_direction = FlexDir::Row;
    FlexJustify justify_content = FlexJustify::FlexStart;
    FlexAlign   align_items = FlexAlign::Stretch;
    float       gap = 0.0f;
    float       flex_grow = 0.0f;
    int         flex_order = 0;
    bool        flex_wrap = false;

    // Inherited CSS custom properties (--name -> raw value)
    std::unordered_map<std::string, std::string> vars;
};

struct CssDecl {
    std::string prop;       // lowercase property name (or --custom-prop)
    std::string val;        // trimmed value (!important stripped)
    bool        important = false;
};

enum class AttrOp : uint8_t { Exists, Equals, Word, Prefix, Suffix, Substr };
struct AttrCheck {
    std::string name;
    std::string val;
    AttrOp      op = AttrOp::Exists;
};

enum class PseudoKind : uint8_t { None, FirstChild, LastChild, Root, NthChild, Link };

struct SimpleSelector {
    bool        universal = false;
    std::string tag;
    std::string id;
    std::vector<std::string> classes;
    std::vector<AttrCheck>   attrs;
    PseudoKind  pseudo = PseudoKind::None;
    int         nth_a = 0, nth_b = 0; // an+b
    std::vector<std::string> negations; // raw :not(...) inner simple selectors
    std::vector<std::vector<std::string>> any_of_groups; // each :where(...) / :is(...) group (AND across groups, OR within)
    char        combinator = 0; // ' ', '>', '+', '~' (link to right-hand part)
};

struct Selector {
    SimpleSelector              target;    // rightmost
    std::vector<SimpleSelector> chain;     // right-to-left preceding parts
    int                         spec = 0;  // id*100 + class/attr/pseudo*10 + tag
};

struct CssRule {
    Selector             sel;
    std::vector<CssDecl> decls;
    int                  order = 0;
    int                  origin = 1; // 0 = UA, 1 = author
};

struct Stylesheet {
    std::vector<CssRule> rules;
    mutable std::unordered_map<std::string, std::vector<const CssRule *>> by_id;
    mutable std::unordered_map<std::string, std::vector<const CssRule *>> by_class;
    mutable std::unordered_map<std::string, std::vector<const CssRule *>> by_tag;
    mutable std::vector<const CssRule *> universal_rules;
    mutable bool indexed = false;

    void build_index() const;
    void clear();
};

// Parsing & matching
NVGcolor parse_css_color(const std::string &s, bool &ok);
bool parse_css_length(const std::string &val, float em_px, float viewport_w,
                      float &px_out, float &pct_out);
bool parse_selector(const std::string &raw, Selector &out);
bool match_selector(const DomNode *el, const Selector &sel);

void parse_stylesheet(const std::string &css, Stylesheet &sheet,
                      float viewport_w = 1100.0f, bool dark_mode = false,
                      int origin = 1);
void add_user_agent_styles(Stylesheet &sheet, bool dark_mode);

/* Compute the full style for an element given its parent's ComputedStyle. */
ComputedStyle compute_style(const DomNode *el, const ComputedStyle &parent_style,
                            const Stylesheet &sheet, float viewport_w,
                            bool dark_mode, const std::string &base_url);

/* Used by DomNode::query_selector / query_selector_all. */
DomNode *css_query_selector(DomNode *root, const std::string &selector_list);
std::vector<DomNode *> css_query_selector_all(DomNode *root, const std::string &selector_list);

} // namespace ft
