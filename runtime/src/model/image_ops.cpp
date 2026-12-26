#include "model/image_ops.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

namespace babble::img {

namespace {

// This is cvRound, which rounds half to even as the OpenCV lrint does.
inline int round_even(double v) { return int(std::nearbyint(v)); }
inline uint8_t sat_u8(int v) { return uint8_t(std::clamp(v, 0, 255)); }

constexpr int kCoefBits = 11;              // This is INTER_RESIZE_COEF_BITS.
constexpr int kCoefScale = 1 << kCoefBits; // This is INTER_RESIZE_COEF_SCALE.

// This table holds the source index and fixed-point weights for each destination coordinate, as OpenCV does.
struct LinearTab {
    std::vector<int> ofs;
    std::vector<int16_t> alpha;   // There are 2 weights for each destination coordinate.
    int limit;                    // A coordinate at or above limit reads one source sample.
};

LinearTab linear_tab(uint32_t ssize, uint32_t dsize) {
    LinearTab t;
    t.ofs.resize(dsize);
    t.alpha.resize(dsize * 2);
    t.limit = int(dsize);
    const double scale = double(ssize) / double(dsize);
    for (uint32_t d = 0; d < dsize; d++) {
        float f = float((d + 0.5) * scale - 0.5);
        int s = int(std::floor(f));
        f -= float(s);
        if (s < 0) {
            f = 0;
            s = 0;
        }
        if (s + 1 >= int(ssize)) {
            t.limit = std::min(t.limit, int(d));
            if (s >= int(ssize) - 1) {
                f = 0;
                s = int(ssize) - 1;
            }
        }
        t.ofs[d] = s;
        t.alpha[d * 2] = int16_t(round_even((1.f - f) * kCoefScale));
        t.alpha[d * 2 + 1] = int16_t(round_even(f * kCoefScale));
    }
    return t;
}

// This is one entry of the OpenCV computeResizeAreaTab table.
struct AreaTab {
    int di, si;
    float alpha;
};

std::vector<AreaTab> area_tab(int ssize, int dsize, double scale) {
    std::vector<AreaTab> tab;
    for (int dx = 0; dx < dsize; dx++) {
        double fsx1 = dx * scale;
        double fsx2 = fsx1 + scale;
        double cell = std::min(scale, ssize - fsx1);
        int sx1 = int(std::ceil(fsx1)), sx2 = int(std::floor(fsx2));
        sx2 = std::min(sx2, ssize - 1);
        sx1 = std::min(sx1, sx2);
        if (sx1 - fsx1 > 1e-3)
            tab.push_back({dx, sx1 - 1, float((sx1 - fsx1) / cell)});
        for (int sx = sx1; sx < sx2; sx++)
            tab.push_back({dx, sx, float(1.0 / cell)});
        if (fsx2 - sx2 > 1e-3)
            tab.push_back({dx, sx2, float(std::min(std::min(fsx2 - sx2, 1.), cell) / cell)});
    }
    return tab;
}

}

namespace {

// The tables and row buffers of one resize_linear size.
struct LinearPlan {
    uint32_t sw = 0, sh = 0, dw = 0, dh = 0;
    LinearTab x, y;
    std::vector<int16_t> r0, r1;
    // For each 8 output pixels: the first source pixel, and the place of each source pair after it.
    std::vector<uint32_t> base;
    std::vector<uint8_t> pick;

