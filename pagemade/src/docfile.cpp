/*
 * pagemade/docfile.cpp — see docfile.h.
 *
 * document.json is written with JsonOut (json_util.h: floats in their
 * shortest round-trip form, so files stay readable and diffable) and read
 * with dict.h.
 */
#include "docfile.h"
#include "file_replace.h"
#include "json_util.h"
#include "uri.h"

#include <miniz.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>

namespace pagemade {

namespace {

using namespace json;

/* ---- Names for enums (the rest are in json_util.h) ------------------------ */

const char *tab_name(TabAlign a) {
    switch (a) {
    case TabAlign::Left: return "left";
    case TabAlign::Center: return "center";
    case TabAlign::Right: return "right";
    case TabAlign::Decimal: return "decimal";
    }
    return "left";
}
TabAlign tab_from(const std::string &s) {
    return s == "center" ? TabAlign::Center : s == "right" ? TabAlign::Right :
           s == "decimal" ? TabAlign::Decimal : TabAlign::Left;
}

const char *valign_name(VAlign v) {
    switch (v) {
    case VAlign::Top: return "top";
    case VAlign::Center: return "center";
    case VAlign::Bottom: return "bottom";
    case VAlign::Justify: return "justify";
    }
    return "top";
}
VAlign valign_from(const std::string &s) {
    return s == "center" ? VAlign::Center : s == "bottom" ? VAlign::Bottom :
           s == "justify" ? VAlign::Justify : VAlign::Top;
}

/* ---- Model -> JSON (only what differs from the defaults) ------------------ */

void write_color(JsonOut &j, const char *key, const Color &c) {
    j.key(key).numbers({c.r, c.g, c.b, c.a});
}

void write_char_style(JsonOut &j, const CharStyle &cs) {
    const CharStyle d;
    j.begin_object();
    if (cs.family != d.family) j.key("family").value(cs.family);
    if (!cs.face.empty() && cs.face != FontLibrary::style_name(cs.bold, cs.italic))
        j.key("face").value(cs.face);
    if (cs.bold) j.key("bold").value(true);
    if (cs.italic) j.key("italic").value(true);
    if (cs.caps == Caps::Small) j.key("caps").value("small");
    else if (cs.caps == Caps::All) j.key("caps").value("all");
    if (cs.underline) j.key("underline").value(true);
    if (cs.strike) j.key("strike").value(true);
    if (cs.size != d.size) j.key("size").value(cs.size);
    if (cs.leading != d.leading) j.key("leading").value(cs.leading);
    if (cs.tracking != d.tracking) j.key("tracking").value(cs.tracking);
    if (cs.hscale != d.hscale) j.key("hscale").value(cs.hscale);
    if (cs.baseline_shift != d.baseline_shift) j.key("baseline_shift").value(cs.baseline_shift);
    if (!cs.kerning) j.key("kerning").value(false);
    if (!cs.ligatures) j.key("ligatures").value(false);
    if (cs.no_break) j.key("no_break").value(true);
    if (!(cs.color == d.color)) write_color(j, "color", cs.color);
    if (cs.swatch != d.swatch) j.key("swatch").value(cs.swatch);
    if (cs.tint != d.tint) j.key("tint").value(cs.tint);
    if (!cs.char_style.empty()) j.key("char_style").value(cs.char_style);
    j.end_object();
}

void write_para_style(JsonOut &j, const ParaStyle &ps) {
    const ParaStyle d;
    j.begin_object();
    if (!ps.name.empty()) j.key("name").value(ps.name);
    if (ps.align != d.align) j.key("align").value(align_name(ps.align));
    if (ps.left_indent != d.left_indent) j.key("left_indent").value(ps.left_indent);
    if (ps.right_indent != d.right_indent) j.key("right_indent").value(ps.right_indent);
    if (ps.first_indent != d.first_indent) j.key("first_indent").value(ps.first_indent);
    if (ps.last_indent != d.last_indent) j.key("last_indent").value(ps.last_indent);
    if (ps.space_before != d.space_before) j.key("space_before").value(ps.space_before);
    if (ps.space_after != d.space_after) j.key("space_after").value(ps.space_after);
    if (ps.autoleading != d.autoleading) j.key("autoleading").value(ps.autoleading);
    if (ps.line_spacing != d.line_spacing) j.key("line_spacing").value(ps.line_spacing);
    if (ps.extra_spacing != d.extra_spacing) j.key("extra_spacing").value(ps.extra_spacing);
    if (ps.leading_method != d.leading_method)
        j.key("leading_method").value(ps.leading_method == LeadingMethod::Baseline ? "baseline"
                                                                                   : "top_of_caps");
    if (ps.drop_lines != d.drop_lines) j.key("drop_lines").value(ps.drop_lines);
    if (ps.drop_chars != d.drop_chars) j.key("drop_chars").value(ps.drop_chars);
    if (ps.drop_scale != d.drop_scale) j.key("drop_scale").value(ps.drop_scale);
    if (ps.keep_together) j.key("keep_together").value(true);
    if (ps.keep_with_next) j.key("keep_with_next").value(true);
    if (ps.start_new_frame) j.key("start_new_frame").value(true);
    if (ps.orphans != d.orphans) j.key("orphans").value(ps.orphans);
    if (ps.widows != d.widows) j.key("widows").value(ps.widows);
    if (ps.list != ListKind::None) {
        j.key("list").value(ps.list == ListKind::Bullet ? "bullet" : "number");
        if (ps.bullet != d.bullet) j.key("bullet").value(ps.bullet);
        static const char *formats[] = {"1", "a", "A", "i", "I"};
        if (ps.number_format != d.number_format)
            j.key("number_format").value(formats[(int) ps.number_format]);
        if (ps.number_suffix != d.number_suffix) j.key("number_suffix").value(ps.number_suffix);
        if (ps.list_start != d.list_start) j.key("list_start").value(ps.list_start);
    }
    if (ps.word_min != d.word_min || ps.word_desired != d.word_desired || ps.word_max != d.word_max)
        j.key("word_spacing").numbers({ps.word_min, ps.word_desired, ps.word_max});
    if (ps.letter_min != d.letter_min || ps.letter_desired != d.letter_desired ||
        ps.letter_max != d.letter_max)
        j.key("letter_spacing").numbers({ps.letter_min, ps.letter_desired, ps.letter_max});
    if (!ps.tabs.empty()) {
        j.key("tabs").begin_array();
        for (const TabStop &t : ps.tabs) {
            j.begin_object();
            j.key("pos").value(t.pos);
            if (t.align != TabAlign::Left) j.key("align").value(tab_name(t.align));
            if (!t.leader.empty()) j.key("leader").value(t.leader);
            if (t.from_right) j.key("from_right").value(true);
            j.end_object();
        }
        j.end_array();
    }
    if (ps.default_tab != d.default_tab) j.key("default_tab").value(ps.default_tab);
    if (ps.hyphenate != d.hyphenate) j.key("hyphenate").value(ps.hyphenate);
    if (ps.hyphen_limit != d.hyphen_limit) j.key("hyphen_limit").value(ps.hyphen_limit);
    if (ps.hyphen_zone != d.hyphen_zone) j.key("hyphen_zone").value(ps.hyphen_zone);
    if (ps.align_to_grid) j.key("align_to_grid").value(true);
    if (ps.optical_margins) j.key("optical_margins").value(true);
    j.end_object();
}

void write_paint(JsonOut &j, const Paint &p) {
    j.begin_object();
    j.key("swatch").value(p.swatch);
    if (p.tint != 100.f) j.key("tint").value(p.tint);
    j.end_object();
}

/* {"type": "linear" | "radial", "angle": degrees, "id": named gradient,
 *  "points": [{"swatch", "tint", "at": percent, "opacity": percent}]} */
void write_gradient(JsonOut &j, const Gradient &g) {
    j.begin_object();
    j.key("type").value(g.kind == Gradient::Kind::Radial ? "radial" : "linear");
    if (g.angle != 0.f) j.key("angle").value(g.angle);
    if (g.id) j.key("id").value(g.id);
    j.key("points").begin_array();
    for (const GradientPoint &gp : g.points) {
        j.begin_object();
        j.key("swatch").value(gp.paint.swatch);
        if (gp.paint.tint != 100.f) j.key("tint").value(gp.paint.tint);
        j.key("at").value(gp.pos);
        if (gp.opacity != 100.f) j.key("opacity").value(gp.opacity);
        j.end_object();
    }
    j.end_array();
    j.end_object();
}

void write_stroke(JsonOut &j, const Stroke &s) {
    j.begin_object();
    j.key("swatch").value(s.paint.swatch);
    if (s.paint.tint != 100.f) j.key("tint").value(s.paint.tint);
    j.key("weight").value(s.weight);
    if (s.style != LineStyle::Solid) j.key("style").value(line_style_name(s.style));
    j.end_object();
}

/* Ruler guides: [{"axis": "x" | "y", "at": points}]; "x" is a vertical line. */
void write_guides(JsonOut &j, const char *key, const std::vector<Guide> &guides) {
    if (guides.empty())
        return;
    j.key(key).begin_array();
    for (const Guide &g : guides) {
        j.begin_object();
        j.key("axis").value(g.vertical ? "x" : "y");
        j.key("at").value(g.pos);
        j.end_object();
    }
    j.end_array();
}

void write_item(JsonOut &j, const Item &it) {
    j.begin_object();
    j.key("id").value(it.id);
    j.key("layer").value(it.layer);
    if (it.group)
        j.key("group").value(it.group);
    if (!it.outer_groups.empty()) {      // the groups around it, inside out
        j.key("outer_groups").begin_array();
        for (uint32_t g : it.outer_groups)
            j.value(g);
        j.end_array();
    }
    if (it.master_item) {                // a master page's item, copied here
        j.key("master_item").value(it.master_item);
        if (it.overridden) j.key("overridden").value(true);
    }
    j.key("w").value(it.w);
    j.key("h").value(it.h);
    j.key("xf").numbers({it.xf.a, it.xf.b, it.xf.c, it.xf.d, it.xf.e, it.xf.f});
    if (const Shape *sh = it.shape()) {
        const Shape d;
        j.key("type").value("shape");
        j.key("shape").value(shape_name(sh->kind));
        if (sh->corner_radius != d.corner_radius) j.key("corner_radius").value(sh->corner_radius);
        if (sh->kind == Shape::Kind::Polygon) {
            j.key("sides").value(sh->sides);
            if (sh->star_inset != 0.f) j.key("star_inset").value(sh->star_inset);
        }
        j.key("fill");
        write_paint(j, sh->fill);
        j.key("stroke");
        write_stroke(j, sh->stroke);
        /* {"type": "linear" | "radial", "angle": degrees,
         *  "points": [{"swatch", "tint", "at": percent, "opacity": percent}]} */
        if (sh->gradient.on()) {
            j.key("gradient");
            write_gradient(j, sh->gradient);
        }
        /* A path's points: [x, y] for a corner, [x, y, in x, in y, out x,
         * out y] for a curve, at the "ref" box size */
        if (sh->kind == Shape::Kind::Path) {
            if (!sh->closed) j.key("open").value(true);
            j.key("ref").numbers({sh->ref_w, sh->ref_h});
            j.key("nodes").begin_array();
            for (const PathNode &n : sh->nodes) {
                if (n.curve)
                    j.numbers({n.p.x, n.p.y, n.in.x, n.in.y, n.out.x, n.out.y});
                else
                    j.numbers({n.p.x, n.p.y});
            }
            j.end_array();
        }
    } else if (const PlacedImage *im = it.image()) {
        j.key("type").value("image");
        j.key("asset").value(im->asset);
        /* The frame itself is the placement when the picture fills it. */
        if (im->x != 0.f || im->y != 0.f || im->w != it.w || im->h != it.h)
            j.key("image").numbers({im->x, im->y, im->w, im->h});
        if (im->opacity != 100.f)
            j.key("opacity").value(im->opacity);
        if (!im->stroke.paint.none()) {
            j.key("stroke");
            write_stroke(j, im->stroke);
        }
    } else if (const PlacedVector *pv = it.vector()) {
        j.key("type").value("vector");
        j.key("asset").value(pv->asset);
        if (pv->x != 0.f || pv->y != 0.f || pv->w != it.w || pv->h != it.h)
            j.key("vector").numbers({pv->x, pv->y, pv->w, pv->h});
        if (pv->opacity != 100.f)
            j.key("opacity").value(pv->opacity);
        if (!pv->stroke.paint.none()) {
            j.key("stroke");
            write_stroke(j, pv->stroke);
        }
    } else if (const TextFrame *tf = it.text_frame()) {
        j.key("type").value("text");
        if (tf->inset_left != 0.f || tf->inset_top != 0.f || tf->inset_right != 0.f ||
            tf->inset_bottom != 0.f)
            j.key("inset").numbers(
                {tf->inset_left, tf->inset_top, tf->inset_right, tf->inset_bottom});
        if (tf->valign != VAlign::Top)
            j.key("valign").value(valign_name(tf->valign));
    }
    j.end_object();
}

/* ---- Fonts the document uses --------------------------------------------- */

struct FontRef {
    std::string family, style;
    const Font *font = nullptr;
};

std::vector<FontRef> used_fonts(const PageDoc &doc, const FontLibrary &fonts) {
    std::vector<FontRef> out;
    std::set<std::pair<std::string, std::string>> seen;   // family, style
    for (const StoryEntry &se : doc.stories)
        for (const Paragraph &p : se.story.paragraphs)
            for (const Run &r : p.runs) {
                /* A named cut ("Light") is embedded under that name when its
                 * file loads. Otherwise the classic bold/italic cut of this
                 * family. Never a face from some other family: a missing
                 * family stays a name in the story, not a substituted file. */
                const Font *font = fonts.face_for(r.style.family, r.style.bold, r.style.italic);
                std::string name = fonts.resolved_style(r.style.family, "", r.style.bold, r.style.italic);
                if (!r.style.face.empty()) {
                    const Font *named = fonts.find(r.style.family, r.style.face,
                                                   r.style.bold, r.style.italic);
                    if (font && named && named != font) {
                        font = named;
                        name = r.style.face;
                    }
                }
                if (name.empty())
                    name = r.style.face.empty()
                        ? FontLibrary::style_name(r.style.bold, r.style.italic)
                        : r.style.face;
                if (seen.emplace(r.style.family, name).second)
                    out.push_back({r.style.family, name, font});
            }
    return out;
}

/* Where each font goes: embedded entries and every font's URI. */
struct FontPlan {
    struct Embedded { const Font *font; std::string entry; };
    std::vector<Embedded> embedded;
    std::map<const Font *, std::string> uri;
};

std::string safe_file_name(std::string name, const char *fallback = "font") {
    for (char &c : name)
        if (!std::isalnum((unsigned char) c) && c != '.' && c != '-' && c != '_')
            c = '_';
    return name.empty() ? std::string(fallback) : name;
}

/* `names` are the leaves already used in one package folder. */
std::string unique_file_name(std::string name, std::set<std::string> &names, const char *fallback) {
    name = safe_file_name(std::move(name), fallback);
    const std::string base = name;
    for (int n = 2; names.count(name); ++n) {
        const size_t dot = base.find_last_of('.');
        name = dot == std::string::npos ? base + "-" + std::to_string(n)
                                        : base.substr(0, dot) + "-" + std::to_string(n) +
                                          base.substr(dot);
    }
    names.insert(name);
    return name;
}

FontPlan plan_fonts(const std::vector<FontRef> &refs, const SaveOptions &opts) {
    FontPlan plan;
    std::set<std::string> names;
    for (const FontRef &r : refs) {
        if (!r.font || plan.uri.count(r.font))
            continue;
        if (opts.embed_assets || r.font->path().empty()) {
            const std::string name = unique_file_name(r.font->name(), names, "font");
            plan.embedded.push_back({r.font, "assets/fonts/" + name});
            plan.uri[r.font] = package_ref("assets/fonts", name);
        } else {
            plan.uri[r.font] = file_uri(r.font->path());
        }
    }
    return plan;
}

/* Pictures. A linked asset names its source file; anything else is copied
 * into the package. Bytes come from the store, then from that file. */
struct ImagePlan {
    struct Embedded {
        uint32_t id = 0;
        std::string entry;
        std::vector<uint8_t> bytes;
    };
    std::vector<Embedded> embedded;
    std::map<uint32_t, std::string> uri;
    std::string error;
    /* Assets saved without their bytes (linked to their source, or as
     * missing pictures): the save goes on, and says so */
    std::vector<std::string> warnings;
};

/* An asset with no bytes to embed (a failed web drop, a moved link): kept
 * in the publication as a link to its source, or with no file at all, so
 * it shows as missing when opened instead of stopping the save. */
void plan_missing(ImagePlan &plan, uint32_t id, const std::string &name, const std::string &source,
                  const char *kind) {
    plan.uri[id] = source;
    const std::string what = std::string(kind) + " \"" + (name.empty() ? std::to_string(id) : name) + "\"";
    plan.warnings.push_back(source.empty() ? what + " has no file and was saved as missing"
                                           : what + " couldn't be embedded and was saved as a link to " +
                                                 source);
}

bool read_whole_file(const std::string &path, std::vector<uint8_t> *out) {
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f)
        return false;
    if (std::fseek(f, 0, SEEK_END) != 0) { std::fclose(f); return false; }
    long n = std::ftell(f);
    if (n < 0) { std::fclose(f); return false; }
    std::rewind(f);
    out->resize((size_t) n);
    size_t got = n ? std::fread(out->data(), 1, (size_t) n, f) : 0;
    std::fclose(f);
    return (long) got == n;
}

std::vector<uint8_t> picture_bytes(const ImageAsset &a, const ImageStore *images) {
    if (images)
        if (ImageStore::Bytes bytes = images->source_of(a.id))
            if (!bytes->empty())
                return *bytes;
    std::string path;
    std::vector<uint8_t> bytes;
    if (!a.source.empty() && file_path_from_uri(a.source, path) && read_whole_file(path, &bytes))
        return bytes;
    return {};
}

std::string image_leaf(const ImageAsset &a) {
    std::string name = a.name.empty() ? std::string("image") : a.name;
    if (name.find('.') == std::string::npos) {
        const std::string ext = a.meta.format == "jpeg" ? "jpg"
                               : a.meta.format.empty() ? "bin" : a.meta.format;
        name += "." + ext;
    }
    return name;
}

void write_image_meta(JsonOut &j, const ImageMetadata &m) {
    j.key("meta").begin_object();
    j.key("format").value(m.format);
    j.key("width").value(m.width_px);
    j.key("height").value(m.height_px);
    if (m.stored_width_px != m.width_px || m.stored_height_px != m.height_px) {
        j.key("stored_width").value(m.stored_width_px);
        j.key("stored_height").value(m.stored_height_px);
    }
    if (m.bit_depth != 8) j.key("bit_depth").value(m.bit_depth);
    j.key("channels").value(m.channels);
    j.key("model").value(color_model_name(m.model));
    if (m.alpha) j.key("alpha").value(true);
    if (m.ppi_x != 0 || m.ppi_y != 0) {
        j.key("ppi_x").value(m.ppi_x);
        j.key("ppi_y").value(m.ppi_y);
    }
    if (m.orientation != 1) j.key("orientation").value(m.orientation);
    j.end_object();
}

std::vector<uint8_t> vector_bytes(const VectorAsset &a, const VectorStore *vectors) {
    if (vectors)
        if (VectorStore::Bytes bytes = vectors->source_of(a.id))
            if (!bytes->empty())
                return *bytes;
    std::string path;
    std::vector<uint8_t> bytes;
    if (!a.source.empty() && file_path_from_uri(a.source, path) && read_whole_file(path, &bytes))
        return bytes;
    return {};
}

std::string vector_leaf(const VectorAsset &a) {
    std::string name = a.name.empty() ? std::string("graphic.svg") : a.name;
    if (name.find('.') == std::string::npos)
        name += ".svg";
    return name;
}

/* Same package rules as pictures: a link keeps its source URI, and a paste
 * (no source file) is copied in even when the publication is otherwise linked. */
ImagePlan plan_vectors(const PageDoc &doc, const SaveOptions &opts, const VectorStore *vectors) {
    ImagePlan plan;
    std::set<std::string> names;
    /* Graphics that share their bytes (the pages of one PDF) share one
     * file in the package */
    std::map<const void *, std::string> written;
    for (const VectorAsset &a : doc.vectors) {
        const bool link = !opts.embed_assets && !a.source.empty();
        if (link) {
            plan.uri[a.id] = a.source;
            continue;
        }
        const VectorStore::Bytes shared = vectors ? vectors->source_of(a.id) : nullptr;
        if (shared && !shared->empty()) {
            auto seen = written.find(shared.get());
            if (seen != written.end()) {
                plan.uri[a.id] = seen->second;
                continue;
            }
        }
        std::vector<uint8_t> bytes = vector_bytes(a, vectors);
        if (bytes.empty()) {
            plan_missing(plan, a.id, a.name, a.source, "the graphic");
            continue;
        }
        const std::string name = unique_file_name(vector_leaf(a), names, "graphic");
        plan.uri[a.id] = package_ref("assets/vectors", name);
        if (shared && !shared->empty())
            written[shared.get()] = plan.uri[a.id];
        plan.embedded.push_back({a.id, "assets/vectors/" + name, std::move(bytes)});
    }
    return plan;
}

uint64_t parse_hash(const std::string &hex) {
    uint64_t h = 0;
    for (char c : hex) {
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else break;
        h = (h << 4) | (uint64_t) d;
    }
    return h;
}

ImagePlan plan_images(const PageDoc &doc, const SaveOptions &opts, const ImageStore *images) {
    ImagePlan plan;
    std::set<std::string> names;
    for (const ImageAsset &a : doc.images) {
        /* No source file means there is nothing to link, so the bytes go in
         * the package even when the publication is otherwise linked. */
        const bool link = !opts.embed_assets && !a.source.empty();
        if (link) {
            plan.uri[a.id] = a.source;
            continue;
        }
        std::vector<uint8_t> bytes = picture_bytes(a, images);
        if (bytes.empty()) {
            plan_missing(plan, a.id, a.name, a.source, "the picture");
            continue;
        }
        const std::string name = unique_file_name(image_leaf(a), names, "image");
        plan.uri[a.id] = package_ref("assets/images", name);
        plan.embedded.push_back({a.id, "assets/images/" + name, std::move(bytes)});
    }
    return plan;
}

const char *numbering_name(PageNumbering n) {
    switch (n) {
    case PageNumbering::RomanLower: return "roman";
    case PageNumbering::RomanUpper: return "ROMAN";
    case PageNumbering::AlphaLower: return "alpha";
    case PageNumbering::AlphaUpper: return "ALPHA";
    default: return "arabic";
    }
}

PageNumbering numbering_from(const std::string &s) {
    if (s == "roman") return PageNumbering::RomanLower;
    if (s == "ROMAN") return PageNumbering::RomanUpper;
    if (s == "alpha") return PageNumbering::AlphaLower;
    if (s == "ALPHA") return PageNumbering::AlphaUpper;
    return PageNumbering::Arabic;
}

void write_page(JsonOut &j, const Page &p) {
    j.begin_object();
    if (p.hidden) j.key("hidden").value(true);
    if (p.master) j.key("master").value(p.master);
    if (!p.master_hidden.empty()) {
        j.key("master_hidden").begin_array();
        for (ItemId id : p.master_hidden)
            j.value(id);
        j.end_array();
    }
    if (p.section_start) {
        j.key("section").begin_object();
        j.key("style").value(numbering_name(p.section.style));
        j.key("start").value(p.section.start);
        if (!p.section.prefix.empty()) j.key("prefix").value(p.section.prefix);
        if (!p.section.name.empty()) j.key("name").value(p.section.name);
        j.end_object();
    }
    write_guides(j, "guides", p.guides);
    j.key("items").begin_array();
    for (const Item &it : p.items)
        write_item(j, it);
    j.end_array();
    j.end_object();
}

std::string make_json(const PageDoc &doc, const SaveOptions &opts, const std::vector<FontRef> &refs,
                      const FontPlan &plan, const ImagePlan &images, const ImagePlan &vectors) {
    JsonOut j;
    j.begin_object();
    j.key("format").value("pagemade");
    j.key("version").value(kFormatVersion);
    j.key("embed_assets").value(opts.embed_assets);

    const PageSetup &s = doc.setup;
    j.key("setup").begin_object();
    j.key("width").value(s.width);
    j.key("height").value(s.height);
    j.key("margins").numbers({s.margin_top, s.margin_bottom, s.margin_inside, s.margin_outside});
    j.key("columns").value(s.columns);
    j.key("gutter").value(s.gutter);
    j.key("facing").value(s.facing);
    if (s.bleed > 0.f)
        j.key("bleed").value(s.bleed);
    const PageSetup ds;
    if (s.grid_start != ds.grid_start || s.grid_step != ds.grid_step)
        j.key("grid").numbers({s.grid_start, s.grid_step});
    if (s.leading_method != ds.leading_method)
        j.key("leading_method").value(s.leading_method == LeadingMethod::Baseline ? "baseline"
                                                                                 : "top_of_caps");
    j.end_object();

    /* PDF export settings: only what differs from the defaults */
    {
        const PdfSettings &o = doc.pdf, d;
        j.key("pdf").begin_object();
        j.key("preset").value(o.preset);
        if (o.all_pages != d.all_pages) j.key("all_pages").value(o.all_pages);
        if (!o.all_pages) {
            j.key("first_page").value(o.first_page);
            j.key("last_page").value(o.last_page);
        }
        if (o.include_hidden) j.key("include_hidden").value(true);
        j.key("downsample").value(o.downsample);
        j.key("downsample_above").value(o.downsample_above);
        j.key("downsample_to").value(o.downsample_to);
        j.key("compression").value(o.compression == PdfSettings::Compression::Jpeg ? "jpeg"
                                   : o.compression == PdfSettings::Compression::Lossless
                                   ? "lossless" : "automatic");
        j.key("jpeg_quality").value(o.jpeg_quality);
        j.key("color").value(o.color == PdfSettings::Color::RgbTagged ? "rgb_tagged"
                             : o.color == PdfSettings::Color::Cmyk ? "cmyk" : "rgb");
        if (o.pdfx4) j.key("pdfx4").value(true);
        if (!o.output_intent.empty()) j.key("output_intent").value(o.output_intent);
        j.key("bleed").value(o.bleed);
        if (o.crop_marks) j.key("crop_marks").value(true);
        if (o.flatten) {
            j.key("flatten").value(true);
            j.key("flatten_ppi").value(o.flatten_ppi);
        }
        if (!o.title.empty()) j.key("title").value(o.title);
        if (!o.author.empty()) j.key("author").value(o.author);
        if (!o.subject.empty()) j.key("subject").value(o.subject);
        j.key("preflight").value(o.preflight);
        j.key("min_ppi").value(o.min_ppi);
        if (o.open_after) j.key("open_after").value(true);
        j.end_object();
    }

    j.key("layers").begin_array();
    for (const Layer &l : doc.layers) {
        j.begin_object();
        j.key("id").value(l.id);
        j.key("name").value(l.name);
        if (!l.visible) j.key("visible").value(false);
        if (l.locked) j.key("locked").value(true);
        if (l.master) j.key("master").value(true);
        j.end_object();
    }
    j.end_array();
    j.key("active_layer").value(doc.active_layer);

    j.key("swatches").begin_array();
    for (const Swatch &sw : doc.swatches) {
        j.begin_object();
        j.key("id").value(sw.id);
        j.key("name").value(sw.name);
        write_color(j, "rgb", sw.rgb);
        j.key("cmyk").numbers({sw.cmyk.c, sw.cmyk.m, sw.cmyk.y, sw.cmyk.k});
        j.end_object();
    }
    j.end_array();

    if (!doc.gradients.empty()) {
        j.key("gradients").begin_array();
        for (const GradientSwatch &g : doc.gradients) {
            j.begin_object();
            j.key("id").value(g.id);
            j.key("name").value(g.name);
            j.key("gradient");
            write_gradient(j, g.gradient);
            j.end_object();
        }
        j.end_array();
    }

    j.key("styles").begin_array();
    for (const StyleDef &st : doc.styles) {
        j.begin_object();
        j.key("name").value(st.name);
        if (!st.next.empty())
            j.key("next").value(st.next);
        j.key("para");
        write_para_style(j, st.para);
        j.key("type");
        write_char_style(j, st.type);
        j.end_object();
    }
    j.end_array();

    /* Character styles list the fields they set by name. */
    j.key("char_styles").begin_array();
    for (const CharStyleDef &st : doc.char_styles) {
        j.begin_object();
        j.key("name").value(st.name);
        j.key("fields").begin_array();
        for (int b = 0; b < 32; ++b)
            if ((st.fields >> b) & 1u)
                if (*char_field_name(b))
                    j.value(char_field_name(b));
        j.end_array();
        j.key("type");
        write_char_style(j, st.type);
        j.end_object();
    }
    j.end_array();

    j.key("assets").begin_array();
    for (const FontRef &r : refs) {
        if (!r.font)
            continue;
        j.begin_object();
        j.key("kind").value("font");
        j.key("family").value(r.family);
        j.key("style").value(r.style);
        j.key("postscript").value(r.font->postscript_name());
        j.key("uri").value(plan.uri.at(r.font));
        if (!r.font->path().empty())
            j.key("source").value(file_uri(r.font->path()));
        j.end_object();
    }
    for (const ImageAsset &a : doc.images) {
        auto uri = images.uri.find(a.id);
        if (uri == images.uri.end())
            continue;
        j.begin_object();
        j.key("kind").value("image");
        j.key("id").value(a.id);
        j.key("name").value(a.name);
        j.key("uri").value(uri->second);
        if (!a.source.empty())
            j.key("source").value(a.source);
        if (a.source_size) j.key("source_size").value((double) a.source_size);
        if (a.source_mtime) j.key("source_mtime").value((double) a.source_mtime);
        if (a.hash) {
            char hex[17];
            std::snprintf(hex, sizeof hex, "%016llx", (unsigned long long) a.hash);
            j.key("hash").value(hex);
        }
        write_image_meta(j, a.meta);
        j.end_object();
    }
    for (const VectorAsset &a : doc.vectors) {
        auto uri = vectors.uri.find(a.id);
        if (uri == vectors.uri.end())
            continue;
        j.begin_object();
        j.key("kind").value("vector");
        j.key("id").value(a.id);
        j.key("name").value(a.name);
        j.key("uri").value(uri->second);
        if (!a.source.empty())
            j.key("source").value(a.source);
        j.key("width").value(a.width);
        j.key("height").value(a.height);
        if (a.page > 0)
            j.key("page").value(a.page);
        if (!a.skipped.empty()) {
            j.key("skipped").begin_array();
            for (const std::string &s : a.skipped)
                j.value(s);
            j.end_array();
        }
        if (a.source_size) j.key("source_size").value((double) a.source_size);
        if (a.source_mtime) j.key("source_mtime").value((double) a.source_mtime);
        if (a.hash) {
            char hex[17];
            std::snprintf(hex, sizeof hex, "%016llx", (unsigned long long) a.hash);
            j.key("hash").value(hex);
        }
        j.end_object();
    }
    j.end_array();

    j.key("stories").begin_array();
    for (const StoryEntry &se : doc.stories) {
        j.begin_object();
        j.key("id").value(se.id);
        j.key("thread").ids(se.thread);
        j.key("paragraphs").begin_array();
        for (const Paragraph &p : se.story.paragraphs) {
            j.begin_object();
            j.key("style");
            write_para_style(j, p.style);
            j.key("runs").begin_array();
            for (const Run &r : p.runs) {
                j.begin_object();
                j.key("style");
                write_char_style(j, r.style);
                j.key("text").value(r.text);
                j.end_object();
            }
            j.end_array();
            j.end_object();
        }
        j.end_array();
        j.end_object();
    }
    j.end_array();

    j.key("pages").begin_array();
    for (const Page &p : doc.pages)
        write_page(j, p);
    j.end_array();
    if (!doc.masters.empty()) {
        j.key("masters").begin_array();
        for (const MasterPage &m : doc.masters) {
            j.begin_object();
            j.key("id").value(m.id);
            j.key("prefix").value(m.prefix);
            j.key("name").value(m.name);
            if (m.based_on) j.key("based_on").value(m.based_on);
            if (m.own_margins) {
                j.key("margins").numbers(
                    {m.margin_top, m.margin_bottom, m.margin_inside, m.margin_outside});
                j.key("columns").value(m.columns);
                j.key("gutter").value(m.gutter);
            }
            j.key("pages").begin_array();
            for (const Page &p : m.pages)
                write_page(j, p);
            j.end_array();
            j.end_object();
        }
        j.end_array();
        if (doc.default_master) j.key("default_master").value(doc.default_master);
        j.key("next_master").value(doc.next_master);
    }
    write_guides(j, "guides", doc.guides);

    j.key("next_id").value(doc.next_id);
    j.key("next_asset").value(doc.next_asset);
    j.end_object();
    j.text += '\n';
    return j.text;
}

/* ---- JSON -> model -------------------------------------------------------- */

CharStyle read_char_style(const DictValue *o) {
    CharStyle cs;
    get(o, "family", cs.family);
    get(o, "face", cs.face);
    get(o, "bold", cs.bold);
    get(o, "italic", cs.italic);
    std::string caps;
    get(o, "caps", caps);
    if (caps == "small") cs.caps = Caps::Small;
    else if (caps == "all") cs.caps = Caps::All;
    get(o, "underline", cs.underline);
    get(o, "strike", cs.strike);
    get(o, "size", cs.size);
    get(o, "leading", cs.leading);
    get(o, "tracking", cs.tracking);
    get(o, "hscale", cs.hscale);
    get(o, "baseline_shift", cs.baseline_shift);
    get(o, "kerning", cs.kerning);
    get(o, "ligatures", cs.ligatures);
    get(o, "no_break", cs.no_break);
    get(o, "color", cs.color);
    get(o, "swatch", cs.swatch);
    get(o, "tint", cs.tint);
    cs.tint = std::clamp(cs.tint, 0.f, 100.f);
    get(o, "char_style", cs.char_style);
    if (!(cs.size > 0)) cs.size = CharStyle().size;
    return cs;
}

ParaStyle read_para_style(const DictValue *o) {
    ParaStyle ps;
    std::string align;
    get(o, "name", ps.name);
    get(o, "align", align);
    if (!align.empty()) ps.align = align_from(align);
    get(o, "left_indent", ps.left_indent);
    get(o, "right_indent", ps.right_indent);
    get(o, "first_indent", ps.first_indent);
    get(o, "last_indent", ps.last_indent);
    get(o, "space_before", ps.space_before);
    get(o, "space_after", ps.space_after);
    get(o, "autoleading", ps.autoleading);
    get(o, "line_spacing", ps.line_spacing);
    ps.line_spacing = std::clamp(ps.line_spacing, kMinLineSpacing, kMaxLineSpacing);
    get(o, "extra_spacing", ps.extra_spacing);
    {
        std::string method;              // absent: proportional (files before it)
        get(o, "leading_method", method);
        ps.leading_method = method == "baseline"      ? LeadingMethod::Baseline
                          : method == "top_of_caps"   ? LeadingMethod::TopOfCaps
                                                      : LeadingMethod::Proportional;
    }
    get(o, "drop_lines", ps.drop_lines);
    get(o, "drop_chars", ps.drop_chars);
    get(o, "drop_scale", ps.drop_scale);
    ps.drop_lines = std::clamp(ps.drop_lines, 0, kMaxDropLines);
    ps.drop_chars = std::clamp(ps.drop_chars, 1, kMaxDropChars);
    ps.drop_scale = std::clamp(ps.drop_scale, kMinDropScale, kMaxDropScale);
    get(o, "keep_together", ps.keep_together);
    get(o, "keep_with_next", ps.keep_with_next);
    get(o, "start_new_frame", ps.start_new_frame);
    get(o, "orphans", ps.orphans);
    get(o, "widows", ps.widows);
    ps.orphans = std::clamp(ps.orphans, 0, kMaxKeepLines);
    ps.widows = std::clamp(ps.widows, 0, kMaxKeepLines);
    std::string list, format;
    get(o, "list", list);
    ps.list = list == "bullet" ? ListKind::Bullet : list == "number" ? ListKind::Number
                                                                     : ListKind::None;
    get(o, "bullet", ps.bullet);
    get(o, "number_format", format);
    ps.number_format = format == "a" ? NumberFormat::LowerAlpha
                     : format == "A" ? NumberFormat::UpperAlpha
                     : format == "i" ? NumberFormat::LowerRoman
                     : format == "I" ? NumberFormat::UpperRoman : NumberFormat::Arabic;
    get(o, "number_suffix", ps.number_suffix);
    get(o, "list_start", ps.list_start);
    ps.list_start = std::max(0, ps.list_start);
    float w[3] = {ps.word_min, ps.word_desired, ps.word_max};
    if (floats(o, "word_spacing", w, 3) == 3) {
        ps.word_min = w[0]; ps.word_desired = w[1]; ps.word_max = w[2];
    }
    float l[3] = {ps.letter_min, ps.letter_desired, ps.letter_max};
    if (floats(o, "letter_spacing", l, 3) == 3) {
        ps.letter_min = l[0]; ps.letter_desired = l[1]; ps.letter_max = l[2];
    }
    const DictValue *tabs = field(o, "tabs");
    for (size_t i = 0; i < count(tabs); ++i) {
        TabStop t;
        std::string a;
        get(at(tabs, i), "pos", t.pos);
        get(at(tabs, i), "align", a);
        get(at(tabs, i), "leader", t.leader);
        get(at(tabs, i), "from_right", t.from_right);
        t.align = tab_from(a);
        ps.tabs.push_back(t);
    }
    std::sort(ps.tabs.begin(), ps.tabs.end(),
              [](const TabStop &a, const TabStop &b) { return a.pos < b.pos; });
    get(o, "default_tab", ps.default_tab);
    get(o, "hyphenate", ps.hyphenate);
    get(o, "hyphen_limit", ps.hyphen_limit);
    get(o, "hyphen_zone", ps.hyphen_zone);
    get(o, "align_to_grid", ps.align_to_grid);
    get(o, "optical_margins", ps.optical_margins);
    return ps;
}

Paint read_paint(const DictValue *o, Paint p) {
    get(o, "swatch", p.swatch);
    get(o, "tint", p.tint);
    p.tint = std::isfinite(p.tint) ? std::clamp(p.tint, 0.f, 100.f) : 100.f;
    return p;
}

Gradient read_gradient(const DictValue *g) {
    Gradient out;
    std::string type;
    get(g, "type", type);
    out.kind = type == "radial" ? Gradient::Kind::Radial : Gradient::Kind::Linear;
    get(g, "angle", out.angle);
    get(g, "id", out.id);
    const DictValue *pts = field(g, "points");
    for (size_t i = 0; i < count(pts) && out.points.size() < kMaxGradientPoints; ++i) {
        GradientPoint gp;
        gp.paint = read_paint(at(pts, i), gp.paint);
        get(at(pts, i), "at", gp.pos);
        get(at(pts, i), "opacity", gp.opacity);
        out.points.push_back(gp);
    }
    if (!out.on())
        out = Gradient();
    return out;
}

Stroke read_stroke(const DictValue *o, Stroke s) {
    if (!o)
        return s;
    s.paint = read_paint(o, s.paint);
    get(o, "weight", s.weight);
    std::string style;
    get(o, "style", style);
    s.style = line_style_from(style);
    return s;
}

/* False for item types this version doesn't know (they're skipped). */
std::vector<Guide> read_guides(const DictValue *a) {
    std::vector<Guide> out;
    for (size_t i = 0; i < count(a); ++i) {
        std::string axis;
        double at_ = 0;
        get(at(a, i), "axis", axis);
        if ((axis != "x" && axis != "y") || !number(field(at(a, i), "at"), at_) ||
            !std::isfinite(at_))
            continue;                    // unknown or broken: dropped
        out.push_back({axis == "x", (float) at_});
    }
    return out;
}

bool read_item(const DictValue *o, Item &it) {
    get(o, "id", it.id);
    get(o, "layer", it.layer);
    get(o, "group", it.group);
    get(o, "master_item", it.master_item);
    get(o, "overridden", it.overridden);
    if (const DictValue *og = field(o, "outer_groups")) {
        for (size_t k = 0; k < count(og); ++k) {
            double g = 0;
            if (number(at(og, k), g) && g > 0)
                it.outer_groups.push_back((uint32_t) g);
        }
    } else {
        uint32_t parent = 0;             // the first nested-group files: one level
        get(o, "group_parent", parent);
        if (parent)
            it.outer_groups.push_back(parent);
    }
    get(o, "w", it.w);
    get(o, "h", it.h);
    float xf[6] = {1, 0, 0, 1, 0, 0};
    floats(o, "xf", xf, 6);
    if (!std::all_of(xf, xf + 6, [](float v) { return std::isfinite(v); })) {
        const float identity[6] = {1, 0, 0, 1, 0, 0};
        std::copy(identity, identity + 6, xf);
    }
    it.xf = {xf[0], xf[1], xf[2], xf[3], xf[4], xf[5]};
    std::string type;
    get(o, "type", type);
    if (type == "text") {
        TextFrame tf;
        float in[4] = {0, 0, 0, 0};
        if (floats(o, "inset", in, 4) == 4) {
            tf.inset_left = std::max(0.f, in[0]);
            tf.inset_top = std::max(0.f, in[1]);
            tf.inset_right = std::max(0.f, in[2]);
            tf.inset_bottom = std::max(0.f, in[3]);
        }
        std::string va;
        get(o, "valign", va);
        tf.valign = valign_from(va);
        it.content = tf;
        return true;
    }
    if (type == "image") {
        PlacedImage im;
        get(o, "asset", im.asset);
        float box[4] = {0, 0, it.w, it.h};
        if (floats(o, "image", box, 4) == 4) {
            im.x = box[0];
            im.y = box[1];
            im.w = box[2];
            im.h = box[3];
        } else {
            im.x = 0;
            im.y = 0;
            im.w = it.w;
            im.h = it.h;
        }
        get(o, "opacity", im.opacity);
        im.opacity = std::clamp(im.opacity, 0.f, 100.f);
        im.stroke = read_stroke(field(o, "stroke"), im.stroke);
        it.content = im;
        return true;
    }
    if (type == "vector") {
        PlacedVector pv;
        get(o, "asset", pv.asset);
        float box[4] = {0, 0, it.w, it.h};
        if (floats(o, "vector", box, 4) == 4) {
            pv.x = box[0];
            pv.y = box[1];
            pv.w = box[2];
            pv.h = box[3];
        } else {
            pv.w = it.w;
            pv.h = it.h;
        }
        get(o, "opacity", pv.opacity);
        pv.opacity = std::clamp(pv.opacity, 0.f, 100.f);
        pv.stroke = read_stroke(field(o, "stroke"), pv.stroke);
        it.content = pv;
        return true;
    }
    if (type != "shape")
        return false;
    Shape sh;
    std::string kind;
    get(o, "shape", kind);
    sh.kind = shape_from(kind);
    get(o, "corner_radius", sh.corner_radius);
    get(o, "sides", sh.sides);
    sh.sides = std::max(3, sh.sides);
    get(o, "star_inset", sh.star_inset);
    sh.fill = read_paint(field(o, "fill"), Paint{});
    sh.stroke = read_stroke(field(o, "stroke"), sh.stroke);
    if (const DictValue *g = field(o, "gradient"))
        sh.gradient = read_gradient(g);
    if (sh.kind == Shape::Kind::Path) {
        bool open = false;
        get(o, "open", open);
        sh.closed = !open;
        float ref[2] = {0, 0};
        floats(o, "ref", ref, 2);
        sh.ref_w = std::isfinite(ref[0]) ? ref[0] : 0.f;
        sh.ref_h = std::isfinite(ref[1]) ? ref[1] : 0.f;
        const DictValue *nodes = field(o, "nodes");
        for (size_t i = 0; i < count(nodes); ++i) {
            const DictValue *a = at(nodes, i);
            float v[6] = {0, 0, 0, 0, 0, 0};
            size_t m = std::min<size_t>(6, count(a));
            for (size_t k = 0; k < m; ++k) {
                double d;
                if (number(at(a, k), d) && std::isfinite(d))
                    v[k] = (float) d;
            }
            if (m < 2)
                continue;
            PathNode n;
            n.p = {v[0], v[1]};
            n.curve = m >= 6;
            n.in = n.curve ? Point{v[2], v[3]} : n.p;
            n.out = n.curve ? Point{v[4], v[5]} : n.p;
            sh.nodes.push_back(n);
        }
        if (sh.nodes.size() < 2)
            return false;                // nothing to draw
    }
    it.content = sh;
    return true;
}

/* Keep the model's promises whatever the file says: unique ids, every
 * text frame in exactly one thread, threads naming only text frames,
 * at least one page, the built-in swatches. */
void repair_pages(PageDoc &d, std::vector<std::string> &warnings);

/* Master pages are pages too: repaired with the publication's (ids unique
 * across both, threads and groups checked alike), then put back. */
void repair(PageDoc &d, std::vector<std::string> &warnings) {
    if (d.pages.empty())
        d.pages.resize(1);
    d.editing_master = 0;
    /* Master ids: unique and nonzero; based_on and page masters must exist */
    std::set<MasterId> mids;
    d.masters.erase(std::remove_if(d.masters.begin(), d.masters.end(),
                                   [&](const MasterPage &m) {
                                       return m.id == 0 || !mids.insert(m.id).second;
                                   }),
                    d.masters.end());
    for (MasterPage &m : d.masters) {
        d.next_master = std::max(d.next_master, m.id + 1);
        if (!mids.count(m.based_on) || m.based_on == m.id)
            m.based_on = 0;
        m.columns = std::clamp(m.columns, 1, 20);
    }
    if (!mids.count(d.default_master))
        d.default_master = 0;
    for (Page &p : d.pages)
        if (!mids.count(p.master))
            p.master = 0;
    const size_t own = d.pages.size();
    std::vector<size_t> counts;
    for (MasterPage &m : d.masters) {
        counts.push_back(m.pages.size());
        for (Page &p : m.pages)
            d.pages.push_back(std::move(p));
        m.pages.clear();
    }
    repair_pages(d, warnings);
    size_t at = own;
    for (size_t i = 0; i < d.masters.size(); ++i) {
        for (size_t k = 0; k < counts[i]; ++k)
            d.masters[i].pages.push_back(std::move(d.pages[at + k]));
        at += counts[i];
    }
    d.pages.resize(own);
    /* A master page item that is itself a stale copy is fine: the sync
     * makes copies again. Master items need the Master layer */
    if (!d.masters.empty() && !d.master_layer())
        d.ensure_master_layer();
    d.sync_masters();
    d.sync_gradients();                  // the table is the truth for named ones
}

void repair_pages(PageDoc &d, std::vector<std::string> &warnings) {
    for (const Swatch &s : default_swatches())
        if (s.id <= kRegistration && !d.find_swatch(s.id))
            d.swatches.push_back(s);

    uint32_t max_id = 0;
    std::set<ItemId> ids;
    size_t dropped = 0;
    for (Page &p : d.pages) {
        auto bad = [&](const Item &it) { return it.id == 0 || !ids.insert(it.id).second; };
        auto end = std::remove_if(p.items.begin(), p.items.end(), bad);
        dropped += (size_t) (p.items.end() - end);
        p.items.erase(end, p.items.end());
    }
    if (dropped)
        warnings.push_back(std::to_string(dropped) + " items with missing or repeated ids were dropped");
    for (ItemId id : ids)
        max_id = std::max(max_id, id);
    d.tidy_layers();
    d.tidy_groups();
    for (const Page &p : d.pages)
        for (const Item &it : p.items)
            for (uint32_t g : it.outer_groups)
                max_id = std::max(max_id, std::max(it.group, g));
    for (const Page &p : d.pages)
        for (const Item &it : p.items)
            max_id = std::max(max_id, it.group);

    std::set<ItemId> threaded;
    std::set<StoryId> story_ids;
    for (StoryEntry &se : d.stories) {
        std::vector<ItemId> keep;
        for (ItemId id : se.thread) {
            const Item *it = d.find_item(id);
            if (it && it->is_text() && threaded.insert(id).second)
                keep.push_back(id);
        }
        se.thread = keep;
        if (se.story.paragraphs.empty())
            se.story.paragraphs.emplace_back();
        if (se.id == 0 || !story_ids.insert(se.id).second)
            se.id = 0;                   // renumbered below
        max_id = std::max(max_id, se.id);
    }
    const size_t before = d.stories.size();
    d.stories.erase(std::remove_if(d.stories.begin(), d.stories.end(),
                                   [](const StoryEntry &s) { return s.thread.empty(); }),
                    d.stories.end());
    if (d.stories.size() != before)
        warnings.push_back(std::to_string(before - d.stories.size()) +
                           " stories with no text blocks were dropped");
    for (StoryEntry &se : d.stories)
        if (se.id == 0)
            se.id = ++max_id;

    /* A text block no story threads gets an empty story of its own. */
    for (Page &p : d.pages)
        for (const Item &it : p.items)
            if (it.is_text() && !threaded.count(it.id)) {
                StoryEntry se;
                se.id = ++max_id;
                se.story.paragraphs.emplace_back();
                se.thread.push_back(it.id);
                d.stories.push_back(std::move(se));
            }
    d.next_id = std::max(d.next_id, max_id + 1);

    /* Picture ids: drop 0 and duplicates (keep the first). A frame that
     * names a picture the publication doesn't have stays, and draws as a
     * stand-in, so the layout isn't thrown away with the file. */
    std::set<uint32_t> asset_ids;
    uint32_t max_asset = 0;
    size_t dropped_assets = 0;
    auto bad_asset = [&](const ImageAsset &a) {
        if (a.id == 0 || !asset_ids.insert(a.id).second)
            return true;
        max_asset = std::max(max_asset, a.id);
        return false;
    };
    auto asset_end = std::remove_if(d.images.begin(), d.images.end(), bad_asset);
    dropped_assets = (size_t) (d.images.end() - asset_end);
    d.images.erase(asset_end, d.images.end());
    if (dropped_assets)
        warnings.push_back(std::to_string(dropped_assets) +
                           " pictures with missing or repeated ids were dropped");
    size_t missing = 0;
    for (const Page &p : d.pages)
        for (const Item &it : p.items)
            if (const PlacedImage *im = it.image())
                if (im->asset && !d.find_image(im->asset))   // 0: an empty frame
                    ++missing;
    if (missing)
        warnings.push_back(std::to_string(missing) +
                           " pictures point at a picture the publication doesn't have");
    d.next_asset = std::max(d.next_asset, max_asset + 1);

    /* Graphic ids are their own sequence. A repeated id keeps the first
     * record. next_asset is the picture counter and stays as it is. */
    std::set<uint32_t> vector_ids;
    size_t dropped_vectors = 0;
    auto bad_vector = [&](const VectorAsset &a) {
        return a.id == 0 || !vector_ids.insert(a.id).second;
    };
    auto vector_end = std::remove_if(d.vectors.begin(), d.vectors.end(), bad_vector);
    dropped_vectors = (size_t) (d.vectors.end() - vector_end);
    d.vectors.erase(vector_end, d.vectors.end());
    if (dropped_vectors)
        warnings.push_back(std::to_string(dropped_vectors) +
                           " graphics with missing or repeated ids were dropped");
    size_t missing_vectors = 0;
    for (const Page &p : d.pages)
        for (const Item &it : p.items)
            if (const PlacedVector *pv = it.vector())
                if (!d.find_vector(pv->asset))
                    ++missing_vectors;
    if (missing_vectors)
        warnings.push_back(std::to_string(missing_vectors) +
                           " graphics point at a graphic the publication doesn't have");
}

/* Refuse absurd entries (a zip bomb claims gigabytes of plain data). */
constexpr size_t kMaxEntry = 512u * 1024u * 1024u;

/* What a whole package may inflate to. Pictures and fonts are already
 * compressed, so a real package inflates to about its own size; a bomb
 * claims far more than it occupies. Budget: 1 GB plus twice the bytes the
 * entries take in the file. */
struct ExtractBudget {
    uint64_t left = 0;
    explicit ExtractBudget(mz_zip_archive &zip) {
        uint64_t stored = 0;
        const mz_uint n = mz_zip_reader_get_num_files(&zip);
        for (mz_uint i = 0; i < n; ++i) {
            mz_zip_archive_file_stat st;
            if (mz_zip_reader_file_stat(&zip, i, &st))
                stored += st.m_comp_size;
        }
        left = (1ull << 30) + 2 * stored;
    }
};

/* One entry, inflated straight into the returned vector (no heap copy).
 * T is char or uint8_t. */
template <typename T = char>
std::vector<T> extract(mz_zip_archive &zip, const std::string &entry, bool *found,
                       ExtractBudget *budget = nullptr, size_t max_size = kMaxEntry) {
    if (found)
        *found = false;
    mz_zip_archive_file_stat st;
    const int index = mz_zip_reader_locate_file(&zip, entry.c_str(), nullptr, 0);
    if (index < 0 || !mz_zip_reader_file_stat(&zip, (mz_uint) index, &st) ||
        st.m_uncomp_size > max_size)
        return {};
    if (budget) {
        if (st.m_uncomp_size > budget->left)
            return {};
        budget->left -= st.m_uncomp_size;
    }
    std::vector<T> out((size_t) st.m_uncomp_size);
    if (!mz_zip_reader_extract_to_mem(&zip, (mz_uint) index, out.data(), out.size(), 0))
        return {};
    if (found)
        *found = true;
    return out;
}

} // namespace

