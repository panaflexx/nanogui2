/*
 * fourty-two/svg_raster.cpp — Renders pagemade::VectorScene (decoded by
 * pagemade/src/plugin/xml.cpp + svg_import.cpp) into an offscreen OpenGL
 * framebuffer using NanoVG, returning a crisp RGBA texture with zero external
 * librsvg/cairo/glib dependencies.
 */
#include "svg_raster.h"

#include "plugin/svg_place.h"
#include "plugin/xml.h"
#include "geometry.h"
#include "image.h"
#include "vector.h"

#include <nanogui/opengl.h>
#include <nanovg.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Minimal pagemade glue symbols required by svg_import.cpp without pulling in
// pagemade's PDF/HarfBuzz/document stack.
// ---------------------------------------------------------------------------
namespace pagemade {

Transform Transform::rotate(float r) {
    const float cs = std::cos(r), sn = std::sin(r);
    return {cs, sn, -sn, cs, 0, 0};
}

Transform Transform::operator*(const Transform &o) const {
    return {a * o.a + c * o.b,     b * o.a + d * o.b,
            a * o.c + c * o.d,     b * o.c + d * o.d,
            a * o.e + c * o.f + e, b * o.e + d * o.f + f};
}

Transform Transform::inverse() const {
    const float det = a * d - b * c;
    if (std::fabs(det) < 1e-12f)
        return {};
    const float id = 1.f / det;
    return {d * id, -b * id, -c * id, a * id,
            (c * f - d * e) * id, (b * e - a * f) * id};
}

void VectorLoader::add(std::unique_ptr<VectorDecoder> decoder) {
    m_decoders.push_back(std::move(decoder));
}

bool ImageLoader::probe(const uint8_t *, size_t, ImageMetadata *, std::string *) const {
    return false;
}

ImageLoader &image_loader() {
    static ImageLoader loader;
    return loader;
}

} // namespace pagemade

namespace ft {

bool is_svg_bytes(const uint8_t *data, size_t n) {
    if (!data || n < 4) return false;
    size_t probe = std::min<size_t>(n, 512);
    std::string head((const char *)data, probe);
    for (char &c : head) c = (char)std::tolower((unsigned char)c);
    return head.find("<svg") != std::string::npos;
}

#if defined(NANOGUI_USE_OPENGL) || defined(NANOGUI_USE_GLES)

namespace {

struct FboTarget {
    GLuint fbo = 0, color = 0, stencil = 0;
    GLint prev_fbo = 0;
    GLint prev_vp[4] = {0, 0, 0, 0};

    bool make(int w, int h) {
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fbo);
        glGetIntegerv(GL_VIEWPORT, prev_vp);
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glGenRenderbuffers(1, &color);
        glBindRenderbuffer(GL_RENDERBUFFER, color);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, w, h);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color);
        glGenRenderbuffers(1, &stencil);
        glBindRenderbuffer(GL_RENDERBUFFER, stencil);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, w, h);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, stencil);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, stencil);
        glBindRenderbuffer(GL_RENDERBUFFER, 0);
        return glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    }

    ~FboTarget() {
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_fbo);
        glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
        if (stencil) glDeleteRenderbuffers(1, &stencil);
        if (color)   glDeleteRenderbuffers(1, &color);
        if (fbo)     glDeleteFramebuffers(1, &fbo);
    }
};

void emit_path(NVGcontext *ctx, const pagemade::Path &path,
               const std::vector<uint8_t> *windings) {
    nvgBeginPath(ctx);
    int sub = -1;
    bool open = false;
    auto end_sub = [&]() {
        if (!open) return;
        if (windings && sub >= 0 && (size_t)sub < windings->size())
            nvgPathWinding(ctx, (*windings)[(size_t)sub] ? NVG_CCW : NVG_CW);
        open = false;
    };
    for (const auto &c : path) {
        switch (c.kind) {
            case pagemade::PathCmd::Move:
                end_sub();
                ++sub;
                nvgMoveTo(ctx, c.x, c.y);
                open = true;
                break;
            case pagemade::PathCmd::Line:
                nvgLineTo(ctx, c.x, c.y);
                break;
            case pagemade::PathCmd::Quad:
                nvgQuadTo(ctx, c.cx1, c.cy1, c.x, c.y);
                break;
            case pagemade::PathCmd::Cubic:
                nvgBezierTo(ctx, c.cx1, c.cy1, c.cx2, c.cy2, c.x, c.y);
                break;
            case pagemade::PathCmd::Close:
                nvgClosePath(ctx);
                end_sub();
                break;
        }
    }
    end_sub();
}

