#include "canvas.hh"
#include "font.hh"
#include "glyphs.hh"
#include "msdf.hh"
#include "utf8.hh"

#include <algorithm>
#include <cmath>

namespace {
// Layout of a curve record (20 floats); bounding box lives at [14..17].
constexpr size_t kCurveFloats = 20;
constexpr size_t kBBoxMinX = 14, kBBoxMinY = 15, kBBoxMaxX = 16, kBBoxMaxY = 17;
}  // namespace

Canvas::Canvas(std::vector<float>& out, uint32_t screenW, uint32_t screenH,
               const Font* font,
               float insetTop, float insetBottom, float insetLeft, float insetRight)
    : out_(out), screenW_(screenW), screenH_(screenH), font_(font),
      insetTop_(insetTop), insetBottom_(insetBottom),
      insetLeft_(insetLeft), insetRight_(insetRight),
      contentW_(float(screenW) - insetLeft - insetRight),
      contentH_(float(screenH) - insetTop - insetBottom) {}

float Canvas::textWidth(std::string_view str, float size) const {
    if (msdf_) return msdf_->textWidth(str, size);
    return font_ ? font_->stringWidth(str, size) : stringWidth(str, size);
}

void Canvas::clear(Color c) {
    // frontShapes_ sits above the winding pass, so a background must never be
    // routed there; it belongs in out_ behind the fills.
    if (shapes_ && !frontShapes_) { rect(0.0f, 0.0f, float(screenW_), float(screenH_), c, 0.0f); return; }
    float hw = float(screenW_) * 0.5f;
    float hh = float(screenH_) * 0.5f;
    emitFilledRect(out_, hw, hh, hw, hh, c.r, c.g, c.b, c.a);
}

void Canvas::emitShapeQuad_(float x0, float y0, float x1, float y1,
                            float kind, const float d[6], Color c) {
    // 1px AA margin so the smoothed edge is never cut by the quad itself.
    x0 -= 1.0f; y0 -= 1.0f; x1 += 1.0f; y1 += 1.0f;
    if (clipActive_) {
        // Clamp the quad; the SDF is evaluated in absolute pixel coords, so
        // this clips the shape pixel-exactly (better than the curve path's
        // tile-granular clip).
        x0 = std::max(x0, clipX0_); x1 = std::min(x1, clipX1_);
        y0 = std::max(y0, clipY0_); y1 = std::min(y1, clipY1_);
        if (x0 >= x1 || y0 >= y1) return;
    }
    auto vert = [&](float vx, float vy) {
        float rec[14] = { vx, vy, c.r, c.g, c.b, c.a,
                          kind, d[0], d[1], d[2], d[3], d[4], d[5], 0.0f };
        shapeTarget_()->insert(shapeTarget_()->end(), rec, rec + 14);
    };
    vert(x0, y0); vert(x1, y0); vert(x1, y1);
    vert(x0, y0); vert(x1, y1); vert(x0, y1);
}

void Canvas::emitShapeQuadGrad_(float x0, float y0, float x1, float y1,
                                float kind, const float d[6],
                                Color topLeft, Color topRight,
                                Color bottomLeft, Color bottomRight) {
    x0 -= 1.0f; y0 -= 1.0f; x1 += 1.0f; y1 += 1.0f;
    if (clipActive_) {
        x0 = std::max(x0, clipX0_); x1 = std::min(x1, clipX1_);
        y0 = std::max(y0, clipY0_); y1 = std::min(y1, clipY1_);
        if (x0 >= x1 || y0 >= y1) return;
    }
    auto vert = [&](float vx, float vy, Color c) {
        float rec[14] = { vx, vy, c.r, c.g, c.b, c.a,
                          kind, d[0], d[1], d[2], d[3], d[4], d[5], 0.0f };
        shapeTarget_()->insert(shapeTarget_()->end(), rec, rec + 14);
    };
    vert(x0, y0, topLeft);    vert(x1, y0, topRight);    vert(x1, y1, bottomRight);
    vert(x0, y0, topLeft);    vert(x1, y1, bottomRight); vert(x0, y1, bottomLeft);
}

void Canvas::rectGradient(float x, float y, float w, float h,
                          Color topLeft, Color topRight,
                          Color bottomLeft, Color bottomRight, float radius) {
    if (shapeTarget_() && !rotActive_) {
        float d[6] = { x + w * 0.5f, y + h * 0.5f, w * 0.5f, h * 0.5f, radius, 0.0f };
        emitShapeQuadGrad_(x, y, x + w, y + h, 0.0f, d,
                           topLeft, topRight, bottomLeft, bottomRight);
        return;
    }
    // No per-vertex color on the curve/winding path — fall back to flat.
    rect(x, y, w, h, topLeft, radius);
}

