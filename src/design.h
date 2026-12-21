#pragma once
#include "peak_guard.h"
#include <cmath>
#include <cstdint>
#include <numbers>
#include <stdexcept>

namespace flect::detail {
inline bool unit(double x) { return x >= 0 && x <= 1; }

inline double designRate(double rate, unsigned channels, bool valid) {
    if (!(rate >= 8000 && rate <= 192000 && (channels == 1 || channels == 2) && valid))
        throw std::invalid_argument("Invalid sound design settings");
    return rate;
}

struct Random {
    uint32_t state = 0x7d36b149;
    double bipolar() {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return state * (1.0 / 2147483648.0) - 1;
    }
};

struct Output {
    using Sample = PeakGuard::Sample;
    PeakGuard peaks;
    double dc[2]{};
    double coefficient;

    explicit Output(double rate) : peaks(std::lround(.001 * rate)),
        coefficient(1 - std::exp(-2 * std::numbers::pi * 8 / rate)) { reset(); }

    void reset() {
        dc[0] = dc[1] = 0;
        std::fill(peaks.samples.begin(), peaks.samples.end(), Sample{});
        peaks.reset();
    }

    Sample filter(Sample x) {
        for (int c = 0; c < 2; ++c) {
            double y = x[c] - dc[c];
            dc[c] += coefficient * y;
            if (std::abs(dc[c]) < 1e-24) dc[c] = 0;
            x[c] = float(y);
        }
        return peaks.push(x);
    }
};
}
