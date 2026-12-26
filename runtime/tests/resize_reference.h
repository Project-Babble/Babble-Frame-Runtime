#pragma once

// The plain scalar resize code that the fast code must match bit for bit, and a check that compares both.

#include "model/image_ops.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace babble::img::reference {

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

inline LinearTab linear_tab(uint32_t ssize, uint32_t dsize) {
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

inline void plain_linear(View src, Mut dst) {
    const LinearTab xt = linear_tab(src.width, dst.width);
    const LinearTab yt = linear_tab(src.height, dst.height);
    const int dw = int(dst.width);

    // Resize each source row horizontally into int buffers, as the OpenCV HResizeLinear does.
    auto hresize = [&](int sy, std::vector<int> &row) {
        const uint8_t *S = src.data + size_t(sy) * src.stride;
        int dx = 0;
        for (; dx < xt.limit; dx++) {
            int sx = xt.ofs[dx];
            row[dx] = S[sx] * xt.alpha[dx * 2] + S[sx + 1] * xt.alpha[dx * 2 + 1];
        }
        for (; dx < dw; dx++)
            row[dx] = S[xt.ofs[dx]] * kCoefScale;
    };

    std::vector<int> r0(dw), r1(dw);
    int have0 = -1, have1 = -1;
    for (uint32_t dy = 0; dy < dst.height; dy++) {
        int sy0 = yt.ofs[dy];
        int sy1 = std::min(sy0 + 1, int(src.height) - 1);
        // Use the resized rows again for the next destination rows.
        if (have0 != sy0) {
            if (have1 == sy0) {
                std::swap(r0, r1);
                std::swap(have0, have1);
            } else {
                hresize(sy0, r0);
                have0 = sy0;
            }
        }
        if (have1 != sy1) {
            hresize(sy1, r1);
            have1 = sy1;
        }
        const int b0 = yt.alpha[dy * 2], b1 = yt.alpha[dy * 2 + 1];
        uint8_t *D = dst.data + size_t(dy) * dst.stride;
        // Use the exact rounding of the OpenCV VResizeLinear.
        for (int x = 0; x < dw; x++)
            D[x] = uint8_t((((b0 * (r0[x] >> 4)) >> 16) + ((b1 * (r1[x] >> 4)) >> 16) + 2) >> 2);
    }
}

// This is the OpenCV resizeAreaFast for a downscale by integer factors kx and ky.
inline void plain_area_int(View src, Mut dst, uint32_t kx, uint32_t ky) {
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
        if (kx == 4 && ky == 4) {   // The 400 -> 100 eye resize. sum / 16 is exact, so round half to even in integers.
            for (uint32_t dx = 0; dx < dst.width; dx++) {
                const int *c = &col[size_t(dx) * 4];
                const int sum = c[0] + c[1] + c[2] + c[3], q = sum >> 4, r = sum & 15;
                D[dx] = uint8_t(q + (r > 8 || (r == 8 && (q & 1))));
            }
            continue;
        }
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

// The images that are the hardest for the rounding, and random ones.
inline void fill(std::vector<uint8_t> &px, uint32_t stride, int kind, std::mt19937 &rng) {
    const uint32_t r = rng();
    for (size_t i = 0; i < px.size(); i++) {
        const size_t x = i % stride, y = i / stride;
        switch (kind % 8) {
        case 0: px[i] = 0; break;
        case 1: px[i] = 255; break;
        case 2: px[i] = (x + y) % 2 ? 255 : 0; break;
        case 3: px[i] = uint8_t(x + y * 3 + r); break;
        case 4: px[i] = uint8_t((x / 4 + y / 4) % 2 ? 255 : r); break;
        case 5: px[i] = uint8_t((r & 0xff) + (x % 4 == 0 && y % 2)); break;   // Many block means end in one half.
        default: px[i] = uint8_t(rng() >> 11); break;
        }
    }
}

// Compares one size with guard bytes around the output, and returns "" or what is different.
inline std::string check(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh, int kind, std::mt19937 &rng) {
    const uint32_t stride = sw + rng() % 3 * 7, dstride = dw + rng() % 3 * 5;
    std::vector<uint8_t> src(size_t(stride) * (sh - 1) + sw);   // Without spare bytes after the last row.
    fill(src, stride, kind, rng);
    const View in{src.data(), sw, sh, stride};
    auto run = [&](const char *what, uint32_t w, uint32_t h, auto &&fast, auto &&plain) -> std::string {
        const uint32_t st = w + dstride - dw;
        std::vector<uint8_t> a(size_t(st) * h + 32, 0xa5), b = a;
        fast(Mut{a.data() + 16, w, h, st});
        plain(Mut{b.data() + 16, w, h, st});
        for (size_t i = 0; i < a.size(); i++)
            if (a[i] != b[i]) {
                char line[160];
                snprintf(line, sizeof line, "%s %ux%u to %ux%u, image %d: byte %zd is %d and not %d", what, sw, sh, w, h,
                         kind % 8, ssize_t(i) - 16, a[i], b[i]);
                return line;
            }
        return "";
    };
    std::string bad = run("linear", dw, dh, [&](Mut d) { img::resize_linear(in, d); }, [&](Mut d) { plain_linear(in, d); });
    if (bad.empty() && sw >= 4 && sh >= 4) {
        const View cut{in.data, sw / 4 * 4, sh / 4 * 4, in.stride};
        bad = run("area 4x4", sw / 4, sh / 4, [&](Mut d) { img::resize_area(cut, d); },
                  [&](Mut d) { plain_area_int(cut, d, 4, 4); });
    }
    return bad;
}

// The eye resize, 400 -> 100 -> 96.
inline void eye_resize(View src, Mut dst, std::vector<uint8_t> &mid) {
    mid.resize(100 * 100);
    plain_area_int(src, {mid.data(), 100, 100, 100}, 4, 4);
    plain_linear({mid.data(), 100, 100, 100}, dst);
}

// Compares many sizes and images, and returns "" or the first difference.
inline std::string check_all(int rounds) {
    std::mt19937 rng(20261226);
    std::vector<uint8_t> mid, a(96 * 96), b(96 * 96), px(400 * 400);
    for (int i = 0; i < rounds; i++) {
        fill(px, 400, i, rng);
        const View in{px.data(), 400, 400, 400};
        resize_area_linear(in, {a.data(), 96, 96, 96}, mid);
        eye_resize(in, {b.data(), 96, 96, 96}, mid);
        if (a != b)
            return "the eye resize is different for image " + std::to_string(i);
        std::string bad = check(100, 100, 96, 96, i, rng);
        const auto size = [&] { return uint32_t(rng() % (i % 4 ? 40 : 300) + 1); };
        if (bad.empty())
            bad = check(size(), size(), size(), size(), i, rng);
        if (!bad.empty())
            return bad;
    }
    return "";
}

}