void Canvas::rectGradient(float x, float y, float w, float h,
                          Color from, Color to, GradientDir dir, float radius) {
    if (dir == GradientDir::Horizontal)
        rectGradient(x, y, w, h, from, to, from, to, radius);
    else
        rectGradient(x, y, w, h, from, from, to, to, radius);
}

void Canvas::rect(float x, float y, float w, float h, Color c, float radius) {
    if (shapeTarget_() && !rotActive_) {
        float d[6] = { x + w * 0.5f, y + h * 0.5f, w * 0.5f, h * 0.5f, radius, 0.0f };
        emitShapeQuad_(x, y, x + w, y + h, 0.0f, d, c);
        return;
    }
    size_t start = out_.size();
    if (rotActive_) {
        // Rounded-box SDF can't be rotated; emit a rotatable capsule instead.
        emitRotatableRect_(x, y, w, h, c);
    } else {
        emitFilledRect(out_,
                       x + w * 0.5f, y + h * 0.5f,
                       w * 0.5f,     h * 0.5f,
                       c.r, c.g, c.b, c.a, radius);
    }
    clipFrom_(start);
}

void Canvas::rectOutline(float x, float y, float w, float h, Color c,
                         float radius, float thickness) {
    if (w <= 0.0f || h <= 0.0f || thickness <= 0.0f) return;

    // An inner stroke of `thickness`, so the outer edge stays on the caller's
    // bounds and a fill drawn with the same radius remains exactly covered.
    const float t = std::min(thickness, std::min(w, h));
    const float half = t * 0.5f;
    const float outer_radius =
        std::max(0.0f, std::min(radius, std::min(w, h) * 0.5f));
    const float path_radius = std::max(0.0f, outer_radius - half);

    if (rotActive_) {
        // A rounded-box SDF is screen-axis-aligned. Keep the border visible
        // and rotatable by drawing the four edge strips; the corner arcs are
        // lost, matching the engine's existing rotated-box limitation.
        rect(x, y, w, t, c);
        rect(x, y + h - t, w, t, c);
        rect(x, y, t, h, c);
        rect(x + w - t, y, t, h, c);
        return;
    }

    const float cx = x + w * 0.5f;
    const float cy = y + h * 0.5f;
    const float hw = std::max(0.0f, w * 0.5f - half);
    const float hh = std::max(0.0f, h * 0.5f - half);

    if (shapeTarget_()) {
        // kind 3 = rounded-box outline; d1.z carries the half thickness.
        float d[6] = { cx, cy, hw, hh, path_radius, half };
        emitShapeQuad_(x, y, x + w, y + h, 3.0f, d, c);
        return;
    }

    // Curve fallback: the existing type-2 rounded-box SDF already draws a
    // stroke when its lineWidth slot is non-zero. The path is inset by half
    // the stroke width, so the visible band remains inside the caller's rect.
    size_t start = out_.size();
    float rec[kCurveFloats] = {0};
    rec[0] = 2.0f;
    rec[1] = cx;
    rec[2] = cy;
    rec[3] = hw;
    rec[4] = hh;
    rec[5] = path_radius;
    rec[9] = c.r;
    rec[10] = c.g;
    rec[11] = c.b;
    rec[12] = c.a;
    rec[13] = half;
    rec[kBBoxMinX] = x - 1.0f;
    rec[kBBoxMinY] = y - 1.0f;
    rec[kBBoxMaxX] = x + w + 1.0f;
    rec[kBBoxMaxY] = y + h + 1.0f;
    out_.insert(out_.end(), rec, rec + kCurveFloats);
    clipFrom_(start);
}

void Canvas::image(TextureHandle tex, float x, float y, float w, float h,
                    float u0, float v0, float u1, float v1) {
  if (!images_ || tex == kInvalidTexture) return;
  ImageDraw d;
  d.tex = tex;
  d.x = x; d.y = y; d.w = w; d.h = h;
  d.u0 = u0; d.v0 = v0; d.u1 = u1; d.v1 = v1;
  d.exposure = toneExposure_; d.toneMode = toneMode_;
  d.white    = toneWhite_;    d.clipWarn = toneClipWarn_;
  d.whiteNits = toneWhiteNits_; d.headroom = toneHeadroom_;
  if (clipActive_) {
    d.hasClip = true;
    d.clipX = clipX0_; d.clipY = clipY0_;
    d.clipW = clipX1_ - clipX0_; d.clipH = clipY1_ - clipY0_;
  }
  images_->push_back(d);
}

