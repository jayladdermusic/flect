#include "analysis.h"
#include <bit>

namespace flect {
using namespace detail;
namespace {
bool valid(Settings s) {
    return s.duration >= 0.25 && s.duration <= 4 && std::abs(s.semitones) <= 12
        && (s.slowdown == Slowdown::Smooth || s.slowdown == Slowdown::Crisp);
}

// Interpolate between adjacent phases and cutoff frequencies. Keep
// the full passband at unity and narrow it as playback accelerates.
struct Interpolator {
    static constexpr int radius = 48, width = 2*radius, phases = 128, bands = 16;
    static constexpr int stride = width*(phases+1);
    Buffer table = Buffer((bands+1)*stride);

    Interpolator() {
        std::array<double,width> window;
        for (int p = 0; p <= phases; ++p) {
            for (int j = 0; j < width; ++j) {
                double a = pi*((j-radius+1)-double(p)/phases)/radius;
                window[j] = 0.35875+0.48829*cos(a)+0.14128*cos(2*a)+0.01168*cos(3*a);
            }
            for (int b = 0; b <= bands; ++b) {
                double cutoff = b == 0 ? 1.0 : 0.93 / (1.0 + double(b)/bands);
                float* row = table.data()+b*stride+p*width;
                double sum = 0;
                for (int j = 0; j < width; ++j) {
                    double t = (j-radius+1) - double(p)/phases;
                    row[j] = window[j] * (t == 0 ? cutoff : sin(pi*cutoff*t)/(pi*t));
                    sum += row[j];
                }
                for (int j = 0; j < width; ++j) row[j] /= sum;
            }
        }
    }

    float read(const float* centre, double fraction, double step) const {
        double phase = fraction*phases;
        int p = int(phase);
        double band = std::clamp((step-1)*bands, 0.0, double(bands));
        int b = std::min(int(band), bands-1);
        auto sample = [&](int bank) {
            const float* row = table.data()+bank*stride+p*width;
            float a, z;
            vDSP_dotpr(centre-radius+1, 1, row, 1, &a, width);
            vDSP_dotpr(centre-radius+1, 1, row+width, 1, &z, width);
            return a + float(phase-p)*(z-a);
        };
        float a = sample(b);
        return band == b ? a : a + float(band-b)*(sample(b+1)-a);
    }
};

// The two clocks advance together for each input sample. Pitch changes
// affect the intermediate clock only, including during a ramp.
struct Position {
    double output = 0, middle = 0;
    bool crisp = false;
    bool stretching = false;
};

struct Hit {
    Index x = 0;
    double y = 0;
    bool kick = false;
    bool sustained = false;
    double full = 0;
    double edgeGain = 1;
};

struct Energy {
    double full = 0, high = 0;
};

struct Detector {
    int ms;
    double rate;
    bool live = false;
    std::array<Energy, 64> history{};
    std::array<Hit, 32> hits{};
    size_t count = 0;
    double lastClick = 0;

    // A small attack can land on a ringing note. Look for a similar
    // 10 ms waveform before the edge, allowing for the note's period.
    // The detector already has 27 ms of future audio in Standard mode.
    bool continuesAcross(const Audio& audio, Index edge, double tolerance) const {
        const int stride = std::max(1, ms/8);
        for (int lag = 12*ms; lag <= 22*ms; lag += stride) {
            double difference = 0, power = 0;
            for (const auto& channel : audio) {
                for (int j = 2*ms; j < 12*ms; j += stride) {
                    const double a = channel[edge+j], b = channel[edge+j-lag];
                    difference += (a-b)*(a-b);
                    power += a*a + b*b;
                }
            }
            if (difference < tolerance*power) return true;
        }
        return false;
    }

