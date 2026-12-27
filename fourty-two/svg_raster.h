/*
 * fourty-two/svg_raster.h — Zero-external-dependency SVG decoder & NanoVG FBO
 * rasterizer powered by pagemade's in-tree XML + SVG importer.
 */
#pragma once

#include <cstddef>
#include <cstdint>

struct NVGcontext;

namespace ft {

/* Returns true if `data[0..n)` looks like an SVG document. */
bool is_svg_bytes(const uint8_t *data, size_t n);

/* Decode an SVG document with pagemade's SVG importer and rasterize it into
 * a premultiplied RGBA NanoVG texture via an offscreen OpenGL FBO.
 * When `use_tint` is true, treats the SVG's alpha as a CSS mask-image and
 * tints all pixels to `(tint_r, tint_g, tint_b, tint_a)`. */
int decode_svg_to_nvg(NVGcontext *ctx, const uint8_t *data, size_t n,
                      float *out_w = nullptr, float *out_h = nullptr,
                      bool use_tint = false,
                      float tint_r = 0.f, float tint_g = 0.f,
                      float tint_b = 0.f, float tint_a = 1.f);

} // namespace ft
