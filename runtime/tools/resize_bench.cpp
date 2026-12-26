// Checks that the fast eye resize gives the same bytes as the plain code, and measures both.
// Build it alone: g++ -std=c++20 -O2 -Isrc -Itests tools/resize_bench.cpp src/model/image_ops.cpp -o resize_bench

#include "resize_reference.h"

#include <chrono>
#include <cstdlib>

using namespace babble;

namespace {

// The median time of one resize in microseconds.
template <class F> double median_us(F &&f) {
    std::vector<double> us;
    for (int i = 0; i < 2000; i++) {
        const auto t0 = std::chrono::steady_clock::now();
        f();
        us.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count());
    }
    std::nth_element(us.begin(), us.begin() + 1000, us.end());
    return us[1000];
}

}

int main(int argc, char **argv) {
    const int rounds = argc > 1 ? std::atoi(argv[1]) : 5000;
    const std::string bad = img::reference::check_all(rounds);
    printf("%d rounds: %s\n", rounds, bad.empty() ? "all bytes are equal" : bad.c_str());

    std::mt19937 rng(1);
    std::vector<uint8_t> px(400 * 400), out(96 * 96), mid;
    img::reference::fill(px, 400, 7, rng);
    const img::View in{px.data(), 400, 400, 400};
    const img::Mut dst{out.data(), 96, 96, 96};
    const double plain = median_us([&] { img::reference::eye_resize(in, dst, mid); });
    const double fast = median_us([&] { img::resize_area_linear(in, dst, mid); });
    printf("400 -> 96, one view: plain %.1f us, fast %.1f us; at 120 views/s %.2f and %.2f ms/s\n", plain, fast,
           plain * 0.12, fast * 0.12);
    return bad.empty() ? 0 : 1;
}
