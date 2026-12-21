#include "flect.h"
#include "design.h"
#include <bit>

namespace flect {
namespace {
constexpr double pi = std::numbers::pi;

bool valid(GranularSettings s) {
    return s.sizeMs >= 15 && s.sizeMs <= 400 && s.density >= .5 && s.density <= 48
        && detail::unit(s.overlap) && s.positionMs >= 0 && s.positionMs <= 2000
        && s.sprayMs >= 0 && s.sprayMs <= 1000 && std::abs(s.semitones) <= 12
        && detail::unit(s.spread);
}

// Each grain keeps one playback speed. Select a low-pass table at birth.
struct Kernel {
    static constexpr int taps = 32, phases = 256, bands = 16;
    using Row = std::array<float,taps>;
    std::array<Row,(bands+1)*(phases+1)> table;

    Kernel() {
        for (int b = 0; b <= bands; ++b) {
            double cutoff = b ? .90 / (1.0 + double(b)/bands) : 1;
            for (int p = 0; p <= phases; ++p) {
                auto& row = table[b*(phases+1)+p];
                double sum = 0;
                for (int i = 0; i < taps; ++i) {
                    double x = pi*(i-taps/2+1-double(p)/phases);
                    double w = .42 + .5*std::cos(x/16) + .08*std::cos(x/8);
                    row[i] = w*(x == 0 ? cutoff : std::sin(x*cutoff)/x);
                    sum += row[i];
                }
                for (float& x : row) x /= sum;
            }
        }
    }

    float read(const float* x, int bank, double fraction) const {
        double phase = fraction*phases;
        int p = int(phase);
        auto& a = table[bank+p];
        auto& b = table[bank+p+1];
        float f = phase-p;
        float sum = 0;
        for (int i = 0; i < taps; ++i) sum += x[i]*(a[i]+f*(b[i]-a[i]));
        return sum;
    }
};

const Kernel& interpolationKernel() {
    static const Kernel kernel;
    return kernel;
}

bool valid(GrainStretchSettings s) {
    return s.duration >= .25 && s.duration <= 16 && std::abs(s.semitones) <= 12
        && s.sizeMs >= 2 && s.sizeMs <= 400
        && detail::unit(s.timingVariation) && detail::unit(s.positionVariation);
}

struct ClipGrain {
    double position = 0, step = 1;
    int bank = 0;

    // Reflect only at the clip boundaries. A long grain can span an entire
    // short clip, especially when pitching up during a deep slowdown.
    static std::int64_t mirror(std::int64_t index, std::int64_t frames) {
        if (frames == 1) return 0;
        auto period = 2*(frames-1);
        auto p = std::abs(index%period);
        return std::min(p,period-p);
    }

    float read(const Kernel& kernel, const float* clip, std::int64_t frames) const {
        auto k = std::int64_t(std::floor(position));
        if (step == 1) return clip[k >= 0 && k < frames ? k : mirror(k,frames)];
        auto first = k-Kernel::taps/2+1;
        if (first >= 0 && first+Kernel::taps <= frames)
            return kernel.read(clip+first,bank,position-k);
        float edge[Kernel::taps];
        for (int i = 0; i < Kernel::taps; ++i) edge[i] = clip[mirror(first+i,frames)];
        return kernel.read(edge,bank,position-k);
    }
};

struct ClipPlayer {
    GrainStretchSettings target, current;
    detail::Random random;
    detail::PeakGuard peaks;
    ClipGrain outgoing, incoming;
    double rate, origin = 0, duration = 0;
    size_t elapsed = 0, length = 0, pending = 0;
    int age = 0, hop = 0;

    explicit ClipPlayer(double sr) : peaks(std::lround(.001*sr)), rate(sr) { peaks.reset(); }

    void reset() {
        random = {};
        peaks.reset();
        duration = origin = 0;
        elapsed = length = pending = 0;
        age = hop = 0;
    }

    double cursor() const { return origin+elapsed/duration; }

    void tempo(size_t frames) {
        if (duration == target.duration || (duration && elapsed == length)) return;
        if (duration) origin = cursor();
        else current = target;
        duration = target.duration;
        elapsed = 0;
        length = size_t(std::max(1LL,std::llround((frames-origin)*duration)));
    }