    LinearPlan() = default;
    LinearPlan(uint32_t w, uint32_t h, uint32_t dw_, uint32_t dh_)
        : sw(w), sh(h), dw(dw_), dh(dh_), x(linear_tab(w, dw_)), y(linear_tab(h, dh_)), r0(dw_), r1(dw_) {
        for (uint32_t d = 0; w >= 16 && d + 8 <= dw; d += 8) {
            const uint32_t b = std::min(uint32_t(x.ofs[d]), w - 16);
            if (std::min(uint32_t(x.ofs[d + 7]) + 1, w - 1) - b > 15)   // A strong downscale does not fit in one read.
                break;
            base.push_back(b);
            for (uint32_t i = d; i < d + 8; i++) {
                pick.push_back(uint8_t(uint32_t(x.ofs[i]) - b));
                pick.push_back(uint8_t(std::min(uint32_t(x.ofs[i]) + 1, w - 1) - b));
            }
        }
    }
};

// Each thread uses few sizes, so it keeps the last ones.
LinearPlan &linear_plan(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh) {
    thread_local LinearPlan plans[4];
    thread_local uint32_t next = 0;
    for (LinearPlan &p : plans)
        if (p.sw == sw && p.sh == sh && p.dw == dw && p.dh == dh)
            return p;
    LinearPlan &p = plans[next++ % 4];
    p = LinearPlan(sw, sh, dw, dh);
    return p;
}

// Resizes one source row as the OpenCV HResizeLinear does, and drops the 4 bits that VResizeLinear does not use.
void hresize(const LinearPlan &p, const uint8_t *S, int16_t *row) {
    const LinearTab &t = p.x;
    int dx = 0;
#if defined(__ARM_NEON)
    for (size_t k = 0; k < p.base.size(); k++, dx += 8) {
        const uint8x16_t s = vqtbl1q_u8(vld1q_u8(S + p.base[k]), vld1q_u8(&p.pick[k * 16]));
        const int16x8_t s0 = vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(s)));
        const int16x8_t s1 = vreinterpretq_s16_u16(vmovl_high_u8(s));
        const int16x8_t a0 = vld1q_s16(&t.alpha[size_t(dx) * 2]), a1 = vld1q_s16(&t.alpha[size_t(dx) * 2 + 8]);
        const int32x4_t v0 = vpaddq_s32(vmull_s16(vget_low_s16(s0), vget_low_s16(a0)), vmull_high_s16(s0, a0));
        const int32x4_t v1 = vpaddq_s32(vmull_s16(vget_low_s16(s1), vget_low_s16(a1)), vmull_high_s16(s1, a1));
        vst1q_s16(row + dx, vshrn_high_n_s32(vshrn_n_s32(v0, 4), v1, 4));
    }
#endif
    for (; dx < t.limit; dx++) {
        const int sx = t.ofs[dx];
        row[dx] = int16_t((S[sx] * t.alpha[dx * 2] + S[sx + 1] * t.alpha[dx * 2 + 1]) >> 4);
    }
    for (; dx < int(p.dw); dx++)
        row[dx] = int16_t((S[t.ofs[dx]] * kCoefScale) >> 4);
}

// Mixes two resized rows with the exact rounding of the OpenCV VResizeLinear.
void vresize(const int16_t *r0, const int16_t *r1, int16_t b0, int16_t b1, uint8_t *D, int dw) {
    int x = 0;
#if defined(__ARM_NEON)
    auto high = [](int16x8_t r, int16_t b) {   // (r * b) >> 16
        return vuzp2q_s16(vreinterpretq_s16_s32(vmull_n_s16(vget_low_s16(r), b)),
                          vreinterpretq_s16_s32(vmull_high_n_s16(r, b)));
    };
    auto mix = [&](int at) {
        return vreinterpretq_u16_s16(vaddq_s16(high(vld1q_s16(r0 + at), b0), high(vld1q_s16(r1 + at), b1)));
    };
    for (; x + 16 <= dw; x += 16)
        vst1q_u8(D + x, vrshrn_high_n_u16(vrshrn_n_u16(mix(x), 2), mix(x + 8), 2));
#endif
    for (; x < dw; x++)
        D[x] = uint8_t((((b0 * r0[x]) >> 16) + ((b1 * r1[x]) >> 16) + 2) >> 2);
}

}