    // Live splits strong edges after six blocks, once the four-millisecond
    // taper and smoothing kernel fit. Refine the hold when the bass arrives.
    void push(const Audio& audio, Index at, Index t, const std::vector<Position>& times) {
        const Index block = t/ms;
        auto& current = history[block%64];
        if (t%ms == 0) current = {};
        for (const auto& channel : audio) {
            double s = channel[at], d = s-channel[at-1];
            current.full += s*s;
            current.high += d*d;
        }
        const int lag = live ? 5 : 27;
        if (t%ms != ms-1 || block < lag) return;
        if (live && count) {
            auto& last = hits[(count-1)%hits.size()];
            if (block-last.x/ms == 27)
                last.kick = isKick(audio,at-(t-last.x),rate,false,lastClick);
        }
        Index i = block-lag;
        Index first = i*ms;
        if (count && first-hits[(count-1)%hits.size()].x < 21*ms) return;
        auto level = [&](int offset) { return history[(i+offset+64)%64]; };
        const Energy now = level(0);
        if (now.full < 1e-16) return;
        Energy past{}, peak{};
        for (int j = -12; j < 0; ++j) {
            Energy v = level(j);
            past.full += v.full;
            past.high += v.high;
            peak.full = std::max(peak.full, v.full);
            peak.high = std::max(peak.high, v.high);
        }
        auto rise = [](double energy, double sum, double maximum) {
            return energy/(0.30*maximum + 0.70*sum/12 + 1e-12);
        };
        double bright = rise(now.high,past.high,peak.high);
        double wide = rise(now.full,past.full,peak.full);
        bool crisp = times[first % times.size()].crisp;
        if (std::max(bright,wide) < (crisp ? 2.15 : 2.85) && now.high <= peak.high) return;
        // Steady bass crests can exceed the short average repeatedly.
        Energy prior{};
        for (int j = -24; j <= -3; ++j) {
            prior.full = std::max(prior.full, level(j).full+level(j+1).full+level(j+2).full);
            prior.high = std::max(prior.high, level(j).high+level(j+1).high+level(j+2).high);
        }
        if (now.full+level(1).full+level(2).full < 1.38*prior.full) wide = 0;
        if (now.high+level(1).high+level(2).high < 1.38*prior.high) bright = 0;
        bool strong = std::max(bright,wide) >= (crisp ? 2.15 : 2.85);
        if (!strong) {
            if (live || now.high < peak.high) return;
            double tail = 0;
            for (int j = 7; j < 17; ++j) tail += level(j).high;
            if (now.high*4 < tail) return;
        }
        const Index start = at-(t-first);
        const Index edge = steepestEdge(audio, start, start+ms);
        const Attack attack = live ? Attack{} : classifyAttack(audio,edge,rate,!strong);
        const bool kick = attack.kick;
        if (!strong && !kick) return;
        double high = now.high+level(1).high+level(2).high;
        double full = now.full+level(1).full+level(2).full;
        if (!kick && high < .004*full && std::max(bright,wide) < 6) return;
        // split() removes the click from the analysis ring before the
        // bass check. Only the most recent hit still needs classification.
        if (live) lastClick = clickEnergy(audio,edge,ms);
        Index x = first+edge-start;
        const auto& position = times[x % times.size()];
        const double body = std::clamp(1.0-3*peak.full/now.full,0.0,1.0);
        // Another instrument can mask part of a held note. Allow a weaker
        // match unless the bass or treble suggests a drum attack.
        const double tolerance = !attack.bassHeavy && high < 4*prior.high ? 0.68 : 0.55;
        const bool sustained = position.stretching && !kick && body <= 0.5
                            && high < 10*prior.high && continuesAcross(audio,edge,tolerance);
        const double gain = sustained
            ? std::clamp((high/(prior.high+1e-14)-1.25)/1.15,0.0,1.0) : 1.0;
        hits[count++ % hits.size()] = {x, position.middle, kick, sustained, sustained ? 0 : body, gain};
    }
};

// A peak holds the linked gain down for at least one millisecond.
// Average that gain over the same interval before playing the delayed
// sample. This gives each overload a full attack ramp before it arrives.
struct PeakGuard {
    using Sample = std::array<float, 2>;
    std::vector<Sample> samples;
    Buffer gains;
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

// The FFT needs half a window beyond its centre. Preserving a kick
// can move that centre forward by 24 ms times (1 - 1 / maximum ratio).
// The overlap and filter are in intermediate samples. The peak guard
// uses output samples, so only duration affects its input requirement.
int bufferLength(double rate, int half, int radius, int maxStride, int peakFrames, Lookahead lookahead) {
    int wing = radius+Interpolator::radius+2;
    if (lookahead == Lookahead::Original) {
        int analysis = std::max(half+int(std::ceil(rate*.034)),int(std::ceil(rate*.066)));
        return analysis + maxStride*(wing+peakFrames);
    }
    int advance = int(std::ceil(rate*.024*(1-1.0/maxStride)));
    // Leave the detector 28 blocks plus up to 12 ms before an onset.
    int analysis = std::max(half+advance,40*int(std::lround(.001*rate)));
    return analysis + maxStride*wing + (maxStride/2)*peakFrames;
}

// The real FFT packs pairs of consecutive samples.
int evenFrames(double frames) {
    return 2*std::lround(frames/2);
}

struct Ramp {
    double value, target, step = 0;
    int left = 0;

