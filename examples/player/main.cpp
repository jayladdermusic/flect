#include <flect.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>

constexpr int rate = 48000;
using Block = std::array<float, 128>;

// Playback from resident mono audio. The source clock follows consumption.
class Player {
    flect::Stream stream{rate, 1, {1.35, -3}};
    const std::vector<float>& source;
    size_t cursor = 0;

public:
    explicit Player(const std::vector<float>& samples) : source(samples) {
        const float* in = source.data();
        float unused;
        float* out = &unused;
        cursor = stream.process(&in,std::min(stream.latency(),source.size()),&out,1).consumed;
    }

    size_t pull(Block& block) noexcept {
        size_t filled = 0;
        while (filled < block.size() && cursor < source.size()) {
            const float* input = source.data()+cursor;
            float* output = block.data()+filled;
            auto n = stream.process(&input, source.size()-cursor, &output, block.size()-filled);
            cursor += n.consumed;
            filled += n.produced;
        }
        if (filled < block.size()) {
            float* output = block.data()+filled;
            filled += stream.drain(&output, block.size()-filled);
        }
        std::fill(block.begin()+filled,block.end(),0);
        return filled;
    }
};

// Fixed-rate live input. Put startup silence before the first valid samples.
class LivePitch {
    flect::Stream stream{rate, 1, {1, 4}, flect::StreamMode::PitchOnly};

public:
    size_t delay() const noexcept { return stream.latency(); }

    void callback(const Block& input, Block& output) noexcept {
        const float* in = input.data();
        float* out = output.data();
        auto n = stream.process(&in,input.size(),&out,output.size());
        if (n.produced < output.size()) {
            std::move_backward(output.begin(),output.begin()+n.produced,output.end());
            std::fill_n(output.begin(),output.size()-n.produced,0);
        }
    }

    size_t finish(Block& output) noexcept {
        float* out = output.data();
        return stream.drain(&out,output.size());
    }
};

int main() {
    std::vector<float> source(4*rate);
    for (size_t i = 0; i < source.size(); ++i)
        source[i] = 0.25*std::sin(6.283185307179586*220*i/rate);

    Block input{}, output{};
    Player player(source);
    size_t played = 0;
    while (auto n = player.pull(output)) played += n;

    LivePitch live;
    size_t frames = 0;
    for (size_t i = 0; i < source.size(); i += input.size()) {
        std::copy_n(source.data()+i,input.size(),input.begin());
        live.callback(input,output);
        frames += output.size();
    }
    while (auto n = live.finish(output)) frames += n;

    std::cout << played << " playback frames, " << frames << " live frames including "
              << live.delay() << " frames of delay\n";
    return played == 259200 && frames == source.size()+live.delay() ? 0 : 1;
}