/* ---- Public API ------------------------------------------------------------ */

/* The publication as it is saved: with a master being edited put back. */
const PageDoc &publication_of(const PageDoc &doc, PageDoc &scratch) {
    if (!doc.editing_master && !doc.linked_editing())
        return doc;
    scratch = doc;
    scratch.end_master_edit();
    scratch.end_linked_edit();           // Edit Master Here's edits, in the master
    return scratch;
}

std::string document_json(const PageDoc &edited, const FontLibrary &fonts, const SaveOptions &opts,
                          const ImageStore *images, const VectorStore *vectors) {
    PageDoc scratch;
    const PageDoc &doc = publication_of(edited, scratch);
    const std::vector<FontRef> refs = used_fonts(doc, fonts);
    return make_json(doc, opts, refs, plan_fonts(refs, opts), plan_images(doc, opts, images),
                     plan_vectors(doc, opts, vectors));
}

bool save_document(const PageDoc &edited, const FontLibrary &fonts, const std::string &path,
                   const SaveOptions &opts, std::string *error, const ImageStore *images,
                   const VectorStore *vectors, std::vector<std::string> *warnings) {
    PageDoc scratch;
    const PageDoc &doc = publication_of(edited, scratch);
    const std::vector<FontRef> refs = used_fonts(doc, fonts);
    const FontPlan plan = plan_fonts(refs, opts);
    const ImagePlan pictures = plan_images(doc, opts, images);
    if (!pictures.error.empty()) {
        if (error)
            *error = pictures.error;
        return false;
    }
    const ImagePlan graphics = plan_vectors(doc, opts, vectors);
    if (!graphics.error.empty()) {
        if (error)
            *error = graphics.error;
        return false;
    }
    if (warnings) {
        warnings->insert(warnings->end(), pictures.warnings.begin(), pictures.warnings.end());
        warnings->insert(warnings->end(), graphics.warnings.begin(), graphics.warnings.end());
    }
    const std::string json = make_json(doc, opts, refs, plan, pictures, graphics);
    const std::string tmp = path + ".saving";

    mz_zip_archive zip;
    std::memset(&zip, 0, sizeof zip);
    auto fail = [&](const std::string &why) {
        if (error)
            *error = why;
        std::remove(tmp.c_str());
        return false;
    };
    if (!mz_zip_writer_init_file(&zip, tmp.c_str(), 0))
        return fail("couldn't create " + tmp + ": " +
                    mz_zip_get_error_string(mz_zip_get_last_error(&zip)));
    bool ok = mz_zip_writer_add_mem(&zip, "mimetype", kPublicationMimeType,
                                    std::strlen(kPublicationMimeType), MZ_NO_COMPRESSION);
    ok = ok && mz_zip_writer_add_mem(&zip, "document.json", json.data(), json.size(),
                                     MZ_DEFAULT_COMPRESSION);
    for (const auto &e : plan.embedded) {
        size_t n = 0;
        const char *data = e.font->data(&n);
        ok = ok && mz_zip_writer_add_mem(&zip, e.entry.c_str(), data, n, MZ_DEFAULT_COMPRESSION);
    }
    for (const auto &e : pictures.embedded)
        ok = ok && mz_zip_writer_add_mem(&zip, e.entry.c_str(), e.bytes.data(), e.bytes.size(),
                                         MZ_DEFAULT_COMPRESSION);
    for (const auto &e : graphics.embedded)
        ok = ok && mz_zip_writer_add_mem(&zip, e.entry.c_str(), e.bytes.data(), e.bytes.size(),
                                         MZ_DEFAULT_COMPRESSION);
    ok = ok && mz_zip_writer_finalize_archive(&zip);
    const std::string zip_error = mz_zip_get_error_string(mz_zip_get_last_error(&zip));
    mz_zip_writer_end(&zip);
    if (!ok)
        return fail("couldn't write the publication: " + zip_error);
    /* Never delete the old file first, and on failure keep the temporary:
     * it may be the only copy of the new data. */
    std::string why;
    if (!flush_and_replace(tmp, path, &why)) {
        if (error)
            *error = "couldn't replace " + path + ": " + why + ". The new version is in " + tmp;
        return false;
    }
    return true;
}