    void set(double next, int length) {
        if (target == next) return;
        target = next;
        step = (target-value)/length;
        left = length;
    }
    double tick() {
        if (left > 0) {
            --left;
            value = left ? value+step : target;
        }
        return value;
    }
};
}

struct Stream::State {
    double rate;
    PeakGuard peaks;
    const bool live, standard;
    // Number of input frames required from the analysis centre onward.
    const int future;
    // maxStride bounds input frames per intermediate sample.
    const int maxStride, hop, radius, delay, size, span;
    Audio source, mixed, bursts;
    Buffer taper;
    std::vector<Position> times;
    Detector detector;
    SpectralFrame view;
    UpperWindow upper;
    Buffer blend, power, prior;
    std::vector<int> boundaries;
    Regions regions, previous;
    Interpolator filter;
    Settings target;
    Ramp duration{}, pitch{};
    Index input, output, rendered, frame, analysisCursor, readCursor, lastX, end, lastSignal;
    double error, pitchError;
    bool ending, neutral;

    State(double rate, unsigned channels, Settings initial, StreamMode mode, int order, Lookahead lookahead)
        : rate(rate), peaks(std::lround(.001*rate)),
          live(mode == StreamMode::Live), standard(mode == StreamMode::Standard),
          future(live ? evenFrames(.0195*rate) : 1 << (order-1)),
          maxStride(live || mode == StreamMode::PitchOnly ? 2 : 8),
          hop(live ? evenFrames(.0018*rate) : 1 << (order-(mode == StreamMode::Sustained ? 7 : 5))),
          radius(2*hop),
          // A downward octave needs two input frames per intermediate frame.
          // At low sample rates the fixed interpolation radius can exceed the budget.
          delay(live ? std::max(int(std::lround(.030*rate)),
                                future+2*(radius+Interpolator::radius+2)+int(peaks.samples.size()))
                     : bufferLength(rate,1 << (order-1),radius,maxStride,int(peaks.samples.size()),lookahead)),
          // Live retains the past half-window even when it exceeds the delay.
          size(live ? 2*(1 << order) : std::bit_ceil(unsigned(2*delay+1))),
          span(live ? 16*hop : std::max(16*hop,256)),
          source(channels, Buffer(3*size)), mixed(channels, Buffer(2*span)),
          bursts(channels, Buffer(size)), taper(int(std::ceil(rate*.004))),
          times(size), detector{int(std::lround(.001*rate)),rate,live},
          view(channels,order,(1 << (order-1))+3), upper(view,radius,rate), blend(2*radius),
          power(view.n/2+1), prior(power.size()), boundaries(power.size()), target(initial) {
        if (live) {
            // Keep the long history but give recent cycles more weight.
            // UpperWindow applies its additional taper to the high band.
            const int half = view.n/2;
            for (int j = 0; j < half; ++j) {
                view.window[j] = std::pow(view.window[j],2.2);
                view.window[half+j] = j < future ? .5+.5*cos(pi*j/future) : 0;
            }
        }
        for (int j = -radius; j < radius; ++j)
            blend[j+radius] = (.25+.25*cos(pi*j/radius))/(view.n*view.window[view.n/2+j]);
        for (size_t j = 0; j < taper.size(); ++j)
            taper[j] = .5+.5*cos(pi*std::max(0.0,2.0*j/taper.size()-1));
        regions.reserve(power.size());
        previous.reserve(power.size());
        // Fold the real FFT's factor of two into the analysis window
        // after computing the synthesis and upper-band compensation.
        for (auto& weight : view.window) weight *= .5f;
        // Warm both transform directions before the first callback.
        analyze(0,true);
        for (auto& s : view.spectra) {
            DSPDoubleSplitComplex z{s.real.data(),s.imag.data()};
            vDSP_fft_zripD(view.transform.setup,&z,1,view.transform.order,FFT_INVERSE);
        }
        reset();
    }