    void launch(size_t frames) {
        // Anchor every grain to the clip clock. Variation can move a grain,
        // but never shifts the following beat or the end of the clip.
        double blend = 1-std::exp(-hop/(rate*.020));
        current.sizeMs += blend*(target.sizeMs-current.sizeMs);
        current.semitones += blend*(target.semitones-current.semitones);
        current.timingVariation += blend*(target.timingVariation-current.timingVariation);
        current.positionVariation += blend*(target.positionVariation-current.positionVariation);
        double step = std::exp2(current.semitones/12);
        if (std::abs(step-1) < 1e-7) step = 1;
        double spacing = current.sizeMs*.0005*rate*(1+.45*current.timingVariation*random.bipolar());
        // Keep several crossfades even when compressing a very short clip.
        double speed = 1/duration;
        double limit = frames/(4*std::max(step,speed));
        int nextHop = std::max(1,int(std::lround(std::min(spacing,limit))));
        double slip = speed-step;
        double jitter = .55*current.positionVariation*random.bipolar()*std::min(1.,4*std::abs(slip));
        double start = cursor() + nextHop*(slip+jitter);
        int bank = std::max(0,int(std::ceil((step-1)*Kernel::bands)))*(Kernel::phases+1);
        outgoing = hop ? incoming : ClipGrain{0,step,bank};
        incoming = {step == 1 ? std::round(start) : start,step,bank};
        hop = nextHop;
        age = 0;
    }

    detail::PeakGuard::Sample next(const Kernel& kernel, const float* const* clip,
                                   size_t frames, unsigned channels) {
        detail::PeakGuard::Sample mix{};
        if (elapsed < length) {
            if (age == hop) launch(frames);
            double t = double(age)/hop;
            float w = t*t*(3-2*t);
            for (unsigned c = 0; c < channels; ++c) {
                float a = outgoing.read(kernel,clip[c],frames);
                float b = incoming.read(kernel,clip[c],frames);
                mix[c] = a+w*(b-a);
            }
            outgoing.position += outgoing.step;
            incoming.position += incoming.step;
            ++elapsed;
            ++age;
        }
        return peaks.push(mix);
    }
};

struct Grain {
    double read, step, cosine, sine, rotation, delta;
    int left, bank;
    float pan[2], level;
};
}

struct Granular::State {
    double rate, smoothing;
    unsigned channels, mask;
    GranularSettings target, current;
    const Kernel& kernel = interpolationKernel();
    ClipPlayer player{rate};
    Audio history;
    detail::Output output;
    detail::Random random;
    std::array<Grain,32> grains;
    unsigned active = 0, head = 0, recorded = 0;
    double phase = 1, fill = .5;
    int join = 0;
    const int joinLength = std::lround(.004*rate);
    float last[2]{}, anchor[2]{};

    State(double sr, unsigned count, GranularSettings s)
        : rate(detail::designRate(sr,count,valid(s))), smoothing(1-std::exp(-1/(.02*rate))),
          channels(count), mask(std::bit_ceil(unsigned(4.5*rate))-1), target(s), current(s),
          history(count,std::vector<float>(mask+1+Kernel::taps)), output(rate) {}

    void record(const float* const* input, size_t i) {
        if (target.freeze) {
            join = joinLength;
            return;
        }
        for (unsigned c = 0; c < channels; ++c) {
            float x = input[c][i];
            if (join) {
                if (join == joinLength) anchor[c] = last[c];
                x += (anchor[c]-x)*(float(join)/joinLength);
            }
            last[c] = x;
            history[c][head] = x;
            if (head < Kernel::taps) history[c][head+mask+1] = x;
        }
        if (join) --join;
        head = (head+1)&mask;
        recorded = std::min(recorded+1, mask+1);
    }

    bool trigger(bool layer) {
        if (active == grains.size()) return false;
        double step = std::exp2(current.semitones/12);
        if (std::abs(step-1) < 1e-7) step = 1;
        int length = std::lround(current.sizeMs*.001*rate);
        int available = int(recorded) - Kernel::taps;
        if (available < length*step) {
            if (!target.freeze || available < 8*step) return false;
            length = int(available/step);
        }
        double scatter = .5*(random.bipolar()+1)*current.sprayMs;
        double delay = (current.positionMs + scatter)*.001*rate;
        double distance = std::min<double>(available,std::ceil(length*step)+std::round(delay));
        double pan = channels == 1 ? 0 : current.spread*random.bipolar();
        double angle = 2*pi/(length-1);
        int band = std::max(0,int(std::ceil((step-1)*Kernel::bands)));
        grains[active++] = {head+double(mask+1)-distance-Kernel::taps/2, step, 1, 0,
            std::cos(angle), std::sin(angle), length, band*(Kernel::phases+1),
            {float(std::sqrt(1-pan)),float(std::sqrt(1+pan))}, layer ? .68f : 1.f};
        return true;
    }