void Canvas::imageFg(TextureHandle tex, float x, float y, float w, float h,
                      float u0, float v0, float u1, float v1) {
  if (!imagesFg_ || tex == kInvalidTexture) return;
  ImageDraw d;
  d.tex = tex;
  d.x = x; d.y = y; d.w = w; d.h = h;
  d.u0 = u0; d.v0 = v0; d.u1 = u1; d.v1 = v1;
  d.exposure = toneExposure_; d.toneMode = toneMode_;
  d.white    = toneWhite_;    d.clipWarn = toneClipWarn_;
  d.whiteNits = toneWhiteNits_; d.headroom = toneHeadroom_;
  if (clipActive_) {
    d.hasClip = true;
    d.clipX = clipX0_; d.clipY = clipY0_;
    d.clipW = clipX1_ - clipX0_; d.clipH = clipY1_ - clipY0_;
  }
  imagesFg_->push_back(d);
}

void Canvas::triangle(float x0, float y0, float x1, float y1,
                      float x2, float y2, Color c) {
    if (shapeTarget_() && !rotActive_) {
        float d[6] = { x0, y0, x1, y1, x2, y2 };
        emitShapeQuad_(std::min({x0, x1, x2}), std::min({y0, y1, y2}),
                       std::max({x0, x1, x2}), std::max({y0, y1, y2}),
                       2.0f, d, c);
        return;
    }
    size_t start = out_.size();
    auto edge = [&](float ax, float ay, float bx, float by) {
        xform_(ax, ay);
        xform_(bx, by);
        float rec[kCurveFloats] = {0};
        rec[0] = 6.0f;  // line segment, winding-fill pass (same as glyph edges)
        rec[1] = ax; rec[2] = ay;
        rec[3] = bx; rec[4] = by;
        rec[9] = c.r; rec[10] = c.g; rec[11] = c.b; rec[12] = c.a;
        rec[kBBoxMinX] = std::min(ax, bx); rec[kBBoxMinY] = std::min(ay, by);
        rec[kBBoxMaxX] = std::max(ax, bx); rec[kBBoxMaxY] = std::max(ay, by);
        out_.insert(out_.end(), rec, rec + kCurveFloats);
    };
    edge(x0, y0, x1, y1);
    edge(x1, y1, x2, y2);
    edge(x2, y2, x0, y0);
    clipFrom_(start);
}

void Canvas::polygon(const float* xy, int count, Color c) {
    if (!xy || count < 3) return;
    size_t start = out_.size();
    auto edge = [&](float ax, float ay, float bx, float by) {
        // Same guards as polyline(): a zero-length line record divides by zero
        // in the coverage shader, and NaN from a malformed ring corrupts tiles.
        if (ax == bx && ay == by) return;
        if (!std::isfinite(ax) || !std::isfinite(ay) ||
            !std::isfinite(bx) || !std::isfinite(by)) return;
        xform_(ax, ay);
        xform_(bx, by);
        float rec[kCurveFloats] = {0};
        rec[0] = 6.0f;  // line segment, winding-fill pass
        rec[1] = ax; rec[2] = ay;
        rec[3] = bx; rec[4] = by;
        rec[9] = c.r; rec[10] = c.g; rec[11] = c.b; rec[12] = c.a;
        rec[kBBoxMinX] = std::min(ax, bx); rec[kBBoxMinY] = std::min(ay, by);
        rec[kBBoxMaxX] = std::max(ax, bx); rec[kBBoxMaxY] = std::max(ay, by);
        out_.insert(out_.end(), rec, rec + kCurveFloats);
    };
    for (int i = 0; i < count; ++i) {
        int j = (i + 1) % count;
        edge(xy[2 * i], xy[2 * i + 1], xy[2 * j], xy[2 * j + 1]);
    }
    clipFrom_(start);
}

void Canvas::emitCapsule_(float ax, float ay, float bx, float by, float r, Color c) {
    xform_(ax, ay);
    xform_(bx, by);
    float minX = std::min(ax, bx) - r, maxX = std::max(ax, bx) + r;
    float minY = std::min(ay, by) - r, maxY = std::max(ay, by) + r;

    float rec[kCurveFloats] = {0};
    rec[0] = 3.0f;                       // SDF segment
    rec[1] = ax; rec[2] = ay;
    rec[3] = bx; rec[4] = by;
    rec[9] = c.r; rec[10] = c.g; rec[11] = c.b; rec[12] = c.a;
    rec[13] = r;                         // capsule radius (half thickness)
    rec[kBBoxMinX] = minX; rec[kBBoxMinY] = minY;
    rec[kBBoxMaxX] = maxX; rec[kBBoxMaxY] = maxY;
    out_.insert(out_.end(), rec, rec + kCurveFloats);
}

