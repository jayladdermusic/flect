#include "analysis.h"
#include "design.h"

namespace flect {
namespace {
using detail::tau;
bool valid(PadSettings s) {
    return s.attackMs >= 20 && s.attackMs <= 4000 && s.decaySeconds >= 1
        && s.decaySeconds <= 180 && detail::unit(s.motion) && detail::unit(s.spread);
}

struct Peak {
    double hz, amplitude, focus;
};

// Interpolate independent destinations so the spectrum can evolve indefinitely
// without periodically resetting either the pitch or the stereo image.
struct Drift {
    double from = 0, to = 0, position = 1;

    double advance(double step, detail::Random& random) {
        position += step;
        if (position >= 1) {
            position -= 1;
            from = to;
            to = random.bipolar();
        }
        return from + (to-from)*position*position*(3-2*position);
    }
};

constexpr int block = 64;
using Mix = std::array<detail::Output::Sample,block>;

struct Tone {
    double hz = 0, level = 0, amplitude = 0, focus = 0;
    double x = 1, y = 0, dx = 1, dy = 0;
    double speed = 0, width = 0, toneGain = 1;
    Drift colour, space, phase, air;
    double mid = 0, side = 0, cross = 0, shimmer = 0, wide = 0;

    void tune(double frequency, double rate) {
        hz = frequency;
        dx = std::cos(tau*hz/rate);
        dy = std::sin(tau*hz/rate);
        // Brief, bright peaks can ring for the entire hold.
        double high = std::max(0.,(hz-500)/1000);
        toneGain = .16 + .84/(1+high*high);
    }

    void start(Peak p, double rate, detail::Random& random) {
        *this = {};
        tune(p.hz,rate);
        level = p.amplitude;
        focus = p.focus;
        double initial = random.bipolar()*detail::pi;
        x = std::cos(initial);
        y = std::sin(initial);
        speed = .65 + .35*random.bipolar();
        width = random.bipolar()*std::min(1.,hz/160);
    }

    void add(Mix& mix, double seconds, double rise, double fall, double scale,
             double motion, double spread, detail::Random& random) {
        double goal = level*scale;
        amplitude += (goal-amplitude)*(goal > amplitude ? rise : fall);
        double step = seconds*speed*(.22+1.5*motion);
        double colourGain = toneGain*(1 + std::min(.65,hz/200)*motion*colour.advance(step,random));
        double angle = spread*(width+motion*space.advance(1.37*step,random));
        double turn = motion*phase.advance(step*(1+std::min(5.,hz/400)),random);
        double nextMid = amplitude*colourGain/std::sqrt(1+angle*angle+turn*turn);
        double nextSide = angle*nextMid;
        double nextCross = turn*nextMid;
        // Upper harmonics give even a single low resonance a changing colour.
        double nextShimmer = amplitude*std::max(0.,1-hz/400)*
            (.34+.33*motion*air.advance(.89*step,random));
        double dm = (nextMid-mid)/block, ds = (nextSide-side)/block;
        double dc = (nextCross-cross)/block, dh = (nextShimmer-shimmer)/block;
        double dw = (nextShimmer*spread-wide)/block;
        for (auto& sample : mix) {
            double m = mid*x+cross*y;
            double s = side*y;
            if (shimmer || dh) {
                double octave = 2*x*y;
                double fourth = 2*octave*(x*x-y*y);
                m += shimmer*(octave+.48*fourth);
                s += wide*(.7*(x*x-y*y)+.45*(1-2*octave*octave));
            }
            sample[0] += float(m+s);
            sample[1] += float(m-s);
            mid += dm;
            side += ds;
            cross += dc;
            shimmer += dh;
            wide += dw;
            double nx = x*dx-y*dy;
            y = y*dx+x*dy;
            x = nx;
        }
    }
};
}

struct Pad::State {
    double rate;
    unsigned channels;
    PadSettings target;
    detail::SpectralFrame analysis;
    Audio history;
    detail::Buffer power;
    detail::Output output;
    detail::Random random;
    std::array<Tone,96> tones{};
    std::array<Tone,16> fading{};
    Mix mix{};
    int pos = 0, cursor = block, remaining = 0;
    double ceiling = 0, scale = 1, motion, spread;

