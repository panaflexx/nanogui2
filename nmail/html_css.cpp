/*
 * nmail/html_css.cpp — CSS color/length parsing, property dispatch,
 * stylesheet parser, selector matcher, and per-element cascade cache.
 */
#include "html_internal.h"

namespace nmail_html {

// ---------------------------------------------------------------------------
// Color parsing: "#rgb" / "#rrggbb" / "rgb(r,g,b)" / common color names.
// ---------------------------------------------------------------------------
static inline float hue2rgb(float p, float q, float t) {
    if (t < 0.f) t += 1.f;
    if (t > 1.f) t -= 1.f;
    if (t < 1.f/6.f) return p + (q - p) * 6.f * t;
    if (t < 1.f/2.f) return q;
    if (t < 2.f/3.f) return p + (q - p) * (2.f/3.f - t) * 6.f;
    return p;
}
static NVGcolor hsl_to_rgb(float h, float s, float l) {
    h = std::fmod(h, 360.f); if (h < 0) h += 360.f; h /= 360.f;
    s = std::clamp(s, 0.f, 1.f); l = std::clamp(l, 0.f, 1.f);
    if (s == 0.f) { unsigned v = (unsigned)std::lround(l * 255.f); return nvgRGB(v, v, v); }
    float q = l < 0.5f ? l * (1.f + s) : l + s - l * s;
    float p = 2.f * l - q;
    float r = hue2rgb(p, q, h + 1.f/3.f), g = hue2rgb(p, q, h), b = hue2rgb(p, q, h - 1.f/3.f);
    return nvgRGB((unsigned)std::lround(r*255.f), (unsigned)std::lround(g*255.f), (unsigned)std::lround(b*255.f));
}

NVGcolor parse_html_color(const char *s, bool &ok) {
    ok = true;
    if (s && s[0] == '#') {
        unsigned r = 0, g = 0, b = 0, a = 255;
        size_t len = strlen(s + 1);
        if (len == 8 && std::sscanf(s + 1, "%02x%02x%02x%02x", &r, &g, &b, &a) == 4)
            return nvgRGBA(r, g, b, a);
        if (len == 6 && std::sscanf(s + 1, "%02x%02x%02x", &r, &g, &b) == 3)
            return nvgRGB(r, g, b);
        if (len == 4 && std::sscanf(s + 1, "%01x%01x%01x%01x", &r, &g, &b, &a) == 4)
            return nvgRGBA(r * 17, g * 17, b * 17, a * 17);
        if (len == 3 && std::sscanf(s + 1, "%01x%01x%01x", &r, &g, &b) == 3)
            return nvgRGB(r * 17, g * 17, b * 17);
    } else if (s) {
        std::string l;
        for (const char *p = s; *p; ++p)
            l += (char)std::tolower((unsigned char)*p);
        /* "rgb(12, 34, 56)" / "rgba(12, 34, 56, 0.5)" — whitespace after
         * each comma is optional and inconsistent in the wild, so walk
         * the number list instead of matching a fixed sscanf pattern
         * (which silently dropped every rgba() as "unknown": "rgba"
         * matches the old rfind("rgb",0)==0 check, but its 3-argument
         * sscanf pattern can never match the trailing alpha). */
        if (l.rfind("rgb", 0) == 0) {
            bool has_alpha = l.rfind("rgba", 0) == 0;
            size_t p = l.find('(');
            if (p != std::string::npos) {
                float comp[4] = { 0, 0, 0, 255 };
                int n = 0;
                size_t i = p + 1;
                while (i < l.size() && n < 4) {
                    while (i < l.size() && (l[i] == ' ' || l[i] == ','))
                        ++i;
                    char *end = nullptr;
                    float v = std::strtof(l.c_str() + i, &end);
                    if (end == l.c_str() + i)
                        break;
                    comp[n++] = v;
                    i = end - l.c_str();
                }
                if (n >= 3) {
                    /* strtof() can yield NaN or out-of-range values
                     * (rgb(300,...), rgb(-5,...), rgb(nan,...)); converting
                     * those straight to unsigned char is UB, so clamp first.
                     * !(v >= 0) is true for NaN as well as negatives. */
                    auto clamp01 = [](float v) {
                        if (!(v >= 0.0f)) return 0.0f;
                        return v > 1.0f ? 1.0f : v;
                    };
                    auto clamp255 = [](float v) {
                        if (!(v >= 0.0f)) return 0.0f;
                        return v > 255.0f ? 255.0f : v;
                    };
                    float a = (has_alpha && n >= 4)
                                  ? clamp01(comp[3]) * 255.0f
                                  : 255.0f;
                    return nvgRGBA((unsigned char)clamp255(comp[0]),
                                   (unsigned char)clamp255(comp[1]),
                                   (unsigned char)clamp255(comp[2]),
                                   (unsigned char)a);
                }
            }
        }
        if (l.rfind("hsl", 0) == 0) {
            size_t p = l.find('(');
            if (p != std::string::npos) {
                bool has_alpha = l.rfind("hsla", 0) == 0;
                float comp[4] = {0,0,0,1}; int n=0; size_t i=p+1;
                while (i < l.size() && n < 4) {
                    while (i < l.size() && (l[i]==' '||l[i]==','||l[i]=='%')) ++i;
                    if (i >= l.size() || l[i]==')') break;
                    char *end=nullptr;
                    float v=strtof(l.c_str()+i,&end);
                    if (end==l.c_str()+i) break;
                    comp[n++]=v;
                    i=end-l.c_str();
                    // consume trailing % for s/l
                    while (i < l.size() && l[i]==' ') ++i;
                    if (i < l.size() && l[i]=='%') ++i;
                }
                if (n >= 3) {
                    NVGcolor c = hsl_to_rgb(comp[0], comp[1]/100.f, comp[2]/100.f);
                    if (has_alpha && n>=4) c.a = std::clamp(comp[3],0.f,1.f);
                    return c;
                }
            }
        }
        if (l == "transparent") { ok=true; return nvgRGBA(0,0,0,0); }
        if (l == "currentcolor") { ok=false; return nvgRGB(0,0,0); }
        if (l == "black")  return nvgRGB(0, 0, 0);
        if (l == "white")  return nvgRGB(255, 255, 255);
        if (l == "red")    return nvgRGB(200, 30, 30);
        if (l == "green")  return nvgRGB(30, 140, 50);
        if (l == "blue")   return nvgRGB(40, 80, 200);
        if (l == "yellow") return nvgRGB(190, 170, 20);
        if (l == "orange") return nvgRGB(220, 130, 20);
        if (l == "purple") return nvgRGB(130, 60, 170);
        if (l == "gray" || l == "grey") return nvgRGB(128, 128, 128);
    }
    ok = false;
    return nvgRGB(0, 0, 0);
}

std::string trim_lower(const std::string &in) {
    size_t b = in.find_first_not_of(" \t\r\n");
    size_t e = in.find_last_not_of(" \t\r\n");
    std::string out = (b == std::string::npos) ? "" : in.substr(b, e - b + 1);
    for (char &c : out) c = (char)std::tolower((unsigned char)c);
    return out;
}

/* Whitespace-trim without lower-casing — image URLs are case-sensitive,
 * unlike every other CSS value apply_style_attr() deals with. */
std::string trim(const std::string &in) {
    size_t b = in.find_first_not_of(" \t\r\n");
    size_t e = in.find_last_not_of(" \t\r\n");
    return (b == std::string::npos) ? "" : in.substr(b, e - b + 1);
}

static void apply_line_height(const std::string &v, float &lh, float fontSize) {
    std::string t = trim_lower(v);
    if (t.empty() || t == "normal") { lh = 0.f; return; }
    char *end = nullptr;
    float n = std::strtof(t.c_str(), &end);
    if (end == t.c_str() || !css_finite(n)) return;
    std::string unit = trim_lower(end);
    const float css_font = fontSize / kCssFontScale;
    if (unit.empty()) { // unitless — factor of CSS font-size
        if (n > 0.05f && n < 5.f) lh = css_font * n;
        else if (n >= 5.f) lh = n;
    } else if (unit == "px" || unit == "pt") {
        if (unit == "pt") n *= (96.f/72.f);
        lh = std::max(n, 1.f);
    } else if (unit == "rem") {
        lh = std::max(kCssRootPx * n, 1.f);
    } else if (unit == "em") {
        lh = std::max(css_font * n, 1.f);
    } else if (unit == "%") {
        lh = std::max(css_font * (n/100.f), 1.f);
    }
    lh = std::min(lh, 200.f);
}

/* font-size value: Npx / Npt / Nrem / Nem / N% (em and % are relative to the
 * inherited size; rem is relative to the 16px CSS root), plus CSS keywords.
 * Absolute sizes are scaled by kCssFontScale so NanoVG matches browser sizing;
 * relative units inherit the already-scaled size so they never double-scale. */
void apply_font_size(const std::string &v, float &size) {
    if (v == "xx-small") { size = std::max(9.0f * kCssFontScale, kHtmlMinFontSize);  return; }
    if (v == "x-small")  { size = 10.0f * kCssFontScale; return; }
    if (v == "small")    { size = 13.0f * kCssFontScale; return; }
    if (v == "medium")   { size = 16.0f * kCssFontScale; return; }
    if (v == "large")    { size = 18.0f * kCssFontScale; return; }
    if (v == "x-large")  { size = 24.0f * kCssFontScale; return; }
    if (v == "xx-large") { size = 32.0f * kCssFontScale; return; }
    if (v == "smaller")  { size = std::max(size / 1.2f, kHtmlMinFontSize); return; }
    if (v == "larger")   { size = std::min(size * 1.2f, kHtmlMaxFontSize); return; }
    char *end = nullptr;
    float n = std::strtof(v.c_str(), &end);
    if (end == v.c_str() || n <= 0.0f || !css_finite(n))
        return;
    std::string unit = trim_lower(end);
    if (unit == "pt")       size = n * (96.0f / 72.0f) * kCssFontScale;
    else if (unit == "rem") size = n * kCssRootPx * kCssFontScale;
    else if (unit == "em")  size = size * n;
    else if (unit == "%")   size = size * (n / 100.0f);
    else                    size = n * kCssFontScale; // px (or unitless)
    size = std::min(std::max(size, kHtmlMinFontSize), kHtmlMaxFontSize);
}

/* CSS length: px / pt / rem / em / % / unitless.  "auto"/"none" are ignored. */
bool parse_css_len(const std::string &val, float &px, float &pct) {
    px = 0.0f;
    pct = 0.0f;
    if (val.empty() || val == "auto" || val == "none" || val == "initial")
        return false;
    char *end = nullptr;
    float n = std::strtof(val.c_str(), &end);
    if (end == val.c_str() || !css_finite(n))
        return false;
    if (std::fabs(n) > 1e6f) return false;
    std::string unit = trim_lower(end);
    if (unit == "%") {
        pct = n;
        return true;
    }
    if (unit == "pt")
        px = n * (96.0f / 72.0f);
    else if (unit == "rem" || unit == "em")
        px = n * kCssRootPx;
    else
        px = n;
    return px > 0.0f || pct > 0.0f;
}

static const std::pair<const char*,PropId> kPropMap[] = {
    {"background-color",P_BG_COLOR},{"background-image",P_BG_IMAGE},{"background",P_BG},
    {"border-radius",P_BORDER_RADIUS},{"border-color",P_BORDER_COLOR},{"border-style",P_BORDER_STYLE},{"border-width",P_BORDER_WIDTH},{"border",P_BORDER},
    {"box-sizing",P_BOX_SIZING},{"color",P_COLOR},{"display",P_DISPLAY},
    {"float",P_FLOAT},{"font-family",P_FONT_FAMILY},{"font-size",P_FONT_SIZE},{"font-style",P_FONT_STYLE},{"font-weight",P_FONT_WEIGHT},{"font",P_FONT},
    {"height",P_HEIGHT},{"letter-spacing",P_LETTER_SPACING},{"line-height",P_LINE_HEIGHT},
    {"margin",P_MARGIN},{"margin-left",P_MARGIN_LEFT},{"margin-right",P_MARGIN_RIGHT},
    {"max-height",P_MAX_HEIGHT},{"max-width",P_MAX_WIDTH},{"min-height",P_MIN_HEIGHT},{"min-width",P_MIN_WIDTH},
    {"mso-hide",P_MSO_HIDE},{"opacity",P_OPACITY},{"overflow",P_OVERFLOW},{"overflow-x",P_OVERFLOW_X},{"overflow-y",P_OVERFLOW_Y},
    {"padding",P_PADDING},{"padding-bottom",P_PADDING_BOTTOM},{"padding-left",P_PADDING_LEFT},{"padding-right",P_PADDING_RIGHT},{"padding-top",P_PADDING_TOP},
    {"text-align",P_TEXT_ALIGN},{"text-decoration",P_TEXT_DECOR},{"text-decoration-line",P_TEXT_DECOR},{"text-transform",P_TEXT_TRANSFORM},
    {"vertical-align",P_VERT_ALIGN},{"white-space",P_WHITE_SPACE},{"width",P_WIDTH},
};
static PropId lookup_prop(const std::string &k) {
    // tiny linear scan (40 entries, branch-predicted) — faster than hash for one tag
    for (auto &p: kPropMap) if (k==p.first) return p.second;
    return P_NONE;
}
// Forward decls for dispatch.  Trailing params are shared context: val_raw
// is the declaration value with original case (image URLs are case-sensitive),
// pid is the resolved property id — handlers that serve several property ids
// (border, padding-side) branch on it.
static void handle_color(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_bg(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_bg_image(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_font_size(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_font_shorthand(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_font_weight(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_font_style(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_text_decor(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_font_family(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_display(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_mso_hide(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_text_align(const std::string &v, Style &st, TextAlignment& a, bool& ha, BoxProps*, const char*, PropId);
static void handle_line_height(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_vert_align(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_float(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_padding_shorthand(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_padding_side(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_width(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_max_width(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_height(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_max_height(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_min_width(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_min_height(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_border(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_border_radius(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_letter_spacing(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_text_transform(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_opacity(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_white_space(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_box_sizing(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_overflow(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
static void handle_margin(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId);
struct PropHandler { PropId id; void (*fn)(const std::string&,Style&,TextAlignment&,bool&,BoxProps*,const char*,PropId); };
static const PropHandler kHandlers[] = {
    {P_COLOR,handle_color},{P_BG,handle_bg},{P_BG_COLOR,handle_bg},{P_BG_IMAGE,handle_bg_image},
    {P_FONT_SIZE,handle_font_size},{P_FONT,handle_font_shorthand},{P_FONT_WEIGHT,handle_font_weight},{P_FONT_STYLE,handle_font_style},{P_TEXT_DECOR,handle_text_decor},{P_FONT_FAMILY,handle_font_family},
    {P_DISPLAY,handle_display},{P_MSO_HIDE,handle_mso_hide},{P_TEXT_ALIGN,handle_text_align},{P_LINE_HEIGHT,handle_line_height},
    {P_VERT_ALIGN,handle_vert_align},{P_FLOAT,handle_float},
    {P_PADDING,handle_padding_shorthand},{P_PADDING_TOP,handle_padding_side},{P_PADDING_RIGHT,handle_padding_side},{P_PADDING_BOTTOM,handle_padding_side},{P_PADDING_LEFT,handle_padding_side},
    {P_WIDTH,handle_width},{P_MAX_WIDTH,handle_max_width},{P_HEIGHT,handle_height},{P_MAX_HEIGHT,handle_max_height},{P_MIN_WIDTH,handle_min_width},{P_MIN_HEIGHT,handle_min_height},
    {P_BORDER,handle_border},{P_BORDER_WIDTH,handle_border},{P_BORDER_COLOR,handle_border},{P_BORDER_STYLE,handle_border},{P_BORDER_RADIUS,handle_border_radius},
    {P_LETTER_SPACING,handle_letter_spacing},{P_TEXT_TRANSFORM,handle_text_transform},{P_OPACITY,handle_opacity},{P_WHITE_SPACE,handle_white_space},
    {P_BOX_SIZING,handle_box_sizing},{P_OVERFLOW,handle_overflow},{P_OVERFLOW_X,handle_overflow},{P_OVERFLOW_Y,handle_overflow},
    {P_MARGIN,handle_margin},{P_MARGIN_LEFT,handle_margin},{P_MARGIN_RIGHT,handle_margin},
};
static void (*handler_for(PropId id))(const std::string&,Style&,TextAlignment&,bool&,BoxProps*,const char*,PropId) {
    for (auto &h : kHandlers) {
        if (h.id == id)
            return h.fn;
    }
    return nullptr;
}
// Per-property implementations — moved verbatim from old if/else
static void handle_color(const std::string &val, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId){ bool ok=false; NVGcolor c=parse_html_color(val.c_str(),ok); if(ok) st.fgColor=c; }
static void handle_bg(const std::string &val, Style &st, TextAlignment &a, bool &ha, BoxProps *box, const char *val_raw, PropId pid){
    /* val arrives lower-cased from the dispatcher. */
    std::vector<std::string> toks; { size_t p=0; while(p<val.size()){ while(p<val.size() && std::isspace((unsigned char)val[p])) ++p; if(p>=val.size()) break; if(val.compare(p,4,"url(")==0){ size_t q=val.find(')',p); if(q==std::string::npos) q=val.size()-1; toks.push_back(val.substr(p,q-p+1)); p=q+1; } else { size_t q=val.find_first_of(" \t",p); toks.push_back(val.substr(p,q==std::string::npos?std::string::npos:q-p)); if(q==std::string::npos) break; p=q; } } }
    for(auto &tok:toks){ if(tok.rfind("url(",0)==0) continue; if(tok=="no-repeat"||tok=="repeat"||tok=="repeat-x"||tok=="repeat-y"||tok=="cover"||tok=="contain"||tok=="center"||tok=="left"||tok=="right"||tok=="top"||tok=="bottom"||tok.rfind("center/",0)==0) continue; bool ok=false; NVGcolor c=parse_html_color(tok.c_str(),ok); if(ok){ st.bgColor=c; break; } }
    /* "background: url(hero.jpg) #fff" — the shorthand carries the image
     * too.  val_raw keeps the URL's original case. */
    if(box && val.find("url(")!=std::string::npos) handle_bg_image(val, st, a, ha, box, val_raw, pid);
}
static void handle_bg_image(const std::string &val, Style &st, TextAlignment&, bool&, BoxProps *box, const char *val_raw, PropId) {
    (void)st;
    if (!box || !val_raw)
        return;
    /* val is already trim_lower(val_raw) from the dispatcher, so byte offsets
     * match 1:1 while slicing val_raw preserves the URL's original case. */
    size_t up = val.find("url(");
    if (up == std::string::npos)
        return;
    std::string_view raw(val_raw);
    if (up + 4 >= raw.size())
        return;
    size_t ustart = up + 4;
    size_t uend = raw.find(')', ustart);
    if (uend == std::string::npos)
        return;
    std::string url = trim(std::string(raw.substr(ustart, uend - ustart)));
    if (!url.empty() && (url.front() == '\'' || url.front() == '"'))
        url.erase(url.begin());
    if (!url.empty() && (url.back() == '\'' || url.back() == '"'))
        url.pop_back();
    if (!url.empty())
        box->bg_image_url = url;
}
static void handle_font_size(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId){ apply_font_size(v, st.fontSize); }
/* font: [style] [weight] size[/line-height] family… — take the
 * style/weight/size, ignore the family list (families normalize
 * elsewhere).  USAA's "font: bold 16px Arial, sans-serif" header. */
static void handle_font_shorthand(const std::string &val, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId) {
    size_t p = 0;
    bool got_size = false;
    while (p < val.size()) {
        while (p < val.size() && std::isspace((unsigned char)val[p])) ++p;
        if (p >= val.size()) break;
        size_t q = val.find_first_of(" \t", p);
        std::string tok = val.substr(p, q == std::string::npos ? std::string::npos : q - p);
        p = (q == std::string::npos) ? val.size() : q + 1;
        if (tok == "bold" || tok == "bolder") { st.bold = true; continue; }
        if (tok == "italic" || tok == "oblique") { st.italic = true; continue; }
        if (tok == "normal") { st.bold = false; st.italic = false; continue; }
        if (!got_size) {
            size_t slash = tok.find('/');
            float before = st.fontSize;
            apply_font_size(slash == std::string::npos ? tok : tok.substr(0, slash),
                            st.fontSize);
            if (st.fontSize != before)
                got_size = true;
        }
    }
}
static void handle_font_weight(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId){ if(v=="bold"||v=="bolder"||atoi(v.c_str())>=600) st.bold=true; else if(v=="normal"||v=="lighter"||(atoi(v.c_str())>0&&atoi(v.c_str())<600)) st.bold=false; }
static void handle_font_style(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId){ if(v=="italic"||v=="oblique") st.italic=true; else if(v=="normal") st.italic=false; }
static void handle_text_decor(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId){ if(v.find("none")!=std::string::npos){ st.underline=false; st.strike=false; } else { if(v.find("underline")!=std::string::npos) st.underline=true; if(v.find("line-through")!=std::string::npos) st.strike=true; } }
static void handle_font_family(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId){ if(v.find("mono")!=std::string::npos||v.find("courier")!=std::string::npos||v.find("consol")!=std::string::npos||v.find("menlo")!=std::string::npos) st.monospace=true; }
static void handle_display(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps *box, const char*, PropId){ if(v=="none") st.displayNone=true; else st.displayNone=false; if(box && v=="table-cell") box->table_cell=true; if(box && (v=="inline-flex"||v=="inline-block"||v=="inline")) box->inline_flex=true; if(box && v=="inline-flex") box->is_inline_flex=true; if(box) box->display_block=(v=="block"); }
static void handle_mso_hide(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId){ if(v=="all") st.displayNone=true; }
static void handle_text_align(const std::string &v, Style &, TextAlignment &a, bool &ha, BoxProps*, const char*, PropId){ if(v=="center"){a=TextAlignment::Center; ha=true;} else if(v=="right"){a=TextAlignment::Right; ha=true;} else if(v=="justify"){a=TextAlignment::Justify; ha=true;} else if(v=="left"){a=TextAlignment::Left; ha=true;} }
static void handle_line_height(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps *box, const char*, PropId){ apply_line_height(v, st.lineHeight, st.fontSize); if(box){ char *e=nullptr; float n=std::strtof(v.c_str(),&e); box->zero_line_height=(e!=v.c_str() && n==0.f); } }
static void handle_vert_align(const std::string &v, Style &st, TextAlignment&, bool&, BoxProps *box, const char*, PropId){ if(v=="super"){ st.superscript=true; st.verticalMiddle=false; } else if(v=="baseline"||v=="bottom"||v=="top"){ st.superscript=false; st.verticalMiddle=false; } else if(v=="middle"||v=="center"){ st.superscript=false; st.verticalMiddle=true; } if(box && (v=="middle"||v=="center")) box->align_middle=true; if(box) box->cell_valign=(v=="middle"||v=="center")?'m':(v=="bottom")?'b':(v=="top"||v=="baseline")?'t':0; }
static void handle_float(const std::string &v, Style&, TextAlignment&, bool&, BoxProps *box, const char*, PropId){ if(box) box->float_left=(v=="left"); }
static void handle_padding_shorthand(const std::string &val, Style &st, TextAlignment&, bool&, BoxProps *box, const char*, PropId) {
    std::vector<std::string> tok;
    size_t p = 0;
    while (p < val.size()) {
        while (p < val.size() && std::isspace((unsigned char)val[p]))
            ++p;
        if (p >= val.size())
            break;
        size_t q = val.find_first_of(" \t", p);
        tok.push_back(val.substr(p, q == std::string::npos ? std::string::npos : q - p));
        if (q == std::string::npos)
            break;
        p = q;
    }
    if (tok.empty())
        return;
    std::string top, right, bottom, left;
    if (tok.size() == 1) {
        top = right = bottom = left = tok[0];
    } else if (tok.size() == 2) {
        top = bottom = tok[0];
        right = left = tok[1];
    } else if (tok.size() == 3) {
        top = tok[0];
        right = left = tok[1];
        bottom = tok[2];
    } else {
        top = tok[0];
        right = tok[1];
        bottom = tok[2];
        left = tok[3];
    }
    float py = 0, pxv = 0, px1 = 0, pct1 = 0, px2 = 0, pct2 = 0;
    auto side_px = [](const std::string &v) {
        float px = 0, pct = 0;
        return (parse_css_len(v, px, pct) && pct == 0.f) ? std::max(px, 0.f) : 0.f;
    };
    if (box) {
        box->pad_t = side_px(top);
        box->pad_r = side_px(right);
        box->pad_b = side_px(bottom);
        box->pad_l = side_px(left);
    }
    if (parse_css_len(top, px1, pct1) && pct1 == 0.f)
        py = std::max(py, px1);
    if (parse_css_len(bottom, px1, pct1) && pct1 == 0.f)
        py = std::max(py, px1);
    if (parse_css_len(left, px2, pct2) && pct2 == 0.f)
        pxv = std::max(pxv, px2);
    if (parse_css_len(right, px2, pct2) && pct2 == 0.f)
        pxv = std::max(pxv, px2);
    if (py > 0) {
        st.padY = std::max(st.padY, py);
        if (box) box->pad_y = std::max(box->pad_y, py);
    }
    if (pxv > 0) {
        st.padX = std::max(st.padX, pxv);
        if (box) box->pad_x = std::max(box->pad_x, pxv);
    }
}
static void handle_padding_side(const std::string &val, Style &st, TextAlignment&, bool&, BoxProps *box, const char *val_raw, PropId side){
    (void)val_raw;
    float px=0,pct=0; if(!parse_css_len(val,px,pct)||pct!=0.f) return; if(box){ float v=std::max(px,0.f); if(side==P_PADDING_TOP) box->pad_t=v; else if(side==P_PADDING_BOTTOM) box->pad_b=v; else if(side==P_PADDING_LEFT) box->pad_l=v; else box->pad_r=v; } if(side==P_PADDING_TOP||side==P_PADDING_BOTTOM){ st.padY=std::max(st.padY,px); if(box) box->pad_y=std::max(box->pad_y,px);} else { st.padX=std::max(st.padX,px); if(box) box->pad_x=std::max(box->pad_x,px);} }
static void handle_width(const std::string &v, Style&, TextAlignment&, bool&, BoxProps *box, const char*, PropId){ if(!box) return; float px=0,pct=0; if(!parse_css_len(v,px,pct)) return; if(pct>0) box->width_pct=pct; else box->width_px=px; }
static void handle_max_width(const std::string &v, Style&, TextAlignment&, bool&, BoxProps *box, const char*, PropId){ if(!box) return; float px=0,pct=0; if(!parse_css_len(v,px,pct)) return; if(pct<=0) box->max_width_px=px; else if(box->width_pct<=0) box->width_pct=pct; }
static void handle_height(const std::string &v, Style&, TextAlignment&, bool&, BoxProps *box, const char*, PropId){ if(!box) return; float px=0,pct=0; if(!parse_css_len(v,px,pct)) return; if(pct<=0) box->height_px=px; }
static void handle_max_height(const std::string &v, Style&, TextAlignment&, bool&, BoxProps *box, const char*, PropId){ if(!box) return; float px=0,pct=0; if(!parse_css_len(v,px,pct)) return; if(pct<=0) box->max_height_px=px; }
static void handle_min_width(const std::string &v, Style&, TextAlignment&, bool&, BoxProps *box, const char*, PropId){ if(!box) return; float px=0,pct=0; if(parse_css_len(v,px,pct)&&pct==0.f) box->min_width_px=px; }
static void handle_min_height(const std::string &v, Style&, TextAlignment&, bool&, BoxProps *box, const char*, PropId){ if(!box) return; float px=0,pct=0; if(parse_css_len(v,px,pct)&&pct==0.f) box->min_height_px=px; }
static void handle_border(const std::string &val, Style &st, TextAlignment&, bool&, BoxProps*, const char *val_raw, PropId k){
    (void)val_raw;
    /* Covers border, border-width, border-color, border-style.  k is the
     * resolved property id: a generic `border` shorthand parses
     * width||color||style; border-color alone may imply width:1. */
    if(val=="none"||val=="0"||val=="0px"||val.find("none")==0){ if(k!=P_BORDER_COLOR) st.borderWidth=0; return; }
    size_t rp=0; while(rp<val.size()){ while(rp<val.size()&&std::isspace((unsigned char)val[rp])) ++rp; if(rp>=val.size()) break; size_t sp=val.find_first_of(" \t",rp); std::string tok=val.substr(rp, sp==std::string::npos?std::string::npos:sp-rp); rp=(sp==std::string::npos)?val.size():sp+1; if(tok=="solid"||tok=="dashed"||tok=="dotted"||tok=="double"||tok=="groove"||tok=="ridge") continue; float px=0,pct=0; if(parse_css_len(tok,px,pct)&&pct==0.f){ st.borderWidth=px; continue; } bool ok=false; NVGcolor c=parse_html_color(tok.c_str(),ok); if(ok){ st.borderColor=c; if(st.borderWidth<=0.f && k==P_BORDER_COLOR) st.borderWidth=1; } }
}
static void handle_border_radius(const std::string &val, Style&, TextAlignment&, bool&, BoxProps *box, const char*, PropId){ if(!box) return; float px=0,pct=0; size_t sp=val.find_first_of(" \t"); std::string a=(sp==std::string::npos)?val:val.substr(0,sp); if(parse_css_len(a,px,pct)){ if(pct>0) box->radius_px=9999.f; else if(px>0) box->radius_px=px; } }
/* Cascaded like any property: priceline's title cell resets an inherited
 * letter-spacing:1px with `normal`, which used to be ignored (max()). */
static void handle_letter_spacing(const std::string &val, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId){ if(val=="normal"){ st.letterSpacing=0.f; return; } float px=0,pct=0; if(parse_css_len(val,px,pct)&&pct==0.f) st.letterSpacing=px; }
static void handle_text_transform(const std::string &val, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId){ if(val.find("uppercase")!=std::string::npos) st.allCaps=true; else if(val.find("none")!=std::string::npos) st.allCaps=false; }
static void handle_opacity(const std::string &val, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId){ char *e=nullptr; float v=strtof(val.c_str(),&e); if(e!=val.c_str()) st.opacity=std::clamp(v,0.f,1.f); }
static void handle_white_space(const std::string &val, Style &st, TextAlignment&, bool&, BoxProps*, const char*, PropId){ if(val=="nowrap") st.whiteSpace=WhiteSpace::Nowrap; else if(val=="pre"||val=="pre-wrap") st.whiteSpace=WhiteSpace::Pre; else if(val=="normal") st.whiteSpace=WhiteSpace::Normal; }
static void handle_box_sizing(const std::string &val, Style&, TextAlignment&, bool&, BoxProps *box, const char*, PropId){ if(!box) return; if(val=="border-box") box->border_box=true; else if(val=="content-box") box->border_box=false; }
static void handle_overflow(const std::string &val, Style&, TextAlignment&, bool&, BoxProps *box, const char*, PropId){ if(!box) return; if(val=="hidden"||val=="clip") box->overflow_hidden=true; else if(val=="visible"||val=="auto"||val=="scroll") box->overflow_hidden=false; }
static void handle_margin(const std::string &val, Style&, TextAlignment&, bool&, BoxProps *box, const char*, PropId){ if(!box) return; if(val.find("auto")!=std::string::npos) box->center=true; }

void parse_style_decls(const char *css,
                              std::vector<ParsedDecl> &normal_out,
                              std::vector<ParsedDecl> &important_out) {
    if (!css || !*css)
        return;
    std::string_view str(css);
    size_t pos = 0;
    while (pos < str.size()) {
        size_t end = str.find(';', pos);
        std::string_view decl = str.substr(pos, end == std::string_view::npos
                                                ? std::string_view::npos : end - pos);
        pos = (end == std::string_view::npos) ? str.size() : end + 1;

        size_t colon = decl.find(':');
        if (colon == std::string_view::npos)
            continue;
        std::string key = trim_lower(std::string(decl.substr(0, colon)));
        /* Outlook mso-* is not CSS.  mso-border-alt:none must not clear
         * a real border:1px solid #FCD200 on the same style="" string. */
        if (key.rfind("mso-", 0) == 0 && key != "mso-hide")
            continue;

        PropId pid = lookup_prop(key);
        if (pid == P_NONE)
            continue;

        /* val_raw keeps the declaration value's original case (image URLs
         * are case-sensitive); val is the lower-cased form used for
         * property matching. */
        std::string val_raw = trim(std::string(decl.substr(colon + 1)));
        std::string val = trim_lower(val_raw);
        if (val.empty())
            continue;
        bool important = false;
        /* "!important" and the spec-legal "! important" (whitespace before
         * the bang) both count.  val is already lower-cased. */
        size_t bang = val.rfind('!');
        if (bang != std::string::npos &&
            trim(val.substr(bang + 1)) == "important") {
            important = true;
            val = trim(val.substr(0, bang));
            size_t rbang = val_raw.rfind('!');
            if (rbang != std::string::npos)
                val_raw = trim(val_raw.substr(0, rbang));
        }
        if (val.empty())
            continue;

        ParsedDecl d;
        d.pid = pid;
        d.val = std::move(val);
        if (pid == P_BG || pid == P_BG_IMAGE)
            d.val_raw = std::move(val_raw);
        (important ? important_out : normal_out).push_back(std::move(d));
    }
}

void apply_parsed_decls(const std::vector<ParsedDecl> &decls,
                        Style &st, TextAlignment &align,
                        bool &has_align, BoxProps *box) {
    for (const ParsedDecl &d : decls) {
        auto fn = handler_for(d.pid);
        if (fn)
            fn(d.val, st, align, has_align, box,
               d.val_raw.empty() ? d.val.c_str() : d.val_raw.c_str(), d.pid);
    }
}

void apply_style_attr(const char *css, Style &st,
                      TextAlignment &align, bool &has_align,
                      BoxProps *box,
                      ApplyMode mode) {
    if (!css || !*css)
        return;
    std::vector<ParsedDecl> normal, important;
    parse_style_decls(css, normal, important);
    if (mode != ApplyMode::Important)
        apply_parsed_decls(normal, st, align, has_align, box);
    if (mode != ApplyMode::NonImportant)
        apply_parsed_decls(important, st, align, has_align, box);
}

// ---------------------------------------------------------------------------
// Stylesheet: <style> blocks from the mail (class / id / element selectors,
// prefers-color-scheme media). Inline style="" still wins.
// ---------------------------------------------------------------------------
static void register_elem_node(GumboElement *el, GumboNode *node);

void collect_style_text(GumboNode *node, std::string &out, int depth) {
    if (!node || depth > 200) return;
    if (node->type == GUMBO_NODE_DOCUMENT) {
        GumboVector *kids = &node->v.document.children;
        for (unsigned i = 0; i < kids->length; ++i)
            collect_style_text((GumboNode *)kids->data[i], out, depth + 1);
        return;
    }
    if (node->type != GUMBO_NODE_ELEMENT) return;
    GumboElement *el = &node->v.element;
    register_elem_node(el, node);
    if (el->tag == GUMBO_TAG_STYLE) {
        for (unsigned i = 0; i < el->children.length; ++i) {
            GumboNode *c = (GumboNode *)el->children.data[i];
            if (c->type == GUMBO_NODE_TEXT || c->type == GUMBO_NODE_CDATA)
                out.append(c->v.text.text);
        }
        out += '\n';
        return;
    }
    for (unsigned i = 0; i < el->children.length; ++i)
        collect_style_text((GumboNode *)el->children.data[i], out, depth + 1);
}

std::string strip_css_comments(const std::string &in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ) {
        if (i + 1 < in.size() && in[i] == '/' && in[i + 1] == '*') {
            i += 2;
            while (i + 1 < in.size() && !(in[i] == '*' && in[i + 1] == '/'))
                ++i;
            if (i + 1 < in.size()) i += 2;
            out += ' ';
        } else {
            out += in[i++];
        }
    }
    return out;
}

size_t css_match_brace(const std::string &s, size_t open) {
    int d = 0;
    for (size_t i = open; i < s.size(); ++i) {
        if (s[i] == '{') ++d;
        else if (s[i] == '}') {
            if (--d == 0) return i;
        }
    }
    return std::string::npos;
}

void css_skip_ws(const std::string &s, size_t &i, size_t end) {
    while (i < end && std::isspace((unsigned char)s[i])) ++i;
}

static bool parse_simple_token(const std::string &raw_tok, SimpleSel &out,
                               int &spec_out) {
    out = SimpleSel{};
    spec_out = 0;
    if (raw_tok.empty())
        return false;

    /* Strip [...] attribute groups in-place so patterns like `*[class].ib_t`
     * or `a[x-apple-data-detectors]` preserve trailing classes/pseudos. */
    std::string tok;
    tok.reserve(raw_tok.size());
    for (size_t i = 0; i < raw_tok.size(); ) {
        if (raw_tok[i] == '[') {
            size_t close = raw_tok.find(']', i + 1);
            if (close == std::string::npos) return false;
            i = close + 1;
        } else {
            tok += raw_tok[i++];
        }
    }
    if (tok.empty())
        return false;

    /* Handle trailing pseudo-classes / pseudo-elements.
     * Reject interactive states (:hover, :focus, :active) and pseudo-elements
     * (::before, ::after) so they never paint on resting elements; support
     * :first-child / :last-child and allow :link / :visited. */
    size_t colon = tok.find(':');
    if (colon != std::string::npos) {
        std::string tail = tok.substr(colon);
        tok = tok.substr(0, colon);
        if (tail == ":first-child") {
            out.pseudo = SelPseudo::FirstChild;
            spec_out += 10;
        } else if (tail == ":last-child") {
            out.pseudo = SelPseudo::LastChild;
            spec_out += 10;
        } else if (tail == ":link" || tail == ":visited") {
            // match normal <a>
        } else {
            return false;
        }
    }

    size_t i = 0;
    if (i < tok.size() && tok[i] != '.' && tok[i] != '#') {
        if (tok[i] == '*') {
            ++i;
        } else {
            size_t j = i;
            while (j < tok.size() && (std::isalnum((unsigned char)tok[j]) ||
                                      tok[j] == '-' || tok[j] == '_'))
                ++j;
            if (j == i) return false;
            out.tag = tok.substr(i, j - i);
            i = j;
        }
    }
    while (i < tok.size()) {
        if (tok[i] == '.' || tok[i] == '#') {
            char kind = tok[i++];
            size_t j = i;
            while (j < tok.size() && (std::isalnum((unsigned char)tok[j]) ||
                                      tok[j] == '-' || tok[j] == '_'))
                ++j;
            if (j == i) return false;
            std::string ident = tok.substr(i, j - i);
            if (kind == '.') out.classes.push_back(std::move(ident));
            else             out.id = std::move(ident);
            i = j;
        } else {
            return false;
        }
    }
    if (out.tag.empty() && out.id.empty() && out.classes.empty())
        return false;
    spec_out += (out.id.empty() ? 0 : 100) +
                (int)out.classes.size() * 10 +
                (out.tag.empty() ? 0 : 1);
    return true;
}

bool parse_simple_selector(const std::string &raw, CssSel &out) {
    // Gmail/Outlook data-ogsc hack: [data-ogsc] or [data-ogsb] wraps dark-mode overrides.
    // Those rules are for Gmail's custom dark mode engine and must be ignored in our
    // normal renderer (otherwise white link colors leak onto white background, e.g.
    // bookAuthorName a => #fff on #fff invisible author name).
    std::string s = trim_lower(raw);
    if (s.empty() || s.find("[data-og") != std::string::npos)
        return false;

    /* Tokenize compound selector chain, tracking '>' vs descendant combinator.
     * Sibling combinators ('+', '~') are rejected rather than misread as ancestors. */
    std::vector<std::string> toks;
    std::vector<bool> combs; // combs[k] = true if '>' between toks[k] and toks[k+1]
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && std::isspace((unsigned char)s[i])) ++i;
        if (i >= s.size()) break;
        if (s[i] == '+' || s[i] == '~')
            return false;
        if (s[i] == '>') {
            if (toks.empty() || combs.size() >= toks.size())
                return false;
            combs.push_back(true);
            ++i;
            continue;
        }
        if (!toks.empty() && combs.size() < toks.size())
            combs.push_back(false);
        size_t start = i;
        int bracket = 0;
        while (i < s.size()) {
            char c = s[i];
            if (c == '[') ++bracket;
            else if (c == ']' && bracket > 0) --bracket;
            else if (bracket == 0 && (std::isspace((unsigned char)c) ||
                                      c == '>' || c == '+' || c == '~'))
                break;
            ++i;
        }
        if (bracket != 0)
            return false;
        toks.push_back(s.substr(start, i - start));
    }
    if (toks.empty() || combs.size() + 1 != toks.size())
        return false;

    out = CssSel{};
    int total_spec = 0;
    int tspec = 0;
    if (!parse_simple_token(toks.back(), out.target, tspec))
        return false;
    total_spec += tspec;

    out.ancestors.reserve(toks.size() - 1);
    for (int k = (int)toks.size() - 2; k >= 0; --k) {
        SimpleSel a;
        int aspec = 0;
        if (!parse_simple_token(toks[k], a, aspec))
            return false;
        a.direct_child = combs[k];
        total_spec += aspec;
        out.ancestors.push_back(std::move(a));
    }
    out.spec = total_spec;
    return true;
}

CssMedia parse_css_media(const std::string &q) {
    std::string l = trim_lower(q);
    if (l.find("prefers-color-scheme") != std::string::npos) {
        if (l.find("dark") != std::string::npos)  return CssMedia::Dark;
        if (l.find("light") != std::string::npos) return CssMedia::Light;
    }
    /* Email pane is treated as a desktop-width reader, matching Firefox
     * at a normal window size — skip phone-only breakpoints.  Real
     * templates commonly use 600/620/640/650 as their "mobile" cutoff
     * (not just 480), so the assumed viewport needs headroom past 600
     * or their max-width query stays applied (forcing single-column
     * mobile layout) while the matching min-width query — which carries
     * the real desktop column widths — gets skipped instead. */
    constexpr float kAssumedViewportPx = 660.0f;
    /* Hardware device width, not the pane.  PennyMac's
     * `@media (max-device-width: 768px) { #main_container { width:375px } }`
     * must not match here — Firefox on a PC ignores it, and applying it
     * locked the whole letter to 375px while inner 600px wrappers
     * overflowed (negative x).  Probe the longer keys first. */
    constexpr float kAssumedDevicePx = 1280.0f;
    auto media_px = [&](const char *key) -> float {
        size_t p = l.find(key);
        if (p == std::string::npos) return -1.0f;
        p += std::strlen(key);
        while (p < l.size() && (l[p] == ':' || std::isspace((unsigned char)l[p])))
            ++p;
        char *end = nullptr;
        float n = std::strtof(l.c_str() + p, &end);
        return (end == l.c_str() + p) ? -1.0f : n;
    };
    float maxdw = media_px("max-device-width");
    if (maxdw > 0.0f && maxdw < kAssumedDevicePx)
        return CssMedia::Skip;
    float mindw = media_px("min-device-width");
    if (mindw > kAssumedDevicePx)
        return CssMedia::Skip;
    float maxw = media_px("max-width");
    if (maxw > 0.0f && maxw < kAssumedViewportPx)
        return CssMedia::Skip;
    float minw = media_px("min-width");
    if (minw > kAssumedViewportPx)
        return CssMedia::Skip;
    return CssMedia::Any;
}

void parse_css_rules(const std::string &s, size_t &i, size_t end,
                     CssMedia media, Stylesheet &ss, int &order);

void parse_css_at_rule(const std::string &s, size_t &i, size_t end,
                       Stylesheet &ss, int &order) {
    size_t start = i;
    while (i < end && s[i] != '{' && s[i] != ';') ++i;
    std::string head = s.substr(start, i - start);
    if (i >= end) return;
    if (s[i] == ';') { ++i; return; }
    size_t close = css_match_brace(s, i);
    if (close == std::string::npos) { i = end; return; }
    std::string q = trim_lower(head);
    if (q.rfind("@media", 0) == 0) {
        CssMedia inner = parse_css_media(head);
        if (inner != CssMedia::Skip) {
            size_t j = i + 1;
            parse_css_rules(s, j, close, inner, ss, order);
        }
    }
    i = close + 1;
}

void parse_css_rules(const std::string &s, size_t &i, size_t end,
                     CssMedia media, Stylesheet &ss, int &order) {
    while (i < end) {
        css_skip_ws(s, i, end);
        if (i >= end) break;
        if (s[i] == '}') { ++i; break; }
        if (s[i] == '@') {
            parse_css_at_rule(s, i, end, ss, order);
            continue;
        }
        size_t sel_b = i;
        while (i < end && s[i] != '{') ++i;
        if (i >= end) break;
        std::string selectors = s.substr(sel_b, i - sel_b);
        size_t close = css_match_brace(s, i);
        if (close == std::string::npos) { i = end; break; }
        std::string decls = s.substr(i + 1, close - (i + 1));
        i = close + 1;
        /* Pre-parse declarations once per rule block (shared across comma-
         * separated selectors) so apply_css never re-tokenizes CSS strings. */
        std::vector<ParsedDecl> normal_decls, important_decls;
        parse_style_decls(decls.c_str(), normal_decls, important_decls);
        if (normal_decls.empty() && important_decls.empty())
            continue;
        size_t p = 0;
        while (p < selectors.size()) {
            size_t c = selectors.find(',', p);
            std::string one = selectors.substr(
                p, c == std::string::npos ? std::string::npos : c - p);
            p = (c == std::string::npos) ? selectors.size() : c + 1;
            CssSel sel;
            if (!parse_simple_selector(one, sel))
                continue;
            CssRule r;
            r.sel = std::move(sel);
            r.normal_decls = normal_decls;
            r.important_decls = important_decls;
            r.order = order++;
            r.media = media;
            ss.rules.push_back(std::move(r));
        }
    }
}

void Stylesheet::build_index() const {
    if (indexed) return;
    indexed = true;
    by_id.clear(); by_class.clear(); by_tag.clear();
    /* parse_simple_selector() rejects any selector with no tag/id/class
     * primary key, and parse_css_rules() drops those, so every rule here has
     * one and is reachable from a primary bucket — there is no keyless
     * "universal" case to index. */
    for (const auto &r : rules) {
        if (!r.sel.target.id.empty()) by_id[r.sel.target.id].push_back(&r);
        for (auto &cl : r.sel.target.classes) by_class[cl].push_back(&r);
        if (!r.sel.target.tag.empty()) by_tag[r.sel.target.tag].push_back(&r);
    }
}

void parse_stylesheet(const std::string &css, Stylesheet &ss) {
    std::string s = strip_css_comments(css);
    size_t i = 0;
    int order = 0;
    ss.indexed = false;
    parse_css_rules(s, i, s.size(), CssMedia::Any, ss, order);
    ss.build_index();
}

/* Strings live in the deque. The hash table only stores an index, so
 * rehash never walks a node whose first bytes are URL text. push_back
 * does not move existing deque elements. */
static thread_local std::deque<ElemMemo> g_elem_store;
static thread_local std::unordered_map<GumboElement*, uint32_t> g_elem_index;
static thread_local std::unordered_map<GumboElement*, GumboNode*> g_elem_nodes;

static void register_elem_node(GumboElement *el, GumboNode *node) {
    g_elem_nodes[el] = node;
}

ElemMemo &elem_memo_mut(GumboElement *el) {
    auto it = g_elem_index.find(el);
    if (it != g_elem_index.end()) return g_elem_store[it->second];
    ElemMemo m;
    auto nit = g_elem_nodes.find(el);
    if (nit != g_elem_nodes.end())
        m.node = nit->second;
    const char *n = gumbo_normalized_tagname(el->tag);
    m.tag = (n && *n) ? trim_lower(n) : std::string{};
    const char *cid = attr(el, "id");
    m.id = cid ? trim_lower(cid) : std::string{};
    const char *c = attr(el, "class");
    if (c) {
        m.classes_buf = trim_lower(c);
        size_t i2 = 0;
        while (i2 < m.classes_buf.size()) {
            while (i2 < m.classes_buf.size() && std::isspace((unsigned char)m.classes_buf[i2])) ++i2;
            size_t j = i2;
            while (j < m.classes_buf.size() && !std::isspace((unsigned char)m.classes_buf[j])) ++j;
            if (j > i2 && j - i2 <= 0xffffffffu)
                m.classes.push_back({ (uint32_t)i2, (uint32_t)(j - i2) });
            i2 = j;
        }
    }
    uint32_t idx = (uint32_t)g_elem_store.size();
    g_elem_store.push_back(std::move(m));
    g_elem_index.emplace(el, idx);
    return g_elem_store[idx];
}

const ElemMemo &elem_memo(GumboElement *el) {
    return elem_memo_mut(el);
}

void ensure_inline_parsed(ElemMemo &mm, GumboElement *el) {
    if (mm.inline_parsed) return;
    mm.inline_parsed = true;
    if (const char *style_attr = attr(el, "style"))
        parse_style_decls(style_attr, mm.inline_normal, mm.inline_important);
}

void elem_memo_clear() {
    g_elem_index.clear();
    g_elem_store.clear();
    g_elem_nodes.clear();
}

static bool node_matches_pseudo(SelPseudo pseudo, GumboNode *node) {
    if (pseudo == SelPseudo::None) return true;
    if (!node || !node->parent || node->parent->type != GUMBO_NODE_ELEMENT)
        return false;
    const GumboVector &sibs = node->parent->v.element.children;
    if (pseudo == SelPseudo::FirstChild) {
        for (unsigned i = 0; i < sibs.length; ++i) {
            GumboNode *sn = (GumboNode *)sibs.data[i];
            if (sn->type == GUMBO_NODE_ELEMENT)
                return sn == node;
        }
        return false;
    }
    if (pseudo == SelPseudo::LastChild) {
        for (int i = (int)sibs.length - 1; i >= 0; --i) {
            GumboNode *sn = (GumboNode *)sibs.data[i];
            if (sn->type == GUMBO_NODE_ELEMENT)
                return sn == node;
        }
        return false;
    }
    return false;
}

static bool simple_sel_matches(const SimpleSel &s, GumboElement *el, GumboNode *node) {
    const ElemMemo &m = elem_memo(el);
    if (!s.tag.empty() && s.tag != m.tag)
        return false;
    if (!s.id.empty() && s.id != m.id)
        return false;
    for (const auto &need : s.classes) {
        if (!m.has_class(need))
            return false;
    }
    if (s.pseudo != SelPseudo::None) {
        GumboNode *n = node ? node : m.node;
        if (!node_matches_pseudo(s.pseudo, n))
            return false;
    }
    return true;
}

static bool match_ancestors(const std::vector<SimpleSel> &ancs, size_t idx,
                            GumboNode *parent_node) {
    if (idx >= ancs.size())
        return true;
    const SimpleSel &need = ancs[idx];
    if (need.direct_child) {
        if (!parent_node || parent_node->type != GUMBO_NODE_ELEMENT)
            return false;
        if (!simple_sel_matches(need, &parent_node->v.element, parent_node))
            return false;
        return match_ancestors(ancs, idx + 1, parent_node->parent);
    }
    for (GumboNode *p = parent_node; p; p = p->parent) {
        if (p->type != GUMBO_NODE_ELEMENT)
            continue;
        if (simple_sel_matches(need, &p->v.element, p) &&
            match_ancestors(ancs, idx + 1, p->parent))
            return true;
    }
    return false;
}

bool css_sel_matches(const CssSel &sel, GumboElement *el, GumboNode *node) {
    if (!simple_sel_matches(sel.target, el, node))
        return false;
    if (sel.ancestors.empty())
        return true;
    GumboNode *start = node ? node : elem_memo(el).node;
    return match_ancestors(sel.ancestors, 0, start ? start->parent : nullptr);
}

static void ensure_matched_rules(ElemMemo &mm, GumboElement *el,
                                 const Stylesheet &sheet, bool dark,
                                 GumboNode *node) {
    if (mm.rules_matched) return;
    mm.rules_matched = true;
    if (!sheet.indexed) sheet.build_index();
    GumboNode *resolved_node = node ? node : mm.node;
    if (!mm.node && resolved_node) mm.node = resolved_node;

    struct Hit { int spec, order; const CssRule *r; };
    std::vector<Hit> hits;
    hits.reserve(8);
    // Fast-path: collect bucketed candidates and dedup via sort+unique (no hash).
    std::vector<const CssRule*> cand;
    cand.reserve(32);
    auto add_bucket = [&](const std::vector<const CssRule*> &b){
        cand.insert(cand.end(), b.begin(), b.end());
    };
    if (!mm.id.empty()) { auto it = sheet.by_id.find(mm.id); if (it!=sheet.by_id.end()) add_bucket(it->second); }
    for (ElemMemo::Span s : mm.classes) {
        auto it = sheet.by_class.find(mm.classes_buf.substr(s.off, s.len));
        if (it != sheet.by_class.end()) add_bucket(it->second);
    }
    if (!mm.tag.empty()) { auto it = sheet.by_tag.find(mm.tag); if (it!=sheet.by_tag.end()) add_bucket(it->second); }
    if (!cand.empty()) {
        std::sort(cand.begin(), cand.end());
        cand.erase(std::unique(cand.begin(), cand.end()), cand.end());
        for (const CssRule *rp : cand) {
            const auto &r = *rp;
            if (r.media == CssMedia::Skip) continue;
            if (r.media == CssMedia::Dark && !dark) continue;
            if (r.media == CssMedia::Light && dark) continue;
            // css_sel_matches does the full selector plus the ancestor walk.
            if (!css_sel_matches(r.sel, el, resolved_node)) continue;
            hits.push_back({ r.sel.spec, r.order, &r });
        }
    }
    std::sort(hits.begin(), hits.end(), [](const Hit &a, const Hit &b) {
        if (a.spec != b.spec) return a.spec < b.spec;
        return a.order < b.order;
    });
    mm.matched_rules.reserve(hits.size());
    for (const Hit &h : hits)
        mm.matched_rules.push_back(h.r);
}

void apply_css(GumboElement *el, Style &st, TextAlignment &align,
               const Stylesheet &sheet, bool dark, BoxProps *box,
               ApplyMode mode, GumboNode *node,
               bool *out_has_align) {
    ElemMemo &mm = elem_memo_mut(el);
    ensure_matched_rules(mm, el, sheet, dark, node);
    bool dummy = false;
    bool &ha = out_has_align ? *out_has_align : dummy;
    for (const CssRule *r : mm.matched_rules) {
        if (mode != ApplyMode::Important && !r->normal_decls.empty())
            apply_parsed_decls(r->normal_decls, st, align, ha, box);
        if (mode != ApplyMode::NonImportant && !r->important_decls.empty())
            apply_parsed_decls(r->important_decls, st, align, ha, box);
    }
}

/* padding / border / background are not inherited.  They paint on the
 * widget (HtmlBlock) or on the inline run that set them.  Copying a
 * TD's padY onto every descendant run made 63px lines and clipped the
 * Learn More pill (fill was recorded only on a later paint that the
 * fast path then skipped). */
void reset_box_style(Style &st) {
    st.padX = 0.f;
    st.padY = 0.f;
    st.borderWidth = 0.f;
    st.bgColor = nvgRGBA(0, 0, 0, 0);
    st.borderColor = nvgRGBA(0, 0, 0, 0);
    // linkUrl intentionally NOT cleared — inherited from <a> ancestor so
    // nested <b> inside <a> retains the href for hit-testing.
}

/* Non-important stylesheet, presentational, non-important inline,
 * then !important stylesheet, then !important inline — so MJML's
 * `.mj-column-per-33 { width:33% !important }` beats inline width:100%. */
void apply_cascade(GumboElement *el, Style &st, TextAlignment &align,
                   const Builder &B, BoxProps *box,
                   GumboNode *node,
                   bool *out_has_align) {
    ElemMemo &mm = elem_memo_mut(el);
    ensure_inline_parsed(mm, el);
    bool dummy = false;
    bool &has_align = out_has_align ? *out_has_align : dummy;

    apply_css(el, st, align, B.sheet, B.dark, box, ApplyMode::NonImportant, node, &has_align);
    if (const char *align_attr = attr(el, "align")) {
        std::string av = trim_lower(align_attr);
        handle_text_align(av, st, align, has_align, box, av.c_str(), P_TEXT_ALIGN);
    }
    if (!mm.inline_normal.empty())
        apply_parsed_decls(mm.inline_normal, st, align, has_align, box);
    apply_css(el, st, align, B.sheet, B.dark, box, ApplyMode::Important, node, &has_align);
    if (!mm.inline_important.empty())
        apply_parsed_decls(mm.inline_important, st, align, has_align, box);
    /* Host parchment card. Message rules (text-align:right !important,
     * margin:auto, a fixed width) must not move it. Inline !important
     * already ran; this still wins when the rule is on an ancestor and
     * the paragraph stamps that inherited alignment. */
    if (const char *chrome = attr(el, "data-nmail-chrome")) {
        align = TextAlignment::Left;
        has_align = true;
        st.displayNone = false;
        if (box) {
            box->center = false;
            box->float_left = false;
            box->inline_flex = false;
            box->is_inline_flex = false;
            box->align_middle = false;
            box->max_width_px = 0.f;
            box->width_px = 0.f;
            box->width_pct = std::string(chrome) == "root" ? 100.f : 0.f;
        }
    }
}

/* Compute and cache element-intrinsic cascade results once per element.
 * All non-inherited box/background/display/border/self-align queries read
 * from this cache in O(1) instead of re-running apply_cascade 6-10x per cell. */
const ElemMemo &elem_self_cascade(GumboElement *el, const Builder &B) {
    ElemMemo &mm = elem_memo_mut(el);
    if (mm.self_cached)
        return mm;
    mm.self_cached = true;
    ensure_inline_parsed(mm, el);

    Style st;
    TextAlignment a = TextAlignment::Left;
    bool has_align = false;
    apply_css(el, st, a, B.sheet, B.dark, &mm.self_box, ApplyMode::NonImportant, mm.node, &has_align);
    if (const char *bg = attr(el, "bgcolor")) {
        bool ok = false;
        NVGcolor c = parse_html_color(bg, ok);
        if (ok) st.bgColor = c;
    }
    if (const char *align_attr = attr(el, "align")) {
        std::string av = trim_lower(align_attr);
        handle_text_align(av, st, a, has_align, &mm.self_box, av.c_str(), P_TEXT_ALIGN);
    }
    if (!mm.inline_normal.empty())
        apply_parsed_decls(mm.inline_normal, st, a, has_align, &mm.self_box);
    apply_css(el, st, a, B.sheet, B.dark, &mm.self_box, ApplyMode::Important, mm.node, &has_align);
    if (!mm.inline_important.empty())
        apply_parsed_decls(mm.inline_important, st, a, has_align, &mm.self_box);
    if (const char *chrome = attr(el, "data-nmail-chrome")) {
        a = TextAlignment::Left;
        has_align = true;
        st.displayNone = false;
        mm.self_box.center = false;
        mm.self_box.float_left = false;
        mm.self_box.inline_flex = false;
        mm.self_box.is_inline_flex = false;
        mm.self_box.align_middle = false;
        mm.self_box.max_width_px = 0.f;
        mm.self_box.width_px = 0.f;
        mm.self_box.width_pct = std::string(chrome) == "root" ? 100.f : 0.f;
    }

    mm.self_display_none = st.displayNone;
    mm.self_border_w = st.borderWidth;
    mm.self_border_color = st.borderColor;
    mm.self_bg = st.bgColor;
    mm.self_has_align = has_align;
    mm.self_align = a;
    return mm;
}

} // namespace nmail_html
