#pragma once
#include "flect.h"
#include <Accelerate/Accelerate.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstdint>
#include <numbers>
#include <optional>
#include <stdexcept>

namespace flect {
namespace detail {
using Index = std::int64_t;
using Buffer = std::vector<float>;
using Rotation = std::complex<double>;
constexpr double pi = std::numbers::pi;
constexpr double tau = 2 * pi;

inline double clickEnergy(const Audio& source, Index at, Index ms) {
    double sum = 0;
    for (const auto& channel : source)
        for (Index i = at-ms; i < at+3*ms; ++i) {
            double d = channel[i] - channel[i-1];
            sum += d*d;
        }
    return sum;
}

struct Attack {
    bool kick = false;
    bool bassHeavy = false;
};

// Look for a short bright edge followed by a rise in bass energy. Measuring
// the two separately avoids treating every consonant as a kick.
inline Attack classifyAttack(const Audio& source, Index at, double rate, bool strict,
                             std::optional<double> savedClick = {}) {
    const Index ms = std::lround(0.001*rate);
    const Index start = at-24*ms, end = at+26*ms;
    if (start < 1 || end >= Index(source[0].size())) return {};
    const double click = savedClick ? *savedClick : clickEnergy(source,at,ms);
    double tail = 0, before = 0, low = 0, full = 0;
    const Index width = 2*ms;
    for (const auto& channel : source) {
        double moving = 0;
        for (Index i = start; i < end; ++i) {
            double sample = channel[i];
            moving += sample;
            if (i >= start+width) moving -= channel[i-width];
            double smooth = moving/width;
            if (i >= start+width && i < at-4*ms) before += smooth*smooth;
            if (i >= at+12*ms) {
                double d = sample-channel[i-1];
                tail += d*d;
                low += smooth*smooth;
                full += sample*sample;
            }
        }
    }
    const double share = strict ? 0.56 : 0.48;
    const double rise = strict ? 2.25 : 1.15;
    const bool kick = low > share*full && low > rise*before && click*14 > 4*2.7*tail;
    return {kick, low > 0.36*full};
}

inline bool isKick(const Audio& source, Index at, double rate, bool strict = false,
                   std::optional<double> savedClick = {}) {
    return classifyAttack(source,at,rate,strict,savedClick).kick;
}

inline Index steepestEdge(const Audio& source, Index first, Index end) {
    Index at = first;
    double best = 0;
    for (Index i = first; i < end; ++i) {
        double change = 0;
        for (const auto& channel : source)
            change += std::abs(channel[i] - channel[i-1]);
        if (change > best) {
            best = change;
            at = i;
        }
    }
    return at;
}

struct Spectrum {
    std::vector<double> real, imag;
    explicit Spectrum(int n) : real(n), imag(n) {}
};

struct Transform {
    int order;
    FFTSetupD setup;
    explicit Transform(int order) : order(order), setup(vDSP_create_fftsetupD(order, kFFTRadix2)) {
        if (!setup) throw std::bad_alloc();
    }
    ~Transform() { vDSP_destroy_fftsetupD(setup); }
    Transform(const Transform&) = delete;
    Transform& operator=(const Transform&) = delete;

    void run(Spectrum& data, FFTDirection direction) const {
        DSPDoubleSplitComplex z{data.real.data(), data.imag.data()};
        vDSP_fft_zipD(setup, &z, 1, order, direction);
    }
};

struct SpectralFrame {
    int n;
    Transform transform;
    std::vector<Spectrum> spectra;
    Buffer window;

    SpectralFrame(size_t channels, int order, int bins)
        : n(1 << order), transform(order), spectra(channels, Spectrum(bins)), window(n) {
        for (int i = 0; i < n; ++i) window[i] = 0.5 - 0.5 * std::cos(tau * i / n);
    }
};

struct Analysis : SpectralFrame {
    Analysis(size_t channels, int order) : SpectralFrame(channels, order, 1 << order) {}