void resize_linear(View src, Mut dst) {
    LinearPlan &p = linear_plan(src.width, src.height, dst.width, dst.height);
    int have0 = -1, have1 = -1;
    for (uint32_t dy = 0; dy < dst.height; dy++) {
        const int sy0 = p.y.ofs[dy];
        const int sy1 = std::min(sy0 + 1, int(src.height) - 1);
        // Use the resized rows again for the next destination rows.
        if (have0 != sy0) {
            if (have1 == sy0) {
                std::swap(p.r0, p.r1);
                std::swap(have0, have1);
            } else {
                hresize(p, src.data + size_t(sy0) * src.stride, p.r0.data());
                have0 = sy0;
            }
        }
        if (have1 != sy1) {
            hresize(p, src.data + size_t(sy1) * src.stride, p.r1.data());
            have1 = sy1;
        }
        vresize(p.r0.data(), p.r1.data(), p.y.alpha[dy * 2], p.y.alpha[dy * 2 + 1],
                dst.data + size_t(dy) * dst.stride, int(dst.width));
    }
}

namespace {

// The mean of each 4x4 block, rounded half to even: sum / 16 is exact, so integers are enough.
void resize_area_4x4(View src, Mut dst) {
    for (uint32_t dy = 0; dy < dst.height; dy++) {
        const uint8_t *r[4];
        for (uint32_t y = 0; y < 4; y++)
            r[y] = src.data + size_t(dy * 4 + y) * src.stride;
        uint8_t *D = dst.data + size_t(dy) * dst.stride;
        uint32_t dx = 0;
#if defined(__ARM_NEON)
        auto pairs = [&](size_t at) {
            uint16x8_t s = vpaddlq_u8(vld1q_u8(r[0] + at));
            for (int y = 1; y < 4; y++)
                s = vpadalq_u8(s, vld1q_u8(r[y] + at));
            return s;
        };
        for (; dx + 8 <= dst.width; dx += 8) {
            const uint16x8_t sum = vpaddq_u16(pairs(size_t(dx) * 4), pairs(size_t(dx) * 4 + 16));
            const uint16x8_t odd = vandq_u16(vshrq_n_u16(sum, 4), vdupq_n_u16(1));
            vst1_u8(D + dx, vshrn_n_u16(vaddq_u16(vaddq_u16(sum, vdupq_n_u16(7)), odd), 4));
        }
#endif
        for (; dx < dst.width; dx++) {
            uint32_t sum = 0;
            for (size_t x = size_t(dx) * 4; x < size_t(dx) * 4 + 4; x++)
                sum += uint32_t(r[0][x]) + r[1][x] + r[2][x] + r[3][x];
            D[dx] = uint8_t((sum + 7 + (sum >> 4 & 1)) >> 4);
        }
    }
}

// This is the OpenCV resizeAreaFast for a downscale by integer factors kx and ky.
void resize_area_int(View src, Mut dst, uint32_t kx, uint32_t ky) {
    if (kx == 4 && ky == 4) {   // The 400 -> 100 eye resize.
        resize_area_4x4(src, dst);
        return;
    }
    const float scale = 1.f / float(kx * ky);
    const bool half_up = kx == 2 && ky == 2;   // The OpenCV SIMD path for 2x2 rounds half up; saturate_cast rounds half to even.
    std::vector<int> col(size_t(dst.width) * kx);   // These are the column sums of the ky source rows of one output row.
    for (uint32_t dy = 0; dy < dst.height; dy++) {
        std::fill(col.begin(), col.end(), 0);
        for (uint32_t y = 0; y < ky; y++) {   // This plain loop is vectorised by the compiler.
            const uint8_t *S = src.data + size_t(dy * ky + y) * src.stride;
            for (size_t x = 0; x < col.size(); x++)
                col[x] += S[x];
        }
        uint8_t *D = dst.data + size_t(dy) * dst.stride;
        const uint32_t area = kx * ky;
        if (half_up) {   // The 128 -> 64 crop resize.
            for (uint32_t dx = 0; dx < dst.width; dx++)
                D[dx] = uint8_t((col[size_t(dx) * 2] + col[size_t(dx) * 2 + 1] + 2) >> 2);
            continue;
        }
        for (uint32_t dx = 0; dx < dst.width; dx++) {
            int sum = 0;
            for (uint32_t x = 0; x < kx; x++)
                sum += col[size_t(dx) * kx + x];
            D[dx] = area == 1 ? uint8_t(sum) : sat_u8(round_even(float(sum) * scale));
        }
    }
}

}

