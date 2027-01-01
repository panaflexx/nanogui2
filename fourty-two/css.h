/*
 * fourty-two/css.h — CSS parser, selector engine, CSS custom properties (var()),
 * Flexbox & box model cascade operating directly on DomNode*.
 */
#pragma once

#include "dom.h"
#include <nanogui/document.h>
#include <nanovg.h>

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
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
    bool      width_zero = false;
    bool      height_zero = false;
    bool      has_z_index = false;
    int       z_index = 0;
    bool      has_left = false;
    float     left_px = 0.0f;
    bool      has_top = false;
    float     top_px = 0.0f;
    bool      has_right = false;
    float     right_px = 0.0f;
    bool      has_bottom = false;
    float     bottom_px = 0.0f;
    bool      has_translate = false;
    float     translate_x = 0.0f;
    float     translate_y = 0.0f;
    bool      cursor_pointer = false;
    bool      pointer_events_none = false;
    int       grid_cols = 0;
    NVGcolor  background_color = NVGcolor{{{0, 0, 0, 0}}};
    bool      bg_current_color = false;
    std::string background_image_url;
    std::string mask_image_url;
    bool      bg_cover = false;
    bool      bg_pos_top = false;
    bool      bg_pos_right = false;

    // Inherited SVG paint
    bool      has_svg_fill = false;
    bool      svg_fill_own = false;
    bool      svg_fill_current_color = false;
    NVGcolor  svg_fill = NVGcolor{{{0, 0, 0, 0}}};

    // Card / surface box-shadow
    bool      has_box_shadow = false;
    float     shadow_x = 0.0f;
    float     shadow_y = 0.0f;
    float     shadow_blur = 0.0f;
    NVGcolor  shadow_color = NVGcolor{{{0, 0, 0, 0}}};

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
    bool        flex_basis_zero = false;
    int         flex_order = 0;
    bool        flex_wrap = false;

    // Inherited CSS custom properties (--name -> raw value), copy-on-write parent chain
    struct VarScope {
        std::shared_ptr<const VarScope> parent;
        std::unordered_map<std::string, std::string> local;
        uint64_t const_var_rules_mask = 0; // bitmask of universal constant --* rules active & unmodified
        const std::string *find(const std::string &name) const {
            for (const VarScope *s = this; s; s = s->parent.get()) {
                auto it = s->local.find(name);
                if (it != s->local.end()) return &it->second;
            }
            return nullptr;
        }
    };
    std::shared_ptr<const VarScope> vars;
    uint64_t ancestor_class_bloom = 0; // 64-bit bloom filter of lowercased class names on this element & ancestors
    bool     ancestor_bloom_valid = false; // set true when computed top-down from document root

    std::string get_var(const std::string &name) const {
        if (!vars) return {};
        const std::string *v = vars->find(name);
        return v ? *v : std::string{};
    }
};

enum class CssPropId : uint8_t {
    Unknown = 0,
    Color, BackgroundColor, BackgroundImage, BackgroundSize, BackgroundPosition, MaskImage, Background, Fill,
    Position, ZIndex, Left, Top, Right, Bottom,
    Inset, InsetInline, InsetInlineStart, InsetInlineEnd,
    InsetBlock, InsetBlockStart, InsetBlockEnd,
    Cursor, PointerEvents, Float, Clear,
    Clip, ClipPath, Transform, BoxShadow, Display, Visibility, Opacity,
    FontSize, FontWeight, FontStyle, FontFamily, TextDecoration, TextTransform,
    TextAlign, WhiteSpace, LineHeight, LetterSpacing,
    Width, MinWidth, MaxWidth, Height, MinHeight, MaxHeight,
    Padding, PaddingTop, PaddingRight, PaddingBottom, PaddingLeft,
    PaddingInline, PaddingInlineStart, PaddingInlineEnd,
    PaddingBlock, PaddingBlockStart, PaddingBlockEnd,
    Margin, MarginTop, MarginRight, MarginBottom, MarginLeft,
    MarginInline, MarginInlineStart, MarginInlineEnd,
    MarginBlock, MarginBlockStart, MarginBlockEnd,
    GridTemplateColumns,
    Border, BorderTop, BorderRight, BorderBottom, BorderLeft,
    BorderTopWidth, BorderRightWidth, BorderBottomWidth, BorderLeftWidth,
    BorderWidth, BorderColor, BorderRadius, BoxSizing, Overflow,
    FlexDirection, FlexFlow, JustifyContent, AlignItems, Gap,
    FlexGrow, FlexBasis, Flex, FlexWrap, Order, ListStyle
};

