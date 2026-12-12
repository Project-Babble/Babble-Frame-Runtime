#include "model/postprocess/face_post.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace babble::face {

bool parse_mode(const std::string &s, CalibMode *out) {
    if (s == "raw") *out = CalibMode::Raw;
    else if (s == "manual") *out = CalibMode::Manual;
    else if (s == "auto") *out = CalibMode::Auto;
    else return false;
    return true;
}

Calibration::Calibration(size_t n, CalibMode mode, float seed)
    : mode_(mode), seed_(std::clamp(seed, 0.0f, 1.0f)), range_(n, {0.0f, 1.0f}), max_(n, seed_) {}

void Calibration::set_range(size_t i, float min, float max) {
    if (i < range_.size())
        range_[i] = {min, max};
}

void Calibration::reset() { std::fill(max_.begin(), max_.end(), seed_); }

void Calibration::apply(std::vector<float> &x, bool present) {
    const size_t n = std::min(x.size(), max_.size());
    for (size_t i = 0; i < n; i++) {
        float v = std::isfinite(x[i]) ? x[i] : 0.0f;
        switch (mode_) {
        case CalibMode::Raw: break;
        case CalibMode::Manual: {
            const auto [lo, hi] = range_[i];
            v = hi - lo > 1e-6f ? (v - lo) / (hi - lo) : v;
            break;
        }
        case CalibMode::Auto: {
            // Clamp before updating the session ceiling so unbounded model outliers cannot crush a shape.
            v = std::clamp(v, 0.0f, 1.0f);
            if (present)
                max_[i] = std::max(max_[i], v);
            const float ceiling = std::max(max_[i], seed_);
            if (ceiling > 1e-6f)
                v /= ceiling;
            break;
        }
        }
        x[i] = std::clamp(v, 0.0f, 1.0f);
    }
}

}