void resize_area(View src, Mut dst) {
    if (src.width % dst.width == 0 && src.height % dst.height == 0) {
        resize_area_int(src, dst, src.width / dst.width, src.height / dst.height);
        return;
    }
    const double sx = double(src.width) / dst.width, sy = double(src.height) / dst.height;
    const auto xtab = area_tab(int(src.width), int(dst.width), sx);
    const auto ytab = area_tab(int(src.height), int(dst.height), sy);
    const int dw = int(dst.width);

    std::vector<float> buf(dw), sum(dw, 0.f);
    int prev_dy = ytab.empty() ? 0 : ytab[0].di;
    int prev_sy = -1;
    for (const AreaTab &yt : ytab) {
        if (yt.si != prev_sy) {
            const uint8_t *S = src.data + size_t(yt.si) * src.stride;
            std::fill(buf.begin(), buf.end(), 0.f);
            for (const AreaTab &xt : xtab)
                buf[xt.di] += float(S[xt.si]) * xt.alpha;
            prev_sy = yt.si;
        }
        if (yt.di != prev_dy) {
            uint8_t *D = dst.data + size_t(prev_dy) * dst.stride;
            for (int x = 0; x < dw; x++) {
                D[x] = sat_u8(round_even(sum[x]));
                sum[x] = yt.alpha * buf[x];
            }
            prev_dy = yt.di;
        } else {
            for (int x = 0; x < dw; x++)
                sum[x] += yt.alpha * buf[x];
        }
    }
    uint8_t *D = dst.data + size_t(prev_dy) * dst.stride;
    for (int x = 0; x < dw; x++)
        D[x] = sat_u8(round_even(sum[x]));
}

void equalize_hist(View src, Mut dst) {
    uint32_t hist[256] = {0};
    for (uint32_t y = 0; y < src.height; y++) {
        const uint8_t *S = src.data + size_t(y) * src.stride;
        for (uint32_t x = 0; x < src.width; x++)
            hist[S[x]]++;
    }
    const uint32_t total = src.width * src.height;
    int i = 0;
    while (i < 255 && !hist[i])
        i++;
    uint8_t lut[256];
    if (hist[i] == total) {
        for (uint32_t y = 0; y < dst.height; y++)
            memset(dst.data + size_t(y) * dst.stride, i, dst.width);
        return;
    }
    const float scale = (256 - 1.f) / float(total - hist[i]);
    int sum = 0;
    for (lut[i++] = 0; i < 256; i++) {
        sum += int(hist[i]);
        lut[i] = sat_u8(round_even(float(sum) * scale));
    }
    for (uint32_t y = 0; y < src.height; y++) {
        const uint8_t *S = src.data + size_t(y) * src.stride;
        uint8_t *D = dst.data + size_t(y) * dst.stride;
        for (uint32_t x = 0; x < src.width; x++)
            D[x] = lut[S[x]];
    }
}

void flip_horizontal(View src, Mut dst) {
    for (uint32_t y = 0; y < src.height; y++) {
        const uint8_t *S = src.data + size_t(y) * src.stride;
        uint8_t *D = dst.data + size_t(y) * dst.stride;
        for (uint32_t x = 0; x < src.width; x++)
            D[x] = S[src.width - 1 - x];
    }
}

void flip_vertical(View src, Mut dst) {
    for (uint32_t y = 0; y < src.height; y++)
        memcpy(dst.data + size_t(y) * dst.stride, src.data + size_t(src.height - 1 - y) * src.stride, src.width);
}

void rotate(View src, Mut dst, int q) {
    q = ((q % 4) + 4) % 4;
    const uint32_t w = src.width, h = src.height;
    for (uint32_t y = 0; y < dst.height; y++) {
        uint8_t *D = dst.data + size_t(y) * dst.stride;
        for (uint32_t x = 0; x < dst.width; x++) {
            uint32_t sx, sy;
            switch (q) {
            case 0: sx = x; sy = y; break;
            case 1: sx = w - 1 - y; sy = x; break;          // This is 90° counter-clockwise.
            case 2: sx = w - 1 - x; sy = h - 1 - y; break;  // This is 180°.
            default: sx = y; sy = h - 1 - x; break;         // This is 90° clockwise.
            }
            D[x] = src.data[size_t(sy) * src.stride + sx];
        }
    }
}