    static int order(double rate) { return std::lround(std::log2(rate*.17)); }

    State(double sr, unsigned count, PadSettings s)
        : rate(detail::designRate(sr,count,valid(s))), channels(count), target(s),
          analysis(1,order(rate),1 << order(rate)),
          history(count,detail::Buffer(2*analysis.n)), power(analysis.n/2),
          output(rate), motion(s.motion), spread(s.spread) {}

    void excite(Peak peak) {
        Tone* weakest = &tones.front();
        Tone* closest = nullptr;
        double distance = std::max(1.65*rate/analysis.n,.012*peak.hz);
        for (auto& t : tones) {
            double difference = std::abs(t.hz-peak.hz);
            if (t.hz && difference < distance) {
                closest = &t;
                distance = difference;
            }
            if (t.level < weakest->level) weakest = &t;
        }
        if (closest) {
            // Refine a broad attack with the narrower resonance that follows.
            if (peak.amplitude > closest->level ||
                (peak.focus > closest->focus+.06 && peak.amplitude > .4*closest->level)) {
                closest->tune(peak.hz,rate);
                closest->focus = peak.focus;
                // Two drifting peaks can converge on the same resonance.
                // Fade the duplicate before it beats against the new pitch.
                for (auto& t : tones) {
                    if (&t != closest && std::abs(t.hz-peak.hz) < .85*rate/analysis.n)
                        t.level = 0;
                }
            }
            closest->level = std::max(closest->level,peak.amplitude);
            return;
        }
        if (peak.amplitude <= 1.15*weakest->level) return;
        if (weakest->amplitude > 1e-7) {
            auto slot = std::find_if(fading.begin(),fading.end(),[](auto& t) { return !t.hz; });
            if (slot == fading.end()) return;
            *slot = *weakest;
            slot->level = 0;
        }
        weakest->start(peak,rate,random);
    }

    void capture() {
        int n = analysis.n;
        // Pack left and right into a single complex transform. Averaging the
        // mirrored bin powers cancels the cross term, including for anti-phase input.
        auto& spectrum = analysis.spectra[0];
        for (int i = 0; i < n; ++i) {
            double w = analysis.window[i];
            spectrum.real[i] = w*history[0][pos+i];
            spectrum.imag[i] = channels == 1 ? 0 : w*history[1][pos+i];
        }
        analysis.transform.run(spectrum,FFT_FORWARD);
        auto norm = [&](int k) {
            double x = spectrum.real[k], y = spectrum.imag[k];
            return x*x+y*y;
        };
        for (int k = 1; k < n/2; ++k)
            power[k] = .5*(norm(k)+norm(n-k));

        struct Bin { int index; double power; };
        std::array<Bin,64> peaks;
        int count = 0;
        auto quieter = [](Bin a, Bin b) { return a.power > b.power; };
        double energy = 0;
        int end = std::min(n/2-1,int(14000*n/rate));
        for (int k = std::max(2,int(28*n/rate)); k < end; ++k) {
            double a = power[k-1], b = power[k], c = power[k+1];
            energy += b;
            if (b < 1e-12 || a > b || c >= b) continue;
            if (count == int(peaks.size()) && b <= peaks[0].power) continue;
            if (count == int(peaks.size())) {
                std::pop_heap(peaks.begin(),peaks.end(),quieter);
                --count;
            }
            peaks[count++] = {k,b};
            std::push_heap(peaks.begin(),peaks.begin()+count,quieter);
        }
        double gain = 4./(n*std::sqrt(double(channels)));
        ceiling = std::max(ceiling,gain*std::sqrt(energy/1.5));
        std::sort_heap(peaks.begin(),peaks.begin()+count,quieter);
        for (int i = 0; i < count; ++i) {
            int k = peaks[i].index;
            double a = std::log(power[k-1]+1e-30), b = std::log(power[k]+1e-30);
            double c = std::log(power[k+1]+1e-30);
            double offset = .5*(a-c)/(a-2*b+c);
            double left = std::sqrt(power[k-1]/power[k]);
            double right = std::sqrt(power[k+1]/power[k]);
            double focus = std::clamp(2-left-right,0.,1.);
            // For an isolated sinusoid, the Hann sidelobe ratios give its
            // fractional bin. Broader peaks need the log-power estimate.
            double narrow = 2*(right-left)/(left+2+right);
            double blend = std::clamp((focus-.70)*10,0.,1.);
            double hz = (k+offset+blend*(narrow-offset))*rate/n;
            double amplitude = gain*std::exp(.5*(b-.25*(a-c)*offset))*(.22+.78*focus);
            if (amplitude > 1e-7) excite({hz,amplitude,focus});
        }
    }