    void reset() {
        for (auto& channel : source) std::fill(channel.begin(),channel.end(),0);
        for (auto& channel : mixed) std::fill(channel.begin(),channel.end(),0);
        detector = {detector.ms,rate,live};
        previous.clear();
        duration = {target.duration,target.duration};
        double step = std::exp2(target.semitones/12);
        pitch = {step,step};
        peaks.reset();
        input = output = rendered = analysisCursor = readCursor = lastX = end = 0;
        frame = -hop;
        lastSignal = -size;
        times[0] = {};
        error = pitchError = 0;
        ending = false;
        neutral = target.duration == 1 && target.semitones == 0;
    }

    const Position& time(Index x) const { return times[x & (size-1)]; }

    void push(const float* const* audio, size_t index) {
        int pos = input & (size-1);
        for (size_t c = 0; c < source.size(); ++c) {
            float s = audio ? audio[c][index] : 0;
            if (!(std::abs(s) <= 1e12f) || std::abs(s) < 1e-20f) s = 0;
            if (s != 0) lastSignal = input;
            auto& row = source[c];
            // Mirror both sides so every FFT window is contiguous.
            row[pos] = row[pos+size] = row[pos+2*size] = s;
        }
        auto& now = times[pos];
        now.crisp = target.slowdown == Slowdown::Crisp;
        if (!neutral) {
            size_t before = detector.count;
            detector.push(source, pos+size, input, times);
            if (before != detector.count) split(detector.hits[before%detector.hits.size()]);
        }
        double d = duration.tick();
        // Keep sub-frame duration changes across arbitrarily many blocks.
        double increment = d-error;
        double total = now.output+increment;
        error = (total-now.output)-increment;
        const double step = pitch.tick();
        now.stretching = standard && d > 1 && step == 1;
        double advance = d*step-pitchError;
        double middle = now.middle+advance;
        pitchError = (middle-now.middle)-advance;
        times[(pos+1)&(size-1)] = {total, middle};
        ++input;
    }

    // Split off the short, bright part of a hit before it enters the
    // analysis window. A rise out of silence also carries the low band.
    void split(const Hit& hit) {
        const int width = int(taper.size());
        if (hit.edgeGain == 0) return;
        const int r = std::max(1,int(rate*(hit.sustained ? .00010 : .00025)));
        for (size_t c = 0; c < source.size(); ++c) {
            auto& row = source[c];
            const float* centre = row.data()+size+(hit.x & (size-1));
            double sum = 0;
            for (int j = -width-r; j < -width+r; ++j) sum += centre[j];
            for (int j = -width; j < width; ++j) {
                sum += centre[j+r];
                int k = (hit.x+j)&(size-1);
                float low = sum/(2*r+1);
                bursts[c][k] = hit.edgeGain*(centre[j]-low*(1-hit.full))
                             * taper[std::min(width-1,std::abs(j))];
                sum -= centre[j-r];
            }
            for (int j = -width; j < width; ++j) {
                int k = (hit.x+j)&(size-1);
                row[k+size] = row[k+2*size] = row[k] -= bursts[c][k];
            }
        }
    }