void resize_area_linear(View src, Mut dst, std::vector<uint8_t> &mid) {
    // Use the largest factor k that divides both sides and keeps the middle image at least as big as dst.
    uint32_t k = 1;
    for (uint32_t c = 2; src.width / c >= dst.width && src.height / c >= dst.height; c++)
        if (src.width % c == 0 && src.height % c == 0)
            k = c;
    const uint32_t mw = src.width / k, mh = src.height / k;
    if (k == 1 || (mw == dst.width && mh == dst.height)) {   // No integer step helps, or it is the whole resize.
        resize_area(src, dst);
        return;
    }
    mid.resize(size_t(mw) * mh);
    resize_area(src, {mid.data(), mw, mh, mw});
    resize_linear({mid.data(), mw, mh, mw}, dst);
}

// This is the OpenCV getRectSubPix_Cn_ for uchar with 16-bit fixed-point weights (scale_fixpt, cast_8u) and adjustRect.
void get_rect_sub_pix(View src, Mut dst, float cx, float cy) {
    const int W = int(src.width), H = int(src.height), ww = int(dst.width), wh = int(dst.height);
    const ptrdiff_t step = ptrdiff_t(src.stride);
    cx -= float(ww - 1) * 0.5f;
    cy -= float(wh - 1) * 0.5f;
    const int ix = int(std::floor(cx)), iy = int(std::floor(cy));
    const float a = cx - float(ix), b = cy - float(iy);
    auto fix = [](float w) { return round_even(double(w * float(1 << 16))); };
    const int a11 = fix((1.f - a) * (1.f - b)), a12 = fix(a * (1.f - b)), a21 = fix((1.f - a) * b), a22 = fix(a * b);
    const int b1 = fix(1.f - b), b2 = fix(b);
    auto cast = [](int v) { return uint8_t((v + (1 << 15)) >> 16); };
    const uint8_t *S = src.data;

    if (0 <= ix && ix < W - ww && 0 <= iy && iy < H - wh) {   // The window is inside the image.
        for (int i = 0; i < wh; i++) {
            const uint8_t *r0 = S + (iy + i) * step + ix, *r1 = r0 + step;
            uint8_t *D = dst.data + size_t(i) * dst.stride;
            for (int j = 0; j < ww; j++)
                D[j] = cast(r0[j] * a11 + r0[j + 1] * a12 + r1[j] * a21 + r1[j + 1] * a22);
        }
        return;
    }
    // The window is partly outside, so clamp it as adjustRect does. off is an offset from S, and every read is in the image.
    ptrdiff_t off = 0;
    int rx = 0, rw = ww, ry = 0, rh = wh;
    if (ix >= 0)
        off += ix;
    else
        rx = std::min(-ix, ww);
    if (ix >= W - ww) {
        rw = W - ix - 1;
        if (rw < 0) {
            off += rw;
            rw = 0;
        }
    }
    if (iy >= 0)
        off += iy * step;
    else
        ry = -iy;
    if (iy >= H - wh) {
        rh = H - iy - 1;
        if (rh < 0) {
            off += rh * step;
            rh = 0;
        }
    }
    off -= rx;
    for (int i = 0; i < wh; i++) {
        ptrdiff_t off2 = off + step;
        if (i < ry || i >= rh)   // Rows above and below the image repeat the edge row.
            off2 -= step;
        uint8_t *D = dst.data + size_t(i) * dst.stride;
        std::fill(D, D + rx, cast(S[off + rx] * b1 + S[off2 + rx] * b2));
        std::fill(D + rw, D + ww, cast(S[off + rw] * b1 + S[off2 + rw] * b2));
        for (int j = rx; j < rw; j++)
            D[j] = cast(S[off + j] * a11 + S[off + j + 1] * a12 + S[off2 + j] * a21 + S[off2 + j + 1] * a22);
        if (i < rh)
            off = off2;
    }
}

}