void Canvas::segment(float x0, float y0, float x1, float y1, float thickness, Color c) {
    if (shapeTarget_() && !rotActive_) {
        float r = thickness * 0.5f;
        float d[6] = { x0, y0, x1, y1, r, 0.0f };
        emitShapeQuad_(std::min(x0, x1) - r, std::min(y0, y1) - r,
                       std::max(x0, x1) + r, std::max(y0, y1) + r,
                       1.0f, d, c);
        return;
    }
    size_t start = out_.size();
    emitCapsule_(x0, y0, x1, y1, thickness * 0.5f, c);
    clipFrom_(start);
}

void Canvas::polyline(const float* xy, int count, float thickness, Color c) {
    if (count < 2) return;
    size_t start = out_.size();
    float r = thickness * 0.5f;
    for (int i = 1; i < count; ++i) {
        float ax = xy[2 * (i - 1)], ay = xy[2 * (i - 1) + 1];
        float bx = xy[2 * i],       by = xy[2 * i + 1];
        // Skip degenerate/non-finite segments: a zero-length capsule divides by
        // zero in the coverage shader's SDF, and NaN sneaks past the equality
        // check (NaN == NaN is false) then corrupts tile bboxes.
        if (ax == bx && ay == by) continue;
        if (!std::isfinite(ax) || !std::isfinite(ay) ||
            !std::isfinite(bx) || !std::isfinite(by)) continue;
        if (shapeTarget_() && !rotActive_) {
            float d[6] = { ax, ay, bx, by, r, 0.0f };
            emitShapeQuad_(std::min(ax, bx) - r, std::min(ay, by) - r,
                           std::max(ax, bx) + r, std::max(ay, by) + r,
                           1.0f, d, c);
            continue;
        }
        emitCapsule_(ax, ay, bx, by, r, c);
    }
    clipFrom_(start);
}

void Canvas::emitTextQuad_(float x0, float y0, float x1, float y1,
                           float u0, float v0, float u1, float v1,
                           float page, Color c) {
    static_assert(TextFont::FLOATS_PER_VERT == 9,
                  "vertex layout changed: update this emitter AND both "
                  "renderers' attribute tables AND msdf_vert.slang");
    auto vert = [&](float vx, float vy, float vu, float vv) {
        xform_(vx, vy);
        quads_->push_back(vx);  quads_->push_back(vy);
        quads_->push_back(vu);  quads_->push_back(vv);
        quads_->push_back(c.r); quads_->push_back(c.g);
        quads_->push_back(c.b); quads_->push_back(c.a);
        quads_->push_back(page);
    };
    vert(x0, y0, u0, v0); vert(x1, y0, u1, v0); vert(x1, y1, u1, v1);
    vert(x0, y0, u0, v0); vert(x1, y1, u1, v1); vert(x0, y1, u0, v1);
}

void Canvas::quadMsdfRect(float x, float y, float w, float h, Color c) {
    if (!msdf_ || !quads_) { rect(x, y, w, h, c, 0.0f); return; }

    // A texel that samples to full coverage. A font able to reserve one says
    // so; otherwise fall back to the middle of a laid-out 'I', which is what
    // this always did.
    //
    // That fallback's size used to be a hardcoded 100.0f — harmless for a
    // distance field baked once for every size, and a trap for a per-size
    // raster cache, where it requests a 100 px cell nothing will ever draw. It
    // also ignored q.draw, so a font lacking the glyph sampled (0,0) instead —
    // a transparent texel, and an invisible "solid" rect.
    float uc = 0.0f, vc = 0.0f;
    if (!msdf_->solidTexel(uc, vc)) {
        GlyphQuad q;
        msdf_->layout('I', 0.0f, 0.0f, 100.0f, q);
        if (!q.draw) { rect(x, y, w, h, c, 0.0f); return; }
        uc = (q.u0 + q.u1) * 0.5f;
        vc = (q.v0 + q.v1) * 0.5f;
    }

    float x0 = x, y0 = y, x1 = x + w, y1 = y + h;
    if (clipActive_) {
        if (x1 <= clipX0_ || x0 >= clipX1_ || y1 <= clipY0_ || y0 >= clipY1_) return;
        x0 = std::max(x0, clipX0_); x1 = std::min(x1, clipX1_);
        y0 = std::max(y0, clipY0_); y1 = std::min(y1, clipY1_);
    }
    // A solid rect: one texel for all four corners, and page 0 — the solid
    // texel is reserved before any glyph, so it is always on the first page.
    emitTextQuad_(x0, y0, x1, y1, uc, vc, uc, vc, 0.0f, c);
}