struct CssDecl {
    std::string prop;       // lowercase property name (or --custom-prop)
    std::string val;        // trimmed value (!important stripped)
    std::string val_lower;  // pre-lowercased val (when !has_var)
    CssPropId   prop_id = CssPropId::Unknown;
    bool        important = false;
    bool        is_custom_prop = false;
    bool        has_var = false;
};

enum class AttrOp : uint8_t { Exists, Equals, Word, Prefix, Suffix, Substr };
struct AttrCheck {
    std::string name;
    std::string val;
    AttrOp      op = AttrOp::Exists;
};

enum class PseudoKind : uint8_t { None, FirstChild, LastChild, Root, NthChild, Link, Checked };

struct Selector;

struct SimpleSelector {
    bool        universal = false;
    std::string tag;
    std::string id;
    std::vector<std::string> classes;
    std::vector<AttrCheck>   attrs;
    PseudoKind  pseudo = PseudoKind::None;
    int         nth_a = 0, nth_b = 0; // an+b
    bool        neg_checked = false;  // :not(:checked)
    std::vector<SimpleSelector> negations; // pre-parsed :not(...) inner simple selectors
    std::vector<std::vector<std::shared_ptr<Selector>>> any_of_groups; // pre-parsed :where(...) / :is(...)
    char        combinator = 0; // ' ', '>', '+', '~' (link to right-hand part)
};

struct Selector {
    SimpleSelector              target;    // rightmost
    std::vector<SimpleSelector> chain;     // right-to-left preceding parts
    int                         spec = 0;  // id*100 + class/attr/pseudo*10 + tag
    uint64_t                    required_ancestor_bloom = 0; // bloom bits required in parent's ancestor_class_bloom
};

struct CssRule {
    Selector             sel;
    std::vector<CssDecl> decls;
    int                  order = 0;
    int                  origin = 1; // 0 = UA, 1 = author
    bool                 has_custom_prop = false;
    bool                 has_important = false;
    mutable bool         has_known_prop = false;
    mutable bool         has_first_or_last_child = false;
    mutable bool         has_nth_or_sibling = false;
    mutable uint64_t     const_var_rule_bit = 0;
};

struct Stylesheet {
    std::vector<CssRule> rules;
    mutable std::unordered_map<std::string, std::vector<const CssRule *>> by_id;
    mutable std::unordered_map<std::string, std::vector<const CssRule *>> by_class;
    mutable std::unordered_map<std::string, std::vector<const CssRule *>> by_tag;
    mutable std::unordered_map<std::string, std::vector<const CssRule *>> by_attr;
    mutable std::vector<const CssRule *> universal_rules;
    mutable bool has_mask_image_rules = false;
    mutable bool has_unclassed_mask_rules = false;
    mutable std::unordered_set<std::string> mask_classes;
    mutable bool has_float_rules = false;
    mutable bool has_contents_or_order_rules = false;
    mutable bool has_fill_rules = false;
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
                            bool dark_mode, const std::string &base_url,
                            bool *out_sibling_shareable = nullptr);

/* Used by DomNode::query_selector / query_selector_all. */
DomNode *css_query_selector(DomNode *root, const std::string &selector_list);
std::vector<DomNode *> css_query_selector_all(DomNode *root, const std::string &selector_list);

} // namespace ft