    // Preserve the local sample spacing through each click. Fade the
    // displacement back to the nominal clock between successive hits.
    Index map(double x, double ratio, double& dry, bool crisp) const {
        const Hit *left = nullptr, *right = nullptr;
        for (unsigned j = 0; j < std::min<size_t>(detector.count,detector.hits.size()); ++j) {
            const Hit& hit = detector.hits[j];
            if (hit.x <= x) {
                if (!left || left->x < hit.x) left = &hit;
            } else if (!right || right->x > hit.x) right = &hit;
        }
        const Hit* hit = !left || (right && right->x-x < x-left->x) ? right : left;
        if (!hit) return std::llround(x);
        double offset = frame-std::round(hit->y);
        double guard = rate*(hit->kick && offset >= 0 ? .024 : crisp ? .012 : .009);
        double reach = rate*.06;
        if (left && right) reach = std::min(reach,.5*(right->x-left->x));
        guard = std::min(guard,reach*.45);
        double hold = guard*std::min(1.0,ratio);
        double u = std::clamp((std::abs(offset)-hold)/(reach*ratio-hold),0.0,1.0);
        double correction = hit->x+offset-x;
        double limit = guard*std::abs(1-1/ratio)*std::min(1.0,ratio);
        if (std::abs(offset) > hold)
            correction = std::clamp(correction,-limit,limit)*(1-u*u*(3-2*u));
        // Resetting phase here can briefly cancel a sustained note.
        if (!hit->sustained) dry = std::clamp(2.0-std::abs(offset)/hold*2,0.0,1.0);
        return std::llround(x+correction);
    }

    // Restore each burst once, when its output hop is complete.
    void restore(Index first) {
        int width = int(taper.size());
        for (unsigned j = 0; j < std::min<size_t>(detector.count,detector.hits.size()); ++j) {
            const Hit& hit = detector.hits[j];
            if (hit.edgeGain == 0) continue;
            Index at = std::llround(hit.y);
            Index stop = std::min(first+hop,at+width);
            for (Index y = std::max(first,at-width); y < stop; ++y) {
                int pos = (y+span)%span;
                for (size_t c = 0; c < mixed.size(); ++c) {
                    auto& row = mixed[c];
                    row[pos] += bursts[c][(hit.x+y-at)&(size-1)];
                    row[pos+span] = row[pos];
                }
            }
        }
    }

    // vDSP packs the even and odd samples into the two input arrays,
    // doubles the forward spectrum and stores Nyquist in the DC pair.
    void analyze(int start, bool narrow) {
        const int half = view.n/2;
        const int pairs = (half+future)/2;
        for (size_t c = 0; c < source.size(); ++c) {
            auto& s = view.spectra[c];
            const float* samples = source[c].data()+start;
            for (int k = 0; k < pairs; ++k) {
                s.real[k] = double(samples[2*k])*view.window[2*k];
                s.imag[k] = double(samples[2*k+1])*view.window[2*k+1];
            }
            std::fill(s.real.begin()+pairs,s.real.begin()+half,0);
            std::fill(s.imag.begin()+pairs,s.imag.begin()+half,0);
            DSPDoubleSplitComplex z{s.real.data(),s.imag.data()};
            vDSP_fft_zripD(view.transform.setup,&z,1,view.transform.order,FFT_FORWARD);
            s.real[half] = s.imag[0];
            s.imag[0] = s.imag[half] = 0;
            // UpperWindow reads the two neighbours beyond Nyquist.
            for (int k = 1; k <= 2; ++k) {
                s.real[half+k] = s.real[half-k];
                s.imag[half+k] = -s.imag[half-k];
            }
            int bins = narrow ? upper.first : half+1;
            for (int k = 0; k < bins; ++k) {
                double v = s.real[k]*s.real[k]+s.imag[k]*s.imag[k];
                power[k] = (c ? power[k] : 0)+v;
            }
        }
        if (narrow) upper.apply(view,power);
    }

