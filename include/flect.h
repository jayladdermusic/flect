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

// Granular::stretch plays a complete clip at an independent tempo and pitch.
struct GrainStretchSettings {
    double duration = 1;            // 0.25 to 16 times the original length
    double semitones = 0;           // -12 to 12
    double sizeMs = 80;             // 2 to 400
    double timingVariation = 0.2;   // 0 to 1
    double positionVariation = 0.1; // 0 to 1
};

// Granular::process and Pad::process return one frame per input frame.
// Pass silence to play out a tail. Freeze retains the captured material.
struct GranularSettings {
    double sizeMs = 120;       // 15 to 400
    double density = 6;        // 0.5 to 48 triggers per second
    double overlap = 0.25;     // 0 to 1 adds up to four concurrent grains
    double positionMs = 0;     // 0 to 2000 before the write head
    double sprayMs = 80;       // 0 to 1000 of additional random delay
    double semitones = 0;      // -12 to 12
    double spread = 0.6;       // 0 to 1
    bool freeze = false;
};

struct PadSettings {
    double attackMs = 350;     // 20 to 4000
    double decaySeconds = 30;  // 1 to 180 for a 60 dB drop
    double motion = 0.5;       // 0 to 1
    double spread = 0.8;       // 0 to 1
    bool freeze = false;
};

class Granular {
public:
    Granular(double sampleRate, unsigned channels, GranularSettings initial = {});
    ~Granular();

    // Change settings between blocks. Invalid targets leave playback unchanged.
    bool setStretchSettings(GrainStretchSettings target) noexcept;
    // Pass the same complete clip on every call. Returns frames written,
    // or zero at the end. Reset before switching clips.
    std::size_t stretch(const float* const* clip, std::size_t frames,
                        float* const* output, std::size_t capacity) noexcept;

    bool setSettings(GranularSettings target) noexcept;
    void reset() noexcept;
    void process(const float* const* input, std::size_t frames, float* const* output) noexcept;

private:
    struct State;
    std::unique_ptr<State> state;
};

class Pad {
public:
    Pad(double sampleRate, unsigned channels, PadSettings initial = {});
    ~Pad();
    bool setSettings(PadSettings target) noexcept;
    void reset() noexcept;
    void process(const float* const* input, std::size_t frames, float* const* output) noexcept;

private:
    struct State;
    std::unique_ptr<State> state;
};
}