    void measure(const Audio& source, Index start, Buffer& power) {
        const int lo = std::clamp<Index>(-start, 0, n);
        const int hi = std::clamp<Index>(Index(source[0].size())-start, 0, n);
        std::fill(power.begin(), power.end(), 0);
        for (size_t c = 0; c < source.size(); ++c) {
            auto& s = spectra[c];
            std::fill(s.real.begin(), s.real.end(), 0);
            std::fill(s.imag.begin(), s.imag.end(), 0);
            if (hi <= lo) continue;
            for (int i = lo; i < hi; ++i)
                s.real[i] = double(source[c][start+i]) * window[i];
            transform.run(s, FFT_FORWARD);
            for (size_t k = 0; k < power.size(); ++k)
                power[k] += s.real[k]*s.real[k] + s.imag[k]*s.imag[k];
        }
    }
};

// The rotation belongs to an energy distribution. Its centre may fall
// between bins and can move independently of the edges of its support.
struct Region {
    int first, last;
    double centre, power;
    Rotation rotation;
};
using Regions = std::vector<Region>;

// Record the valleys without a data-dependent branch for every bin.
// Sum each resulting interval in bin order to preserve its phase centre.
inline void partition(const Buffer& power, Regions& regions, std::vector<int>& boundaries) {
    int count = 0;
    for (int k = 1; k+1 < int(power.size()); ++k) {
        float left = power[k-1], value = power[k], right = power[k+1];
        boundaries[count] = k + (left > right);
        count += int(value < left) & int(value <= right);
    }
    boundaries[count++] = int(power.size());
    regions.clear();
    int start = 0;
    for (int i = 0; i < count; ++i) {
        int end = boundaries[i];
        double sum = 0, moment = 0;
        for (int k = start; k < end; ++k) {
            sum += power[k];
            moment += double(k) * power[k];
        }
        double centre = sum > 0 ? moment / sum : 0.5 * (start + end - 1);
        regions.push_back({start, end, centre, sum, 1.0});
        start = end;
    }
}

// A frequency f completes f * (output step - input step) extra cycles.
// Carry that difference through the shared energy of successive regions.
// Splits can inherit one correction, while a merger gets a circular vote.
inline void transfer(const Regions& old, Regions& now, const Buffer& prior, const Buffer& current,
              double radiansPerBin) {
    if (old.empty()) return;
    size_t first = 0;
    for (auto& region : now) {
        if (region.power < 1e-22) continue;
        while (old[first].last <= region.first) ++first;
        Rotation vote{};
        double inherited = 0;
        for (size_t j = first; j < old.size() && old[j].first < region.last; ++j) {
            const auto& from = old[j];
            if (from.power < 1e-22) continue;
            const int begin = std::max(region.first, from.first);
            const int end = std::min(region.last, from.last);
            double overlap = 0;
            for (int k = begin; k < end; ++k)
                overlap += std::sqrt(double(prior[k])*current[k]);
            const double affinity = overlap / std::sqrt(region.power * from.power);
            const double weight = overlap * affinity;
            vote += weight * from.rotation * std::polar(1.0, radiansPerBin * (region.centre + from.centre) * 0.5);
            inherited += weight;
        }
        // A sudden rise can contain a new attack. Keep the new energy
        // aligned with its source even if a faint tail preceded it.
        vote += std::max(0.0, region.power - 2.2 * inherited);
        const double magnitude = std::abs(vote);
        if (magnitude > 1e-25) region.rotation = vote / magnitude;
    }
}

// When a note has a clear fundamental, let nearby overtones share
// some of its phase correction. Leave unrelated notes independent.
inline void alignOvertones(Regions& regions, double binHz, double minPower = 0) {
    const Region* root = nullptr;
    for (const auto& r : regions) {
        const double hz = r.centre*binHz;
        if (hz > 540) break;
        if (hz >= 112 && r.power > 1e-20 && (!root || root->power < r.power))
            root = &r;
    }
    if (!root || root->power < minPower) return;
    // A single coincident partial cannot establish a harmonic series.
    double support = 0;
    for (const auto& r : regions) {
        double multiple = r.centre/root->centre;
        if (multiple < 1.8) continue;
        if (multiple > 12.2) break;
        double proximity = std::max(0.0,1.0-std::abs(multiple-std::round(multiple))/0.15);
        support += proximity * std::min(0.6, std::sqrt(r.power/root->power));
    }
    const double strength = 0.27*std::clamp((support-0.6)/0.45,0.0,1.0);
    if (strength == 0) return;
    Rotation target = root->rotation;
    int harmonic = 1;
    for (auto& r : regions) {
        double multiple = r.centre/root->centre;
        if (multiple < 1.7) continue;
        if (multiple > 25 || r.centre*binHz > 6100) break;
        int k = std::lround(multiple);
        double distance = std::abs(multiple-k);
        if (distance > 0.18) continue;
        while (harmonic < k) {
            target *= root->rotation;
            ++harmonic;
        }
        double mix = strength * (1-distance/0.18);
        Rotation z = r.rotation + mix*(target-r.rotation);
        r.rotation = z/std::abs(z);
    }
}

// A moving upper partial can span several pitches within the window
// needed for bass. Weight it with the cube of that window instead.
// The extra squared cosine is a symmetric five-bin sum in the spectrum.
struct UpperWindow {
    int first;
    Buffer mix;
    double scale;

    std::vector<double> narrow;

    UpperWindow(const SpectralFrame& view, int radius, double rate) : narrow(view.n/2+1) {
        const double binHz = rate/view.n;
        first = std::max(2, int(600/binHz));
        mix.resize(view.n/2+1);
        for (int k = first; k <= view.n/2; ++k)
            mix[k] = std::min(1.0, (k-first)*binHz/1200);

        // Compensate for the taper over the samples used in synthesis.
        double total = 0, tapered = 0;
        for (int j = -radius; j < radius; ++j) {
            double weight = 1 + std::cos(pi*j/radius);
            double window = view.window[view.n/2+j];
            total += weight;
            tapered += weight*window*window;
        }
        scale = total/tapered;
    }

    void apply(SpectralFrame& view, Buffer& power) {
        const int half = view.n/2;
        std::fill(power.begin()+first, power.end(), 0);
        for (auto& s : view.spectra) {
            for (auto* part : {&s.real, &s.imag}) {
                auto& row = *part;
                // Keep the five-bin convolution independent of its writes
                // so the compiler can process neighbouring bins together.
                for (int k = first; k <= half; ++k)
                    narrow[k] = 0.375*row[k] - 0.25*(row[k-1]+row[k+1])
                                              + 0.0625*(row[k-2]+row[k+2]);
                for (int k = first; k <= half; ++k) {
                    row[k] += mix[k]*(scale*narrow[k]-row[k]);
                    power[k] += row[k]*row[k];
                }
            }
        }
    }
};

}
}
