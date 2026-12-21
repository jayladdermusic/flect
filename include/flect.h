#pragma once
#include <cstddef>
#include <memory>
#include <vector>

namespace flect {
using Audio = std::vector<std::vector<float>>; // One buffer per channel.

enum class Slowdown { Smooth, Crisp };

struct Settings {
    double duration = 1.0; // Output length divided by input length.
    double semitones = 0.0;
    Slowdown slowdown = Slowdown::Smooth;
};

// Offline processing. Invalid input throws std::invalid_argument.
Audio render(const Audio& source, double sampleRate, Settings settings = {});

// PitchOnly and Live require duration 1. Live reduces monitoring delay.
enum class StreamMode { Standard, PitchOnly, Sustained, Live };
enum class Lookahead { Reduced, Original };

struct Frames {
    std::size_t consumed;
    std::size_t produced;
};

class Stream {
public:
    // Construct and destroy outside the callback. One audio thread per stream.
    Stream(double sampleRate, unsigned channels, Settings initial = {},
           StreamMode mode = StreamMode::Standard);
    // The four-argument constructor uses Reduced. Original keeps the
    // earlier stream's buffer length and attack detection horizon.
    // Live uses one fixed delay with either lookahead setting.
    Stream(double sampleRate, unsigned channels, Settings initial,
           StreamMode mode, Lookahead lookahead);
    ~Stream();
    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;

    // Input frames buffered before output starts. Also the delay at duration 1.
    std::size_t latency() const noexcept;
    // Invalid settings leave the current target unchanged.
    bool setSettings(Settings target) noexcept;
    // Discard all history and start at the last target without a ramp.
    void reset() noexcept;

    // Separate planar input and output buffers. Retry unconsumed input.
    Frames process(const float* const* input, std::size_t frames,
                   float* const* output, std::size_t capacity) noexcept;
    // Ends input. Repeat with positive capacity until zero, then reset to reuse.
    std::size_t drain(float* const* output, std::size_t capacity) noexcept;

private:
    struct State;
    std::unique_ptr<State> state;
};
}