void Canvas::setRotation(float radians, float pivotX, float pivotY) {
    rotActive_ = true;
    rotCos_ = std::cos(radians);
    rotSin_ = std::sin(radians);
    rotPx_  = pivotX;
    rotPy_  = pivotY;
}

void Canvas::clearRotation() { rotActive_ = false; }

void Canvas::xform_(float& x, float& y) const {
    if (!rotActive_) return;
    float dx = x - rotPx_, dy = y - rotPy_;
    x = rotPx_ + dx * rotCos_ - dy * rotSin_;
    y = rotPy_ + dx * rotSin_ + dy * rotCos_;
}

void Canvas::rotateRecordsFrom_(size_t startIdx) {
    if (!rotActive_) return;
    for (size_t r = startIdx; r + kCurveFloats <= out_.size(); r += kCurveFloats) {
        int type = static_cast<int>(out_[r]);
        // Number of (x,y) points stored at slots [1..]: cubic=4, quad=3,
        // line/segment=2. Other (SDF box/parabola/halfplane) types aren't
        // closed under rotation and are not emitted while a rotation is active.
        int npts = (type == 4) ? 4 : (type == 5) ? 3 : (type == 6 || type == 3) ? 2 : 0;
        if (npts == 0) continue;
        float minX = 1e30f, minY = 1e30f, maxX = -1e30f, maxY = -1e30f;
        for (int k = 0; k < npts; ++k) {
            float px = out_[r + 1 + 2 * k], py = out_[r + 2 + 2 * k];
            xform_(px, py);
            out_[r + 1 + 2 * k] = px; out_[r + 2 + 2 * k] = py;
            minX = std::min(minX, px); minY = std::min(minY, py);
            maxX = std::max(maxX, px); maxY = std::max(maxY, py);
        }
        out_[r + kBBoxMinX] = minX; out_[r + kBBoxMinY] = minY;
        out_[r + kBBoxMaxX] = maxX; out_[r + kBBoxMaxY] = maxY;
    }
}

void Canvas::emitRotatableRect_(float x, float y, float w, float h, Color c) {
    // A horizontal capsule of half-thickness h/2 spanning [x, x+w] at mid-height:
    // segment endpoints inset by the radius so the rounded ends land at x and x+w.
    float hh = h * 0.5f;
    float ax = x + hh, ay = y + hh;
    float bx = x + w - hh, by = y + hh;
    if (bx < ax) { ax = bx = x + w * 0.5f; }  // degenerate (very short) button
    xform_(ax, ay); xform_(bx, by);

    // Tiling bbox: the rotated rectangle's 4 corners (the capsule fits inside).
    float cxs[4] = {x, x + w, x + w, x};
    float cys[4] = {y, y, y + h, y + h};
    float minX = 1e30f, minY = 1e30f, maxX = -1e30f, maxY = -1e30f;
    for (int i = 0; i < 4; ++i) {
        float px = cxs[i], py = cys[i];
        xform_(px, py);
        minX = std::min(minX, px); minY = std::min(minY, py);
        maxX = std::max(maxX, px); maxY = std::max(maxY, py);
    }

    float rec[kCurveFloats] = {0};
    rec[0] = 3.0f;                 // SDF segment
    rec[1] = ax; rec[2] = ay;
    rec[3] = bx; rec[4] = by;
    rec[9] = c.r; rec[10] = c.g; rec[11] = c.b; rec[12] = c.a;
    rec[13] = hh;                  // lineWidth = capsule radius → filled pill
    rec[kBBoxMinX] = minX; rec[kBBoxMinY] = minY;
    rec[kBBoxMaxX] = maxX; rec[kBBoxMaxY] = maxY;
    out_.insert(out_.end(), rec, rec + kCurveFloats);
}

