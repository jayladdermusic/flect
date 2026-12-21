#pragma once
#include <algorithm>
#include <array>
#include <vector>

namespace flect::detail {
// A peak holds the linked gain down for at least one millisecond.
// Average that gain over the same interval before playing the delayed
// sample. This gives each overload a full attack ramp before it arrives.
struct PeakGuard {
    using Sample = std::array<float, 2>;
    std::vector<Sample> samples;
    std::vector<float> gains;
    int pos = 0;
    float held = 1, block = 1;
    double sum = 0;

    explicit PeakGuard(int length) : samples(length), gains(length) {}

    void reset() {
        std::fill(gains.begin(),gains.end(),1);
        pos = 0;
        held = block = 1;
        sum = gains.size();
    }

    Sample push(Sample next) {
        float peak = std::max(std::abs(next[0]),std::abs(next[1]));
        if (peak > 1) block = std::min(block,1/peak);
        float gain = std::min(held,block);
        Sample result = samples[pos];
        samples[pos] = next;
        double scale = sum/gains.size();
        for (auto& sample : result) sample = std::clamp(sample*scale,-1.,1.);
        sum += double(gain)-gains[pos];
        gains[pos] = gain;
        if (++pos == int(gains.size())) {
            held = std::min(block,held+.01f);
            block = 1;
            pos = 0;
        }
        return result;
    }
};
}