    template<int Channels>
    void rotate(double dry) {
        for (const auto& region : regions) {
            double a = region.rotation.real()*(1-dry)+dry;
            double b = region.rotation.imag()*(1-dry);
            for (int k = std::max(1,region.first); k < std::min(view.n/2,region.last); ++k) {
                for (int c = 0; c < Channels; ++c) {
                    auto& s = view.spectra[c];
                    double u = s.real[k], v = s.imag[k];
                    s.real[k] = u*a-v*b;
                    s.imag[k] = u*b+v*a;
                }
            }
        }
    }

    void synthesize() {
        while (time(analysisCursor+1).middle <= frame) ++analysisCursor;
        const auto& now = time(analysisCursor);
        double ratio = time(analysisCursor+1).middle-now.middle;
        double centre = analysisCursor + (frame-now.middle)/ratio;
        double dry = 0;
        int half = view.n/2;
        // A rapid ramp can cross a hit at a different ratio from its
        // onset. Never read beyond the newest complete analysis window.
        Index x = std::min(map(centre,ratio,dry,now.crisp),input-future);
        // A split can leave a low-band tail in an otherwise silent window.
        if (x-half > lastSignal+Index(taper.size())) {
            previous.clear();
            return;
        }
        int start = size+(x & (size-1))-half;
        analyze(start,dry < 1);
        float peak;
        vDSP_maxv(power.data(),1,&peak,power.size());
        if (peak == 0) {
            previous.clear();
            return;
        }
        partition(power,regions,boundaries);
        if (dry < 1) {
            transfer(previous,regions,prior,power,tau*(hop-(x-lastX))/view.n);
            // Reject faint sidelobes as candidate fundamentals in the
            // asymmetric window, especially for isolated high notes.
            alignOvertones(regions,rate/view.n,live ? .01*peak : 0);
            if (source.size() == 2) rotate<2>(dry);
            else rotate<1>(dry);
        }
        for (size_t c = 0; c < mixed.size(); ++c) {
            auto& s = view.spectra[c];
            s.imag[0] = s.real[half];
            DSPDoubleSplitComplex z{s.real.data(),s.imag.data()};
            vDSP_fft_zripD(view.transform.setup,&z,1,view.transform.order,FFT_INVERSE);
            auto& row = mixed[c];
            int pos = (frame-radius+span)%span;
            for (int j = -radius; j < radius; j += 2) {
                int k = (half+j)/2;
                float even = s.real[k]*blend[j+radius];
                float odd = s.imag[k]*blend[j+radius+1];
                row[pos+span] = row[pos] += even;
                row[pos+span+1] = row[pos+1] += odd;
                pos += 2;
                if (pos == span) pos = 0;
            }
        }
        previous.swap(regions);
        prior.swap(power);
        lastX = x;
    }

    // Each frame completes [frame-radius, frame-radius+hop).
    void prepareFrame() {
        // The ring length is a multiple of the hop. Each new hop is contiguous.
        int pos = (frame+radius-hop)%span;
        for (auto& row : mixed) {
            std::fill_n(row.data()+pos,hop,0);
            std::fill_n(row.data()+pos+span,hop,0);
        }
        synthesize();
        restore(frame-radius);
        frame += hop;
    }

    // Neutral playback bypasses synthesis. Seed just the overlapping
    // slices at the transition, even after hours of unprocessed input.
    void leaveBypass() {
        neutral = false;
        if (rendered == 0) return;
        readCursor = rendered-1;
        frame = (rendered/hop-1)*hop;
        while (frame < rendered+Interpolator::radius+radius) {
            analysisCursor = std::max<Index>(frame,0);
            for (size_t c = 0; c < source.size(); ++c) {
                for (int j = -radius; j < radius; ++j) {
                    int k = (frame+j+span)%span;
                    mixed[c][k] += source[c][(frame+j)&(size-1)] * blend[j+radius]
                                   * (2*view.n) * view.window[view.n/2+j];
                    mixed[c][k+span] = mixed[c][k];
                }
            }
            frame += hop;
        }
    }