    void synthesize() {
        mix = {};
        cursor = 0;
        if (!ceiling &&
            std::none_of(tones.begin(),tones.end(),[](auto& t) { return t.hz; }) &&
            std::none_of(fading.begin(),fading.end(),[](auto& t) { return t.hz; })) return;
        double seconds = block/rate;
        double release = target.freeze ? 1 : std::exp(-std::log(1000.)*seconds/target.decaySeconds);
        double rise = 1-std::exp(-3000*seconds/target.attackMs);
        double fall = 1-std::exp(-seconds/.035);
        motion += fall*(target.motion-motion);
        spread += fall*(target.spread-spread);
        if (motion < 1e-12) motion = 0;
        if (spread < 1e-12) spread = 0;
        double sum = 0;
        for (auto& t : tones) {
            t.level *= release;
            if (t.level < 1e-8) t.level = 0;
            sum += t.level*t.level;
        }
        ceiling *= release;
        if (ceiling < 1e-9) ceiling = 0;
        // A succession of different chords must not stack without limit.
        scale += fall*(.72*std::min(1.,ceiling/std::sqrt(sum+1e-24))-scale);
        for (auto& t : fading) {
            if (!t.hz) continue;
            t.add(mix,seconds,rise,.28,scale,motion,channels == 1 ? 0 : spread,random);
            if (t.amplitude < 1e-7) t = {};
        }
        for (auto& t : tones) {
            if (!t.hz) continue;
            if (!t.level && t.amplitude < 1e-7) { t = {}; continue; }
            t.add(mix,seconds,rise,fall,scale,motion,channels == 1 ? 0 : spread,random);
        }
    }
};

Pad::Pad(double rate, unsigned channels, PadSettings s)
    : state(std::make_unique<State>(rate,channels,s)) {}
Pad::~Pad() = default;

bool Pad::setSettings(PadSettings s) noexcept {
    if (!valid(s)) return false;
    state->target = s;
    return true;
}

void Pad::reset() noexcept {
    auto& s = *state;
    s.tones = {};
    s.fading = {};
    for (auto& channel : s.history) std::fill(channel.begin(),channel.end(),0);
    s.pos = s.remaining = 0;
    s.cursor = block;
    s.ceiling = 0;
    s.scale = 1;
    s.spread = s.target.spread;
    s.motion = s.target.motion;
    s.random = {};
    s.output.reset();
}

void Pad::process(const float* const* input, size_t frames, float* const* output) noexcept {
    auto& s = *state;
    int n = s.analysis.n;
    for (size_t i = 0; i < frames; ++i) {
        for (unsigned c = 0; c < s.channels; ++c) {
            float x = s.target.freeze ? 0 : input[c][i];
            s.history[c][s.pos] = s.history[c][s.pos+n] = x;
            if (x != 0) s.remaining = n;
        }
        s.pos = (s.pos+1)&(n-1);
        if (s.remaining) {
            if (s.pos%(n/4) == 0) s.capture();
            --s.remaining;
        }
        if (s.cursor == block) s.synthesize();
        auto sample = s.output.filter(s.mix[s.cursor++]);
        for (unsigned c = 0; c < s.channels; ++c) output[c][i] = sample[c];
    }
}
}