bool apply_paint(NVGcontext *ctx, const pagemade::VectorPaint &p, bool for_stroke) {
    if (p.none()) return false;
    auto set_col = [&](const pagemade::Color &c) {
        NVGcolor nc = nvgRGBAf(c.r, c.g, c.b, c.a);
        if (for_stroke) nvgStrokeColor(ctx, nc);
        else            nvgFillColor(ctx, nc);
    };
    if (p.kind == pagemade::PaintKind::Solid || p.stops.size() < 2) {
        set_col(p.color);
        return true;
    }
    const auto &s0 = p.stops.front().color;
    const auto &s1 = p.stops.back().color;
    NVGcolor c0 = nvgRGBAf(s0.r, s0.g, s0.b, s0.a);
    NVGcolor c1 = nvgRGBAf(s1.r, s1.g, s1.b, s1.a);
    if (p.kind == pagemade::PaintKind::Linear) {
        pagemade::Point p0 = p.xf.apply({0.f, 0.f});
        pagemade::Point p1 = p.xf.apply({1.f, 0.f});
        NVGpaint grad = nvgLinearGradient(ctx, p0.x, p0.y, p1.x, p1.y, c0, c1);
        if (for_stroke) nvgStrokePaint(ctx, grad);
        else            nvgFillPaint(ctx, grad);
        return true;
    }
    if (p.kind == pagemade::PaintKind::Radial) {
        pagemade::Point c = p.xf.apply({0.f, 0.f});
        pagemade::Point e = p.xf.apply({1.f, 0.f});
        float r = std::hypot(e.x - c.x, e.y - c.y);
        NVGpaint grad = nvgRadialGradient(ctx, c.x, c.y, 0.f, std::max(r, 1e-3f), c0, c1);
        if (for_stroke) nvgStrokePaint(ctx, grad);
        else            nvgFillPaint(ctx, grad);
        return true;
    }
    set_col(p.color);
    return true;
}

void draw_shape(NVGcontext *ctx, const pagemade::VectorShape &sh) {
    if (sh.path.empty()) return;
    nvgSave(ctx);
    // Preserve exact premultiplied alpha when rendering onto a transparent FBO
    nvgGlobalCompositeBlendFuncSeparate(ctx,
        NVG_ONE, NVG_ONE_MINUS_SRC_ALPHA,
        NVG_ONE, NVG_ONE_MINUS_SRC_ALPHA);

    if (!sh.fill.none()) {
        emit_path(ctx, sh.path, sh.windings.get());
        nvgFillRule(ctx, sh.rule == pagemade::FillRule::EvenOdd
                             ? NVG_FILLRULE_EVENODD : NVG_FILLRULE_NONZERO);
        if (apply_paint(ctx, sh.fill, false))
            nvgFill(ctx);
    }
    if (!sh.stroke.none()) {
        emit_path(ctx, sh.path, nullptr);
        nvgStrokeWidth(ctx, sh.stroke.width);
        nvgLineCap(ctx, sh.stroke.cap == pagemade::LineCap::Round ? NVG_ROUND
                      : sh.stroke.cap == pagemade::LineCap::Square ? NVG_SQUARE : NVG_BUTT);
        nvgLineJoin(ctx, sh.stroke.join == pagemade::LineJoin::Round ? NVG_ROUND
                       : sh.stroke.join == pagemade::LineJoin::Bevel ? NVG_BEVEL : NVG_MITER);
        nvgMiterLimit(ctx, sh.stroke.miter_limit);
        if (apply_paint(ctx, sh.stroke.paint, true))
            nvgStroke(ctx);
    }
    nvgRestore(ctx);
}

void draw_text_node(NVGcontext *ctx, const pagemade::VectorText &vt) {
    if (vt.runs.empty()) return;
    nvgSave(ctx);
    nvgGlobalCompositeBlendFuncSeparate(ctx,
        NVG_ONE, NVG_ONE_MINUS_SRC_ALPHA,
        NVG_ONE, NVG_ONE_MINUS_SRC_ALPHA);
    nvgTransform(ctx, vt.xf.a, vt.xf.b, vt.xf.c, vt.xf.d, vt.xf.e, vt.xf.f);
    float cx = 0.f, cy = 0.f;
    for (const auto &run : vt.runs) {
        if (run.has_x) cx = run.x;
        if (run.has_y) cy = run.y;
        cx += run.dx;
        cy += run.dy;
        if (run.text.empty()) continue;
        const char *face = (run.weight >= 600) ? "sans-bold" : "sans";
        nvgFontFace(ctx, face);
        nvgFontSize(ctx, std::max(run.size, 1.f));
        nvgTextAlign(ctx, NVG_ALIGN_LEFT | NVG_ALIGN_BASELINE);
        nvgFillColor(ctx, nvgRGBAf(run.fill.r, run.fill.g, run.fill.b, run.fill.a));
        cx = nvgText(ctx, cx, cy, run.text.c_str(), nullptr);
    }
    nvgRestore(ctx);
}