    detail::Output::Sample tick() {
        auto smooth = [this](double& value, double goal) {
            value += smoothing*(goal-value);
            if (std::abs(value-goal) < 1e-10) value = goal;
        };
        smooth(current.density,target.density);
        smooth(current.sizeMs,target.sizeMs);
        smooth(current.overlap,target.overlap);
        smooth(current.semitones,target.semitones);
        smooth(current.sprayMs,target.sprayMs);
        smooth(current.positionMs,target.positionMs);
        smooth(current.spread,target.spread);

        // Preserve the main pulse when size or overlap changes. The second
        // clock contributes four extra layers at full overlap, at any size.
        if (phase >= 1 && trigger(false)) phase -= 1;
        if (phase < 1) {
            phase += current.density/rate;
            if (fill >= 1 && trigger(true)) fill -= 1;
            if (fill < 1) fill += 4000*current.overlap/(current.sizeMs*rate);
        }
        detail::Output::Sample mix{};
        float energy = 0, weight = 0;
        for (unsigned j = 0; j < active;) {
            Grain& g = grains[j];
            float w = .5*g.level*(1-g.cosine);
            unsigned k = unsigned(g.read);
            for (unsigned c = 0; c < channels; ++c) {
                const float* buffer = history[c].data();
                float x = g.step == 1 ? buffer[k&mask] :
                    kernel.read(buffer+((k-Kernel::taps/2+1)&mask),g.bank,g.read-k);
                mix[c] += w*g.pan[c]*x;
            }
            energy += w*w;
            weight += w;
            g.read += g.step;
            double cosine = g.cosine*g.rotation-g.sine*g.delta;
            g.sine = g.sine*g.rotation+g.cosine*g.delta;
            g.cosine = cosine;
            if (--g.left == 0) g = grains[--active];
            else ++j;
        }
        // Aligned grains add coherently. Scattered grains add mostly in power.
        float aligned = std::max(0.,1-current.sprayMs/12-std::abs(current.semitones));
        float gain = .78f/std::sqrt(std::max(1.f,energy+aligned*(weight*weight-energy)));
        for (auto& x : mix) x *= gain;
        return output.filter(mix);
    }
};

Granular::Granular(double rate, unsigned channels, GranularSettings s)
    : state(std::make_unique<State>(rate,channels,s)) {}
Granular::~Granular() = default;

bool Granular::setStretchSettings(GrainStretchSettings s) noexcept {
    if (!valid(s)) return false;
    state->player.target = s;
    return true;
}

size_t Granular::stretch(const float* const* clip, size_t frames,
                         float* const* output, size_t capacity) noexcept {
    if (!frames || !capacity) return 0;
    auto& t = state->player;
    bool first = t.duration == 0;
    t.tempo(frames);
    auto next = [&] { return t.next(state->kernel,clip,frames,state->channels); };
    // Read ahead inside the clip so peak protection adds no leading silence.
    if (first) {
        const size_t delay = t.peaks.samples.size();
        t.pending = std::min(delay,t.length);
        for (size_t i = 0; i < delay; ++i) next();
    }
    size_t count = std::min(capacity,t.length-t.elapsed+t.pending);
    for (size_t i = 0; i < count; ++i) {
        if (t.elapsed == t.length) --t.pending;
        auto sample = next();
        for (unsigned c = 0; c < state->channels; ++c) output[c][i] = sample[c];
    }
    return count;
}

bool Granular::setSettings(GranularSettings s) noexcept {
    if (!valid(s)) return false;
    state->target = s;
    return true;
}

void Granular::reset() noexcept {
    auto& s = *state;
    s.player.reset();
    s.active = s.head = s.recorded = s.join = 0;
    s.last[0] = s.last[1] = 0;
    s.phase = 1;
    s.fill = .5;
    s.current = s.target;
    s.random = {};
    s.output.reset();
}

void Granular::process(const float* const* input, size_t frames, float* const* output) noexcept {
    auto& s = *state;
    for (size_t i = 0; i < frames; ++i) {
        s.record(input,i);
        auto y = s.tick();
        for (unsigned c = 0; c < s.channels; ++c) output[c][i] = y[c];
    }
}
}