OpenResult open_document(const std::string &path, const FontLibrary &installed,
                         bool load_linked, const std::function<void(size_t done, size_t total)> &progress) {
    OpenResult r;
    mz_zip_archive zip;
    std::memset(&zip, 0, sizeof zip);
    if (!mz_zip_reader_init_file(&zip, path.c_str(), 0)) {
        r.error = "not a pagemade publication (it isn't a zip package)";
        return r;
    }
    struct Closer {
        mz_zip_archive &z;
        ~Closer() { mz_zip_reader_end(&z); }
    } closer{zip};

    ExtractBudget budget(zip);
    bool found = false;
    /* A real mimetype is a few dozen bytes; don't inflate a big one at all. */
    bool mime_present = mz_zip_reader_locate_file(&zip, "mimetype", nullptr, 0) >= 0;
    std::vector<char> mime = extract(zip, "mimetype", &found, &budget, 4096);
    const std::string mime_s(mime.begin(), mime.end());
    if (mime_present && mime_s != kPublicationMimeType) {
        /* Shown in an alert: a short, printable excerpt only. */
        std::string shown;
        for (char c : mime_s) {
            if (shown.size() >= 80) {
                shown += "...";
                break;
            }
            shown += (c >= 0x20 && c < 0x7f) ? c : '?';
        }
        r.error = "not a pagemade publication (" +
                  (found ? shown : std::string("unreadable mimetype")) + ")";
        return r;
    }
    std::vector<char> json = extract(zip, "document.json", &found, &budget);
    if (!found || json.empty()) {
        r.error = "the package has no document.json";
        return r;
    }
    /* A damaged document.json is read up to the damage, so the user gets
     * back the setup, styles, stories and pages written before it. */
    char err[256] = {0};
    int damaged = 0;
    DictValue *root = dict_deserialize_json_salvage(json.data(), json.size(), err, sizeof err,
                                                    &damaged);
    if (!root || root->type != DICT_OBJECT) {
        dict_destroy(root);
        r.error = std::string("document.json is damaged") + (*err ? " at " : "") + err +
                  ", and nothing in it could be read.";
        return r;
    }
    struct Freer {
        DictValue *v;
        ~Freer() { dict_destroy(v); }
    } freer{root};
    if (damaged)
        r.damage = std::string("document.json is damaged at ") + err +
                   ". Everything before that point was opened; pages, items, stories or "
                   "pictures saved after it may be missing. Check the publication, then "
                   "use Save As to write a repaired copy.";

    std::string format;
    int version = 0;
    get(root, "format", format);
    get(root, "version", version);
    if (format != "pagemade") {
        r.error = damaged ? "document.json is damaged at " + std::string(err) +
                                ", before anything pagemade could use."
                          : "document.json isn't a pagemade document";
        return r;
    }
    if (version > kFormatVersion)
        r.warnings.push_back("made by a newer pagemade (format " + std::to_string(version) +
                             "); anything this version doesn't know is left out");
    get(root, "embed_assets", r.embed_assets);

    PageDoc &d = r.doc;
    const DictValue *setup = field(root, "setup");
    get(setup, "width", d.setup.width);
    get(setup, "height", d.setup.height);
    float m[4] = {d.setup.margin_top, d.setup.margin_bottom, d.setup.margin_inside,
                  d.setup.margin_outside};
    floats(setup, "margins", m, 4);
    d.setup.margin_top = m[0];
    d.setup.margin_bottom = m[1];
    d.setup.margin_inside = m[2];
    d.setup.margin_outside = m[3];
    get(setup, "columns", d.setup.columns);
    d.setup.columns = std::max(1, d.setup.columns);
    get(setup, "gutter", d.setup.gutter);
    get(setup, "facing", d.setup.facing);
    get(setup, "bleed", d.setup.bleed);
    d.setup.bleed = std::clamp(d.setup.bleed, 0.f, 72.f);
    {
        std::string method;              // for new text; absent: proportional
        get(setup, "leading_method", method);
        d.setup.leading_method = method == "baseline"    ? LeadingMethod::Baseline
                               : method == "top_of_caps" ? LeadingMethod::TopOfCaps
                                                         : LeadingMethod::Proportional;
    }
    float g[2] = {d.setup.grid_start, d.setup.grid_step};
    if (floats(setup, "grid", g, 2) == 2) {
        d.setup.grid_start = std::max(0.f, g[0]);
        d.setup.grid_step = std::clamp(g[1], 0.f, 288.f);
    }

    if (const DictValue *o = field(root, "pdf")) {
        PdfSettings &ps = d.pdf;
        std::string word;
        get(o, "preset", ps.preset);
        get(o, "all_pages", ps.all_pages);
        get(o, "first_page", ps.first_page);
        get(o, "last_page", ps.last_page);
        get(o, "include_hidden", ps.include_hidden);
        get(o, "downsample", ps.downsample);
        get(o, "downsample_above", ps.downsample_above);
        get(o, "downsample_to", ps.downsample_to);
        word.clear();
        get(o, "compression", word);
        ps.compression = word == "jpeg" ? PdfSettings::Compression::Jpeg
                       : word == "lossless" ? PdfSettings::Compression::Lossless
                       : PdfSettings::Compression::Automatic;
        get(o, "jpeg_quality", ps.jpeg_quality);
        ps.jpeg_quality = std::clamp(ps.jpeg_quality, 10, 100);
        word.clear();
        get(o, "color", word);
        ps.color = word == "rgb_tagged" ? PdfSettings::Color::RgbTagged
                 : word == "cmyk" ? PdfSettings::Color::Cmyk : PdfSettings::Color::Rgb;
        get(o, "pdfx4", ps.pdfx4);
        get(o, "output_intent", ps.output_intent);
        get(o, "bleed", ps.bleed);
        get(o, "crop_marks", ps.crop_marks);
        get(o, "flatten", ps.flatten);
        get(o, "flatten_ppi", ps.flatten_ppi);
        ps.flatten_ppi = std::clamp(ps.flatten_ppi, 72.f, 1200.f);
        get(o, "title", ps.title);
        get(o, "author", ps.author);
        get(o, "subject", ps.subject);
        get(o, "preflight", ps.preflight);
        get(o, "min_ppi", ps.min_ppi);
        get(o, "open_after", ps.open_after);
    }

    /* A file from before layers has everything on one Default layer */
    if (const DictValue *ls = field(root, "layers")) {
        d.layers.clear();
        for (size_t i = 0; i < count(ls); ++i) {
            Layer l;
            get(at(ls, i), "id", l.id);
            get(at(ls, i), "name", l.name);
            get(at(ls, i), "visible", l.visible);
            get(at(ls, i), "locked", l.locked);
            get(at(ls, i), "master", l.master);
            d.layers.push_back(l);
        }
    }
    get(root, "active_layer", d.active_layer);

    if (const DictValue *sw = field(root, "swatches")) {
        d.swatches.clear();
        for (size_t i = 0; i < count(sw); ++i) {
            Swatch s;
            get(at(sw, i), "id", s.id);
            get(at(sw, i), "name", s.name);
            get(at(sw, i), "rgb", s.rgb);
            /* CMYK is the truth; older files carry rgb only. */
            float cmyk[4] = {0, 0, 0, 0};
            if (floats(at(sw, i), "cmyk", cmyk, 4) >= 4)
                s.cmyk = {cmyk[0], cmyk[1], cmyk[2], cmyk[3]};
            else
                s.cmyk = rgb_to_cmyk(s.rgb);
            if (s.id != kNoPaint && !d.find_swatch(s.id))
                d.swatches.push_back(s);
        }
    }

    if (const DictValue *gs = field(root, "gradients")) {
        d.gradients.clear();
        for (size_t i = 0; i < count(gs); ++i) {
            GradientSwatch g;
            get(at(gs, i), "id", g.id);
            get(at(gs, i), "name", g.name);
            g.gradient = read_gradient(field(at(gs, i), "gradient"));
            g.gradient.id = g.id;
            if (g.id && g.gradient.on() && !d.find_gradient(g.id))
                d.gradients.push_back(std::move(g));
        }
    }

    /* A file from before character styles keeps the default set. */
    if (const DictValue *cstyles = field(root, "char_styles")) {
        d.char_styles.clear();
        for (size_t i = 0; i < count(cstyles); ++i) {
            const DictValue *o = at(cstyles, i);
            CharStyleDef st;
            get(o, "name", st.name);
            if (st.name.empty() || d.find_char_style(st.name))
                continue;
            const DictValue *fields = field(o, "fields");
            for (size_t k = 0; k < count(fields); ++k) {
                std::string f;
                if (const DictValue *v = at(fields, k); v && v->type == DICT_STRING && v->string_value)
                    f = v->string_value;
                for (int b = 0; b < 32; ++b)
                    if (*char_field_name(b) && f == char_field_name(b))
                        st.fields |= 1u << b;
            }
            st.type = read_char_style(field(o, "type"));
            st.type.char_style = st.name;
            d.char_styles.push_back(std::move(st));
        }
    }

    /* A file from before styles keeps the default set. */
    if (const DictValue *styles = field(root, "styles")) {
        d.styles.clear();
        for (size_t i = 0; i < count(styles); ++i) {
            StyleDef st;
            get(at(styles, i), "name", st.name);
            if (st.name.empty() || d.find_style(st.name))
                continue;
            get(at(styles, i), "next", st.next);
            st.para = read_para_style(field(at(styles, i), "para"));
            st.para.name = st.name;
            st.type = read_char_style(field(at(styles, i), "type"));
            d.styles.push_back(std::move(st));
        }
    }

    const DictValue *stories = field(root, "stories");
    for (size_t i = 0; i < count(stories); ++i) {
        const DictValue *so = at(stories, i);
        StoryEntry se;
        get(so, "id", se.id);
        const DictValue *thread = field(so, "thread");
        for (size_t t = 0; t < count(thread); ++t) {
            double id;
            if (number(at(thread, t), id) && id > 0)
                se.thread.push_back((ItemId) id);
        }
        const DictValue *paras = field(so, "paragraphs");
        for (size_t p = 0; p < count(paras); ++p) {
            Paragraph para;
            para.style = read_para_style(field(at(paras, p), "style"));
            const DictValue *runs = field(at(paras, p), "runs");
            for (size_t k = 0; k < count(runs); ++k) {
                Run run;
                run.style = read_char_style(field(at(runs, k), "style"));
                get(at(runs, k), "text", run.text);
                para.runs.push_back(std::move(run));
            }
            se.story.paragraphs.push_back(std::move(para));
        }
        d.stories.push_back(std::move(se));
    }

    const DictValue *pages = field(root, "pages");
    if (count(pages))
        d.pages.clear();
    size_t unknown = 0;
    auto read_page = [&](const DictValue *po) {
        Page page;
        get(po, "hidden", page.hidden);
        get(po, "master", page.master);
        if (const DictValue *mh = field(po, "master_hidden"))
            for (size_t k = 0; k < count(mh); ++k) {
                double v = 0;
                if (number(at(mh, k), v) && v > 0)
                    page.master_hidden.push_back((ItemId) v);
            }
        if (const DictValue *sec = field(po, "section")) {
            page.section_start = true;
            std::string style;
            get(sec, "style", style);
            page.section.style = numbering_from(style);
            get(sec, "start", page.section.start);
            get(sec, "prefix", page.section.prefix);
            get(sec, "name", page.section.name);
        }
        page.guides = read_guides(field(po, "guides"));
        const DictValue *items = field(po, "items");
        for (size_t k = 0; k < count(items); ++k) {
            Item it;
            if (read_item(at(items, k), it))
                page.items.push_back(std::move(it));
            else
                ++unknown;
        }
        return page;
    };
    for (size_t i = 0; i < count(pages); ++i)
        d.pages.push_back(read_page(at(pages, i)));
    if (const DictValue *ms = field(root, "masters")) {
        for (size_t i = 0; i < count(ms); ++i) {
            const DictValue *mo = at(ms, i);
            MasterPage m;
            get(mo, "id", m.id);
            get(mo, "prefix", m.prefix);
            get(mo, "name", m.name);
            get(mo, "based_on", m.based_on);
            float mg[4] = {0, 0, 0, 0};
            if (floats(mo, "margins", mg, 4) >= 4) {
                m.own_margins = true;
                m.margin_top = mg[0];
                m.margin_bottom = mg[1];
                m.margin_inside = mg[2];
                m.margin_outside = mg[3];
                get(mo, "columns", m.columns);
                get(mo, "gutter", m.gutter);
            }
            const DictValue *mp = field(mo, "pages");
            for (size_t k = 0; k < count(mp) && k < 2; ++k)
                m.pages.push_back(read_page(at(mp, k)));
            if (m.pages.empty())
                m.pages.resize(1);
            d.masters.push_back(std::move(m));
        }
        get(root, "default_master", d.default_master);
        get(root, "next_master", d.next_master);
    }
    if (unknown)
        r.warnings.push_back(std::to_string(unknown) + " items of kinds this version doesn't know were left out");
    d.guides = read_guides(field(root, "guides"));
    get(root, "next_id", d.next_id);
    get(root, "next_asset", d.next_asset);

    /* Pictures, before repair, so a bad id can be dropped and a frame that
     * names one can be reported. Bytes are loaded after, once the ids that
     * survive are known. The profile stays in the file bytes: probe fills
     * it back in, and it is not stored in document.json. */
    std::map<uint32_t, std::string> image_uris;
    const DictValue *assets = field(root, "assets");
    for (size_t i = 0; i < count(assets); ++i) {
        const DictValue *a = at(assets, i);
        std::string kind;
        get(a, "kind", kind);
        if (kind != "image")
            continue;
        ImageAsset asset;
        get(a, "id", asset.id);
        get(a, "name", asset.name);
        get(a, "source", asset.source);
        double stamp = 0;
        if (number(field(a, "source_size"), stamp) && stamp > 0) asset.source_size = (uint64_t) stamp;
        if (number(field(a, "source_mtime"), stamp)) asset.source_mtime = (int64_t) stamp;
        std::string hex;
        get(a, "hash", hex);
        if (!hex.empty())
            asset.hash = parse_hash(hex);
        std::string uri;
        get(a, "uri", uri);
        if (const DictValue *meta = field(a, "meta")) {
            std::string model;
            get(meta, "format", asset.meta.format);
            get(meta, "width", asset.meta.width_px);
            get(meta, "height", asset.meta.height_px);
            get(meta, "stored_width", asset.meta.stored_width_px);
            get(meta, "stored_height", asset.meta.stored_height_px);
            get(meta, "bit_depth", asset.meta.bit_depth);
            get(meta, "channels", asset.meta.channels);
            get(meta, "model", model);
            asset.meta.model = color_model_from(model);
            get(meta, "alpha", asset.meta.alpha);
            double ppi = 0;
            if (number(field(meta, "ppi_x"), ppi)) asset.meta.ppi_x = ppi;
            if (number(field(meta, "ppi_y"), ppi)) asset.meta.ppi_y = ppi;
            get(meta, "orientation", asset.meta.orientation);
        }
        if (asset.meta.stored_width_px <= 0) asset.meta.stored_width_px = asset.meta.width_px;
        if (asset.meta.stored_height_px <= 0) asset.meta.stored_height_px = asset.meta.height_px;
        if (asset.meta.orientation < 1 || asset.meta.orientation > 8) asset.meta.orientation = 1;
        if (asset.meta.bit_depth <= 0) asset.meta.bit_depth = 8;
        if (!image_uris.count(asset.id))
            image_uris[asset.id] = uri;
        d.images.push_back(std::move(asset));
    }
    std::map<uint32_t, std::string> vector_uris;
    for (size_t i = 0; i < count(assets); ++i) {
        const DictValue *a = at(assets, i);
        std::string kind;
        get(a, "kind", kind);
        if (kind != "vector")
            continue;
        VectorAsset asset;
        get(a, "id", asset.id);
        get(a, "name", asset.name);
        get(a, "source", asset.source);
        double wh = 0;
        if (number(field(a, "width"), wh)) asset.width = (float) wh;
        if (number(field(a, "height"), wh)) asset.height = (float) wh;
        get(a, "page", asset.page);
        asset.page = std::max(0, asset.page);
        if (const DictValue *sk = field(a, "skipped"))
            for (size_t k = 0; k < count(sk); ++k)
                if (const DictValue *v = at(sk, k); v && v->type == DICT_STRING && v->string_value)
                    asset.skipped.push_back(v->string_value);
        double stamp = 0;
        if (number(field(a, "source_size"), stamp) && stamp > 0) asset.source_size = (uint64_t) stamp;
        if (number(field(a, "source_mtime"), stamp)) asset.source_mtime = (int64_t) stamp;
        std::string hex;
        get(a, "hash", hex);
        if (!hex.empty())
            asset.hash = parse_hash(hex);
        std::string uri;
        get(a, "uri", uri);
        if (!vector_uris.count(asset.id))
            vector_uris[asset.id] = uri;
        d.vectors.push_back(std::move(asset));
    }
    repair(d, r.warnings);

    for (ImageAsset &asset : d.images) {
        r.images.note_id(asset.id);
        const std::string uri = image_uris.count(asset.id) ? image_uris[asset.id] : std::string();
        std::vector<uint8_t> bytes;
        std::string where = asset.name.empty() ? uri : asset.name;
        std::string link_path;
        bool got = false;
        if (is_package_ref(uri)) {
            const std::string entry = package_entry(uri);
            where = entry;
            bool found_entry = false;
            bytes = extract<uint8_t>(zip, entry, &found_entry, &budget);
            got = found_entry;
        } else if (std::string path; file_path_from_uri(uri, path)) {
            link_path = path;
            if (!load_linked) {
                r.images.add_link(asset.id, path, asset.meta);   // read when needed
                continue;
            }
            where = path;
            got = read_whole_file(path, &bytes);
        }
        if (!got || bytes.empty()) {
            if (!uri.empty())
                r.warnings.push_back("couldn't read the picture " + where);
            continue;                    // JSON metadata stays; the frame is a stand-in
        }
        ImageMetadata probed;
        std::string err;
        if (r.images.add(asset.id, std::move(bytes), &probed, &err)) {
            asset.meta = std::move(probed);   // the file wins over the JSON copy
            if (!link_path.empty())
                r.images.set_path(asset.id, link_path);
        } else
            r.warnings.push_back("couldn't read the picture " + where +
                                 (err.empty() ? "" : ": " + err));
    }

    /* Graphics are small, so a linked SVG is read here even when pictures
     * wait until they are on screen. The scene is what drawing uses. */
    /* Each file is read once (the pages of one PDF share it), then every
     * graphic is decoded on worker threads: a placed PDF of photos takes
     * most of a second a page */
    std::map<std::string, VectorStore::Bytes> read_once;
    struct Pending {
        VectorAsset *asset;
        std::string where, link_path;
    };
    std::vector<Pending> pending;
    std::vector<VectorDecodeJob> jobs;
    for (VectorAsset &asset : d.vectors) {
        r.vectors.note_id(asset.id);
        const std::string uri = vector_uris.count(asset.id) ? vector_uris[asset.id] : std::string();
        std::string where = asset.name.empty() ? uri : asset.name;
        std::string link_path;
        VectorStore::Bytes shared;
        if (auto hit = read_once.find(uri); !uri.empty() && hit != read_once.end()) {
            shared = hit->second;
            if (std::string path; !is_package_ref(uri) && file_path_from_uri(uri, path))
                link_path = path;
        } else {
            std::vector<uint8_t> bytes;
            bool got = false;
            if (is_package_ref(uri)) {
                const std::string entry = package_entry(uri);
                where = entry;
                bool found_entry = false;
                bytes = extract<uint8_t>(zip, entry, &found_entry, &budget);
                got = found_entry;
            } else if (std::string path; file_path_from_uri(uri, path)) {
                link_path = path;
                where = path;
                got = read_whole_file(path, &bytes);
            }
            if (!got || bytes.empty()) {
                if (!uri.empty())
                    r.warnings.push_back("couldn't read the graphic " + where);
                continue;
            }
            shared = std::make_shared<const std::vector<uint8_t>>(std::move(bytes));
            if (!uri.empty())
                read_once[uri] = shared;
        }
        pending.push_back({&asset, where, link_path});
        jobs.push_back({shared, asset.page});
    }
    std::vector<std::optional<VectorScene>> scenes;
    std::vector<std::string> errors;
    decode_vector_pages(jobs, scenes, &errors, progress ? [&](size_t done, size_t total) {
        progress(done, total);
        return true;
    } : std::function<bool(size_t, size_t)>());
    for (size_t i = 0; i < pending.size(); ++i) {
        VectorAsset &asset = *pending[i].asset;
        if (!scenes[i]) {
            r.warnings.push_back("couldn't read the graphic " + pending[i].where +
                                 (errors[i].empty() ? "" : ": " + errors[i]));
            continue;
        }
        asset.width = scenes[i]->width;
        asset.height = scenes[i]->height;
        asset.skipped = scenes[i]->skipped;
        r.vectors.add(asset.id, jobs[i].bytes, std::move(*scenes[i]));
        if (!pending[i].link_path.empty())
            r.vectors.set_path(asset.id, pending[i].link_path);
    }

    /* Fonts: embedded copies always; linked files only for families that
     * aren't installed here. */
    std::set<std::string> provided;      // "family/style" found
    for (size_t i = 0; i < count(assets); ++i) {
        const DictValue *a = at(assets, i);
        std::string kind, family, style, uri;
        get(a, "kind", kind);
        get(a, "family", family);
        get(a, "style", style);
        get(a, "uri", uri);
        if (kind != "font" || family.empty())
            continue;
        std::shared_ptr<Font> font;
        bool embedded = false;
        std::string file_path;
        if (is_package_ref(uri)) {
            const std::string entry = package_entry(uri);
            std::vector<char> bytes = extract(zip, entry, &found, &budget);
            const size_t slash = entry.find_last_of('/');
            font = found ? Font::load_bytes(std::move(bytes), entry.substr(slash + 1)) : nullptr;
            embedded = true;
            if (!font)
                r.warnings.push_back("the embedded font " + entry + " couldn't be read");
        } else if (!installed.has_installed_family(family) && file_path_from_uri(uri, file_path)) {
            font = Font::load_file(file_path);
        }
        if (font) {
            r.fonts.push_back({family, style, font, embedded});
            provided.insert(family + "/" + style);
        }
    }
    std::set<std::string> reported;
    for (const StoryEntry &se : d.stories)
        for (const Paragraph &p : se.story.paragraphs)
            for (const Run &run : p.runs) {
                const std::string style = run.style.face.empty()
                    ? FontLibrary::style_name(run.style.bold, run.style.italic)
                    : run.style.face;
                if (provided.count(run.style.family + "/" + style) ||
                    installed.has_installed_family(run.style.family))
                    continue;
                if (reported.insert(run.style.family + " " + style).second)
                    r.missing_fonts.push_back(run.style.family + " " + style);
            }

    r.ok = true;
    return r;
}

} // namespace pagemade