void draw_scene(NVGcontext *ctx, const pagemade::VectorScene &sc) {
    if (!sc.order.empty()) {
        for (const auto &ref : sc.order) {
            if (ref.slot == pagemade::VectorSlot::Shape &&
                ref.index >= 0 && (size_t)ref.index < sc.shapes.size())
                draw_shape(ctx, sc.shapes[(size_t)ref.index]);
            else if (ref.slot == pagemade::VectorSlot::Text &&
                     ref.index >= 0 && (size_t)ref.index < sc.texts.size())
                draw_text_node(ctx, sc.texts[(size_t)ref.index]);
        }
    } else {
        for (const auto &sh : sc.shapes) draw_shape(ctx, sh);
        for (const auto &tx : sc.texts)  draw_text_node(ctx, tx);
    }
}

} // namespace

int decode_svg_to_nvg(NVGcontext *ctx, const uint8_t *data, size_t n,
                      float *out_w, float *out_h,
                      bool use_tint,
                      float tint_r, float tint_g, float tint_b, float tint_a) {
    if (!ctx || !is_svg_bytes(data, n)) return 0;

    pagemade::VectorScene scene;
    std::string err;
    if (!pagemade::decode_svg_paste(data, n, &scene, &err))
        return 0;
    if (!(scene.width > 0.f) || !(scene.height > 0.f))
        return 0;

    if (out_w) *out_w = scene.width;
    if (out_h) *out_h = scene.height;

    // Rasterize small icons at 2x-3x for crisp HiDPI rendering
    float scale = (scene.width <= 24.f && scene.height <= 24.f) ? 3.f
                : (scene.width < 64.f && scene.height < 64.f) ? 2.f : 1.f;
    int pw = std::clamp((int)std::ceil(scene.width * scale), 1, 1024);
    int ph = std::clamp((int)std::ceil(scene.height * scale), 1, 1024);
    float sx = (float)pw / scene.width;
    float sy = (float)ph / scene.height;

    FboTarget fbo;
    if (!fbo.make(pw, ph)) return 0;

    glViewport(0, 0, pw, ph);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0.f, 0.f, 0.f, 0.f);
    glClearStencil(0);
    glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

    nvgBeginFrame(ctx, (float)pw, (float)ph, 1.f);
    nvgScale(ctx, sx, sy);
    draw_scene(ctx, scene);
    nvgEndFrame(ctx);

    std::vector<uint8_t> raw((size_t)pw * (size_t)ph * 4);
    std::vector<uint8_t> flipped((size_t)pw * (size_t)ph * 4);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, pw, ph, GL_RGBA, GL_UNSIGNED_BYTE, raw.data());
    for (int r = 0; r < ph; ++r) {
        std::memcpy(&flipped[(size_t)r * (size_t)pw * 4],
                    &raw[(size_t)(ph - 1 - r) * (size_t)pw * 4],
                    (size_t)pw * 4);
    }

    if (use_tint) {
        const size_t npx = (size_t)pw * (size_t)ph;
        for (size_t i = 0; i < npx; ++i) {
            uint8_t *px = &flipped[i * 4];
            float a = (px[3] / 255.f) * tint_a;
            px[0] = (uint8_t)std::clamp(std::lround(tint_r * a * 255.f), 0L, 255L);
            px[1] = (uint8_t)std::clamp(std::lround(tint_g * a * 255.f), 0L, 255L);
            px[2] = (uint8_t)std::clamp(std::lround(tint_b * a * 255.f), 0L, 255L);
            px[3] = (uint8_t)std::clamp(std::lround(a * 255.f), 0L, 255L);
        }
    }

    return nvgCreateImageRGBA(ctx, pw, ph, NVG_IMAGE_PREMULTIPLIED, flipped.data());
}

#else

int decode_svg_to_nvg(NVGcontext *, const uint8_t *, size_t, float *, float *,
                      bool, float, float, float, float) {
    return 0;
}

#endif

} // namespace ft