    PeakGuard::Sample renderSample() {
        if (neutral) {
            PeakGuard::Sample value{};
            for (size_t c = 0; c < source.size(); ++c)
                value[c] = source[c][rendered & (size-1)];
            ++rendered;
            return peaks.push(value);
        }
        while (time(readCursor+1).output <= rendered) ++readCursor;
        const auto& a = time(readCursor);
        const auto& b = time(readCursor+1);
        double step = (b.middle-a.middle)/(b.output-a.output);
        double y = a.middle+(rendered-a.output)*step;
        Index base = Index(y);
        while (frame <= base+Interpolator::radius+radius) prepareFrame();
        int centre = base%span;
        if (centre < Interpolator::radius) centre += span;
        PeakGuard::Sample result{};
        for (size_t c = 0; c < source.size(); ++c) {
            if (step == 1 && y == base) result[c] = mixed[c][centre];
            else result[c] = filter.read(mixed[c].data()+centre,y-base,step);
        }
        ++rendered;
        return peaks.push(result);
    }

    void emit(float* const* audio, size_t index) {
        while (rendered < Index(peaks.samples.size())) renderSample();
        auto sample = renderSample();
        for (size_t c = 0; c < source.size(); ++c) audio[c][index] = sample[c];
        ++output;
    }

    Frames run(const float* const* in, size_t frames, float* const* out, size_t capacity) {
        Frames done{};
        while (done.produced < capacity) {
            if (ending && output >= end) break;
            if (input > delay && output < std::llround(time(input-delay).output)) {
                emit(out,done.produced++);
            } else {
                if (!ending && done.consumed == frames) break;
                push(in,ending ? 0 : done.consumed++);
                // Spread the first transforms over the lookahead period.
                if (!neutral && frame <= radius && input >= delay-(radius-frame)/maxStride)
                    prepareFrame();
            }
        }
        return done;
    }
};

Stream::Stream(double rate, unsigned channels, Settings initial, StreamMode mode)
    : Stream(rate,channels,initial,mode,Lookahead::Reduced) {}

Stream::Stream(double rate, unsigned channels, Settings initial, StreamMode mode, Lookahead lookahead) {
    if (lookahead != Lookahead::Reduced && lookahead != Lookahead::Original)
        throw std::invalid_argument("Invalid Flect lookahead");
    if (mode != StreamMode::PitchOnly && mode != StreamMode::Standard && mode != StreamMode::Sustained
        && mode != StreamMode::Live)
        throw std::invalid_argument("Invalid Flect stream mode");
    if (!(rate >= 8000 && rate <= 192000) || channels < 1 || channels > 2 || !valid(initial))
        throw std::invalid_argument("Invalid Flect stream configuration");
    if (mode == StreamMode::Live && initial.duration != 1)
        throw std::invalid_argument("Live requires duration 1");
    if (mode == StreamMode::PitchOnly && initial.duration != 1)
        throw std::invalid_argument("PitchOnly requires duration 1");
    int order = std::lround(std::log2(rate*.085));
    if (mode == StreamMode::Sustained) order += 3;
    state = std::make_unique<State>(rate,channels,initial,mode,order,lookahead);
}
Stream::~Stream() = default;
std::size_t Stream::latency() const noexcept { return state->delay; }
void Stream::reset() noexcept { state->reset(); }

bool Stream::setSettings(Settings next) noexcept {
    if (!valid(next) || state->ending || (state->maxStride == 2 && next.duration != 1)) return false;
    auto& s = *state;
    s.target = next;
    int ramp = std::lround(.02*s.rate);
    s.duration.set(next.duration,ramp);
    s.pitch.set(std::exp2(next.semitones/12),ramp);
    if (s.neutral && (next.duration != 1 || next.semitones != 0)) s.leaveBypass();
    return true;
}

Frames Stream::process(const float* const* in, size_t frames, float* const* out, size_t capacity) noexcept {
    if (state->ending) return {};
    return state->run(in,frames,out,capacity);
}

std::size_t Stream::drain(float* const* out, size_t capacity) noexcept {
    auto& s = *state;
    if (!s.ending) {
        s.ending = true;
        s.end = s.input ? std::max<Index>(1,std::llround(s.time(s.input).output)) : 0;
    }
    return s.run(nullptr,0,out,capacity).produced;
}
}