void Canvas::setClip(float x, float y, float w, float h) {
    // Intersects with whatever is already clipped rather than replacing it.
    // Nested is the only reading that is ever right: a text field inside a
    // scrolling panel wants "my row AND what my caller allows", and under the
    // replacing behaviour its contents drew straight through the panel's
    // boundary — the field's box stopped at the edge while the text in it
    // carried on over the toolbar above.
    float nx0 = x, ny0 = y, nx1 = x + w, ny1 = y + h;
    if (clipActive_) {
        nx0 = std::max(nx0, clipX0_); ny0 = std::max(ny0, clipY0_);
        nx1 = std::min(nx1, clipX1_); ny1 = std::min(ny1, clipY1_);
    }
    clipActive_ = true;
    clipX0_ = nx0; clipY0_ = ny0;
    // An empty intersection must stay empty, not invert into a rect that
    // passes everything.
    clipX1_ = std::max(nx1, nx0); clipY1_ = std::max(ny1, ny0);
}

void Canvas::clearClip() { clipActive_ = false; }

void Canvas::occlude(float x, float y, float w, float h) {
    if (!quads_ || quads_->empty()) return;
    const float x0 = x, y0 = y, x1 = x + w, y1 = y + h;
    std::vector<float>& q = *quads_;
    // Derived from the emitter's own layout constant, not restated: this read
    // 48 (6 verts × 8 floats) after the vertex grew a page index to 9, so it
    // walked the buffer at the wrong stride — dropping and re-packing glyphs
    // at arbitrary offsets, which shreds the text rather than occluding it.
    constexpr int kVerts = 6;
    constexpr int kStride = TextFont::FLOATS_PER_VERT;
    constexpr int kFloatsPerGlyph = kVerts * kStride;
    size_t write = 0;
    for (size_t g = 0; g + kFloatsPerGlyph <= q.size(); g += kFloatsPerGlyph) {
        float cx = 0.0f, cy = 0.0f;       // glyph centre = mean of its 6 verts
        for (int v = 0; v < kVerts; v++) {
            cx += q[g + (size_t)v * kStride];
            cy += q[g + (size_t)v * kStride + 1];
        }
        cx /= 6.0f; cy /= 6.0f;
        if (cx >= x0 && cx < x1 && cy >= y0 && cy < y1) continue;  // occluded → drop
        if (write != g) std::copy(q.begin() + g, q.begin() + g + kFloatsPerGlyph,
                                  q.begin() + write);
        write += kFloatsPerGlyph;
    }
    q.resize(write);
}

void Canvas::clipFrom_(size_t startIdx) {
    if (!clipActive_) return;
    size_t write = startIdx;
    for (size_t r = startIdx; r + kCurveFloats <= out_.size(); r += kCurveFloats) {
        float minX = out_[r + kBBoxMinX], minY = out_[r + kBBoxMinY];
        float maxX = out_[r + kBBoxMaxX], maxY = out_[r + kBBoxMaxY];
        // Fully outside the clip rect — drop the record.
        if (maxX <= clipX0_ || minX >= clipX1_ ||
            maxY <= clipY0_ || minY >= clipY1_)
            continue;
        if (write != r)
            std::copy(out_.begin() + r, out_.begin() + r + kCurveFloats,
                      out_.begin() + write);
        // Clamp the tiling bounding box to the clip rect.
        out_[write + kBBoxMinX] = std::max(minX, clipX0_);
        out_[write + kBBoxMinY] = std::max(minY, clipY0_);
        out_[write + kBBoxMaxX] = std::min(maxX, clipX1_);
        out_[write + kBBoxMaxY] = std::min(maxY, clipY1_);
        write += kCurveFloats;
    }
    out_.resize(write);
}

void Canvas::emitText_(std::string_view str, float x, float baselineY, float size, Color c) {
    if (msdf_ && quads_) { emitTextMsdf_(str, x, baselineY, size, c); return; }
    size_t start = out_.size();
    if (font_)
        font_->emitString(out_, str, x, baselineY, size, c.r, c.g, c.b, c.a);
    else
        emitString(out_, str, x, baselineY, size, size * 0.07f, c.r, c.g, c.b, c.a);
    rotateRecordsFrom_(start);  // rotate glyph cubics when a rotation is active
    clipFrom_(start);
}

// MSDF text: lay out each glyph, clip its quad to the active clip rect (adjusting
// UVs proportionally so partly-visible glyphs at a scroll boundary don't bleed),
// and append two triangles to the quad buffer.
void Canvas::emitTextMsdf_(std::string_view str, float x, float baselineY, float size, Color c) {
    float pen = x;
    uint32_t prevCp = 0;   // kern partner; must advance even for undrawn glyphs
    for (size_t i = 0; i < str.size(); ) {
        uint32_t cp = utf8::nextCodepoint(str, i);
        GlyphQuad q;
        pen = msdf_->layout(cp, pen, baselineY, size, q, prevCp);
        prevCp = cp;
        if (!q.draw) continue;

        float x0 = q.x0, y0 = q.y0, x1 = q.x1, y1 = q.y1;
        float u0 = q.u0, v0 = q.v0, u1 = q.u1, v1 = q.v1;
        if (clipActive_) {
            if (x1 <= clipX0_ || x0 >= clipX1_ || y1 <= clipY0_ || y0 >= clipY1_)
                continue;  // fully outside
            float nx0 = std::max(x0, clipX0_), nx1 = std::min(x1, clipX1_);
            float ny0 = std::max(y0, clipY0_), ny1 = std::min(y1, clipY1_);
            // Re-map UVs to the clipped rectangle (linear across the quad).
            float fu0 = (nx0 - x0) / (x1 - x0), fu1 = (nx1 - x0) / (x1 - x0);
            float fv0 = (ny0 - y0) / (y1 - y0), fv1 = (ny1 - y0) / (y1 - y0);
            float ru0 = u0 + fu0 * (u1 - u0), ru1 = u0 + fu1 * (u1 - u0);
            float rv0 = v0 + fv0 * (v1 - v0), rv1 = v0 + fv1 * (v1 - v0);
            x0 = nx0; x1 = nx1; y0 = ny0; y1 = ny1;
            u0 = ru0; u1 = ru1; v0 = rv0; v1 = rv1;
        }
        emitTextQuad_(x0, y0, x1, y1, u0, v0, u1, v1, (float)q.page, c);
    }
}

void Canvas::mathGlyph(uint32_t key, float penX, float baselineY, float size, Color c) {
    if (!msdf_ || !quads_) return;
    GlyphQuad q;
    msdf_->layoutByKey(key, penX, baselineY, size, q);
    if (!q.draw) return;

    float x0 = q.x0, y0 = q.y0, x1 = q.x1, y1 = q.y1;
    float u0 = q.u0, v0 = q.v0, u1 = q.u1, v1 = q.v1;
    if (clipActive_) {
        if (x1 <= clipX0_ || x0 >= clipX1_ || y1 <= clipY0_ || y0 >= clipY1_) return;
        float nx0 = std::max(x0, clipX0_), nx1 = std::min(x1, clipX1_);
        float ny0 = std::max(y0, clipY0_), ny1 = std::min(y1, clipY1_);
        float fu0 = (nx0 - x0) / (x1 - x0), fu1 = (nx1 - x0) / (x1 - x0);
        float fv0 = (ny0 - y0) / (y1 - y0), fv1 = (ny1 - y0) / (y1 - y0);
        float ru0 = u0 + fu0 * (u1 - u0), ru1 = u0 + fu1 * (u1 - u0);
        float rv0 = v0 + fv0 * (v1 - v0), rv1 = v0 + fv1 * (v1 - v0);
        x0 = nx0; x1 = nx1; y0 = ny0; y1 = ny1;
        u0 = ru0; u1 = ru1; v0 = rv0; v1 = rv1;
    }
    emitTextQuad_(x0, y0, x1, y1, u0, v0, u1, v1, (float)q.page, c);
}

float Canvas::textWidthStyled(std::string_view str, float size, FontStyle style) const {
    if (style == FontStyle::Roman || !msdf_) return textWidth(str, size);
    float w = 0.0f;
    uint32_t prevCp = 0;
    for (size_t i = 0; i < str.size(); ) {
        uint32_t cp = utf8::nextCodepoint(str, i);
        uint32_t key = msdf_->keyForStyle(style, cp);
        // Mirrors textStyled()'s "kern first, then advance" exactly.
        w += msdf_->kernEmStyled(style, prevCp, cp) * size;
        w += key ? msdf_->advanceKey(key, size) : msdf_->advance(cp, size);
        prevCp = cp;
    }
    return w;
}

size_t Canvas::prefixFitStyled(std::string_view str, float maxW, float size, FontStyle style,
                               float* outWidth, size_t* outLastSpace) const {
    // Deliberately mirrors textWidthStyled()'s loop rather than calling it:
    // the running total after k codepoints is exactly what that function
    // returns for the first k codepoints, which is the whole guarantee this
    // offers. If that accumulation ever changes, both must change together.
    float w = 0.0f, fitW = 0.0f;
    size_t fit = 0, lastSpace = std::string_view::npos;
    uint32_t prevCp = 0;
    for (size_t i = 0; i < str.size(); ) {
        const size_t start = i;
        uint32_t cp = utf8::nextCodepoint(str, i);
        if (!msdf_) {
            // No font engine: textWidth() goes to font_->stringWidth() or the
            // built-in stringWidth(), neither of which is a per-codepoint
            // accumulation this can mirror. Measure the prefix outright rather
            // than guess — correctness first, and this is not the hot path.
            w = textWidth(str.substr(0, i), size);
        } else if (style == FontStyle::Roman) {
            // Mirrors RasterFont::textWidth() exactly, which is where
            // textWidthStyled() sends Roman via textWidth().
            w += msdf_->kernEmStyled(FontStyle::Roman, prevCp, cp) * size;
            w += msdf_->advance(cp, size);
        } else {
            uint32_t key = msdf_->keyForStyle(style, cp);
            w += msdf_->kernEmStyled(style, prevCp, cp) * size;
            w += key ? msdf_->advanceKey(key, size) : msdf_->advance(cp, size);
        }
        if (w > maxW) break;
        fit = i; fitW = w;
        if (cp == ' ') lastSpace = start;
        prevCp = cp;
    }
    if (outWidth)     *outWidth = fitW;
    if (outLastSpace) *outLastSpace = lastSpace;
    return fit;
}

void Canvas::textStyled(std::string_view str, float x, float y, float size, Color c, FontStyle style) {
    if (style == FontStyle::Roman || !msdf_ || !quads_) { text(str, x, y, size, c); return; }
    float baselineY = y + size, pen = x;
    uint32_t prevCp = 0;
    for (size_t i = 0; i < str.size(); ) {
        uint32_t cp = utf8::nextCodepoint(str, i);
        uint32_t key = msdf_->keyForStyle(style, cp);
        GlyphQuad q;
        // Kerning is applied HERE for both branches, using this style's own
        // table — layoutByKey() is key-addressed and has no codepoint to pair
        // on, so layout() is passed prevCp=0 to keep it from applying the
        // Roman table on top. textWidthStyled() sums the same kernEmStyled().
        pen += msdf_->kernEmStyled(style, prevCp, cp) * size;
        pen = key ? msdf_->layoutByKey(key, pen, baselineY, size, q)
                  : msdf_->layout(cp, pen, baselineY, size, q, 0);  // fall back to default face
        prevCp = cp;
        if (!q.draw) continue;
        float x0 = q.x0, y0 = q.y0, x1 = q.x1, y1 = q.y1;
        float u0 = q.u0, v0 = q.v0, u1 = q.u1, v1 = q.v1;
        if (clipActive_) {
            if (x1 <= clipX0_ || x0 >= clipX1_ || y1 <= clipY0_ || y0 >= clipY1_) continue;
            float nx0 = std::max(x0, clipX0_), nx1 = std::min(x1, clipX1_);
            float ny0 = std::max(y0, clipY0_), ny1 = std::min(y1, clipY1_);
            float fu0 = (nx0 - x0) / (x1 - x0), fu1 = (nx1 - x0) / (x1 - x0);
            float fv0 = (ny0 - y0) / (y1 - y0), fv1 = (ny1 - y0) / (y1 - y0);
            float ru0 = u0 + fu0 * (u1 - u0), ru1 = u0 + fu1 * (u1 - u0);
            float rv0 = v0 + fv0 * (v1 - v0), rv1 = v0 + fv1 * (v1 - v0);
            x0 = nx0; x1 = nx1; y0 = ny0; y1 = ny1; u0 = ru0; u1 = ru1; v0 = rv0; v1 = rv1;
        }
        emitTextQuad_(x0, y0, x1, y1, u0, v0, u1, v1, (float)q.page, c);
    }
}

void Canvas::text(std::string_view str, float x, float y, float size, Color c) {
    // y is top of text; baseline ≈ top + cap-height
    emitText_(str, x, y + size, size, c);
}

void Canvas::textRight(std::string_view str, float rightX, float y, float size, Color c) {
    float w = textWidth(str, size);
    emitText_(str, rightX - w, y + size, size, c);
}

void Canvas::textCentered(std::string_view str, float cx, float y, float size, Color c) {
    float w = textWidth(str, size);
    emitText_(str, cx - w * 0.5f, y + size, size, c);
}

void Canvas::button(float x, float y, float w, float h,
                    std::string_view label, Color bg, Color fg, float radius) {
    rect(x, y, w, h, bg, radius);
    float size = h * 0.32f;
    float tw   = textWidth(label, size);
    // Center label: horizontal center + vertical center (baseline offset = size)
    emitText_(label,
              x + (w - tw) * 0.5f,
              y + (h - size) * 0.5f + size,
              size, fg);
}
