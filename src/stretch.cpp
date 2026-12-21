#include "analysis.h"

namespace flect {
using namespace detail;
namespace {
using BlockEnergy = std::array<double, 2>;

// A kick under a loud chord may lack a clear rise in total level.
// Check isolated treble peaks against the bass that follows them.
void findMaskedKicks(const Audio& source, double rate, Index block,
                     const std::vector<BlockEnergy>& energy, std::vector<Index>& marks) {
    const Index gap = 22*block;
    std::vector<Index> combined{0};
    combined.reserve(marks.size());
    size_t next = 1;
    for (Index i = 5; i+17 < Index(energy.size()); ++i) {
        double peak = energy[i][1];
        if (peak == 0) continue;
        bool strongest = true;
        for (Index j = i-5; j <= i+5; ++j)
            if (energy[j][1] > peak) { strongest = false; break; }
        if (!strongest) continue;
        double tail = 0;
        for (Index j = i+7; j < i+17; ++j) tail += energy[j][1];
        if (10*peak < 2.5*tail) continue;
        const Index at = steepestEdge(source, i*block, (i+1)*block);
        if (!isKick(source, at, rate, true)) continue;
        while (next < marks.size() && marks[next] < at-gap)
            combined.push_back(marks[next++]);
        if (at-combined.back() < gap) continue;
        if (next < marks.size() && marks[next] <= at+gap) {
            if (isKick(source, marks[next], rate)) continue;
            if (next+1 < marks.size() && marks[next+1] <= at+gap) continue;
            ++next;
        }
        combined.push_back(at);
    }
    combined.insert(combined.end(), marks.begin()+next, marks.end());
    marks.swap(combined);
}

// Detect sustained rises that span several milliseconds without a
// single sharp peak. Keep the existing drum markers and their spacing.
void findArticulations(const Audio& source, double rate, std::vector<Index>& marks,
                       const std::vector<BlockEnergy>& energy, Index block) {
    const Index n = energy.size();
    Buffer flux(n);
    for (Index i = 15; i+10 < n; ++i) {
        double past = 0, front = 0, body = 0;
        for (Index k = i-15; k < i-1; ++k) past += energy[k][1];
        for (Index k = i; k < i+5; ++k) front += energy[k][1];
        for (Index k = i+5; k < i+10; ++k) body += energy[k][1];
        const double rise = std::min(front, body)*2.8/(past+1e-10);
        if (rise > 2.7) flux[i] = rise;
    }
    std::vector<Index> extra;
    for (Index i = 15; i+10 < n; ++i) {
        if (flux[i] == 0) continue;
        const auto first = flux.begin()+std::max<Index>(0, i-35);
        const auto last = flux.begin()+std::min<Index>(n, i+36);
        if (std::max_element(first, last) != flux.begin()+i) continue;
        const Index at = i*block;
        const auto next = std::lower_bound(marks.begin(), marks.end(), at);
        if (next != marks.end() && *next-at < block*35) continue;
        const Index previous = *(next-1); // The first marker is always zero.
        if (at-previous < block*35) continue;
        // A shorter gap would trim the protected time around a kick.
        if (at-previous < rate*0.14 && isKick(source, previous, rate)) continue;
        if (next != marks.end() && *next-at < rate*0.07 && isKick(source, *next, rate)) continue;
        extra.push_back(at);
    }
    if (extra.empty()) return;
    const auto split = marks.size();
    marks.insert(marks.end(), extra.begin(), extra.end());
    std::inplace_merge(marks.begin(), marks.begin()+split, marks.end());
}

// Compare both the waveform and its first difference. A kick and a cymbal
// can start independently, even if one masks the other in the mix.
std::vector<Index> attacks(const Audio& source, double rate, bool extend, bool crisp) {
    const Index length = source[0].size();
    const int block = std::lround(0.001 * rate);
    std::vector<BlockEnergy> energy((length + block - 1) / block);
    for (const auto& channel : source) {
        double previous = 0;
        Index i = 0;
        for (auto& pair : energy) {
            const Index end = std::min(length, i+block);
            for (; i < end; ++i) {
                double sample = channel[i], change = sample - previous;
                previous = sample;
                pair[0] += sample * sample;
                pair[1] += change * change;
            }
        }
    }
    std::vector<Index> marks{0};
    constexpr double threshold = 2.85;
    double lastScore = 0;
    for (Index i = 1; i < Index(energy.size()); ++i) {
        double score = 0;
        for (int band = 0; band < 2; ++band) {
            double mean = 0, peak = 0;
            const Index begin = std::max<Index>(0, i-12);
            for (Index j = begin; j < i; ++j) {
                peak = std::max(peak, energy[j][band]);
                mean += energy[j][band];
            }
            mean /= i - begin;
            const double before = 0.30 * peak + 0.70 * mean;
            const double rise = energy[i][band] / (before+1e-12);
            if (rise < threshold) continue;
            // A repeating crest can straddle two analysis blocks. Compare
            // the energy across three blocks before treating it as a new hit.
            const Index stop = std::min<Index>(i+3, energy.size());
            double burst = 0, prior = 0;
            for (Index j = i; j < stop; ++j) burst += energy[j][band];
            for (Index j = std::max<Index>(0,i-24); j+2 < i; ++j)
                prior = std::max(prior, energy[j][band]+energy[j+1][band]+energy[j+2][band]);
            if (burst < 1.38*prior && energy[i][band] < 2.5*peak) continue;
            score = std::max(score, rise);
        }
        if (score < threshold) continue;
        if (marks.size() == 1 || i * block - marks.back() > rate * 0.022) {
            marks.push_back(i * block);
            lastScore = score;
        } else if (score > lastScore) {
            marks.back() = i * block;
            lastScore = score;
        }
    }
    for (size_t j = 1; j < marks.size(); ++j) {
        // The first rise can be a quiet lead-in. Anchor the fastest part
        // of a gradual attack, before aligning it to a single sample.
        const Index onset = marks[j] / block;
        const int band = energy[onset][1] > 0.02 * energy[onset][0] ? 1 : 0;
        Index focus = onset;
        double best = 0;
        for (Index k = onset; k <= onset+6 && k+1 < Index(energy.size()); ++k) {
            double increase = energy[k][band] + energy[k+1][band] - energy[k-1][band]
                            - energy[std::max<Index>(0,k-2)][band];
            increase *= 1.0 - 0.09*(k-onset);
            if (increase > best) {
                best = increase;
                focus = k;
            }
        }
        const Index first = focus * block, end = std::min(length, first + block);
        marks[j] = steepestEdge(source, first, end);
    }
    if (extend) findMaskedKicks(source, rate, block, energy, marks);
    if (crisp) findArticulations(source, rate, marks, energy, block);
    marks.push_back(length);
    return marks;
}

// Give both sides of each onset equal lengths in the two clocks.
// Only the interval between these protected portions pays the time change.
struct Timeline {
    std::vector<Index> marks;
    double ratio, guard;
    std::vector<bool> kicks;
    size_t next = 1;

    Index position(Index y) {
        while (next+1 < marks.size() && y > marks[next]*ratio) ++next;
        const double left = marks[next-1], right = marks[next];
        const double duration = (right-left)*ratio;
        const double cap = 0.18 * std::min(duration, right-left);
        const double pad = std::min(guard, cap);
        const bool kick = !kicks.empty() && kicks[next-1];
        const double after = kick ? std::min(2.0*guard,cap) : pad;
        const double t = y-left*ratio;
        if (t <= after && next > 1) return marks[next-1] + y - std::llround(left*ratio);
        if (t >= duration-pad && next+1 < marks.size()) return marks[next] + y - std::llround(right*ratio);
        // Let the offset fade locally. A hit at one end of a long phrase
        // should not move the rest of the notes.
        auto correction = [&](double distance, double hold) {
            const double fade = std::min(duration*0.5-hold, std::max(guard,hold)*std::max(3.0,2.0*ratio));
            double u = std::clamp((distance-hold)/fade, 0.0, 1.0);
            return hold * (1-1/ratio) * (1-u*u*(3-2*u));
        };
        return std::llround(y/ratio + (next>1 ? correction(t,after) : 0)
                                   - (next+1<marks.size() ? correction(duration-t,pad) : 0));
    }
};

// For equal-power bins this is the fraction of the band they occupy.
// A longer view saves bandwidth for steady notes but costs it for moving ones.
double occupiedBand(const Audio& source, int order, Index span) {
    Analysis view(source.size(), order);
    Buffer power(view.n/2+1);
    const Index count = std::min<Index>(24, Index(source[0].size()) / span);
    double total = 0, occupied = 0;
    for (Index i = 0; i < count; ++i) {
        const Index centre = (2*i+1)*source[0].size() / (2*count);
        view.measure(source, centre-view.n/2, power);
        double sum = 0;
        for (float value : power) {
            sum += std::sqrt(value);
            total += value;
        }
        occupied += sum*sum / power.size();
    }
    return total > 0 ? occupied / total : 1;
}

int chooseOrder(const Audio& source, int base) {
    int order = base;
    while (order < std::min(base+2, 17)) {
        const Index span = 2 << order;
        if (Index(source[0].size()) < 2*span) break;
        double shortBand = occupiedBand(source, order, span);
        double longBand = occupiedBand(source, order+1, span);
        if (longBand > 0.74 * shortBand) break;
        ++order;
    }
    return order;
}

// Take only the part of an attack that rises above its surroundings.
// The rest, including any notes playing through the hit, stays in the bed.
Audio placeAttacks(const Audio& source, const Timeline& line, int order, Audio& output) {
    Audio bed = source;
    const int n = 1 << order;
    Analysis view(source.size(), order);
    Buffer left(n), middle(n), right(n);
    for (int i = 0; i < n; ++i) {
        double edge = std::min(i, n-i) / (0.32*n);
        view.window[i] = 0.5 - 0.5 * std::cos(pi * std::min(1.0, edge));
    }
    const Index length = source[0].size(), target = output[0].size();
    for (size_t j = 0; j+1 < line.marks.size(); ++j) {
        const Index anchor = line.marks[j];
        if (j == 0 && line.marks[1] < n) continue;
        const Index start = anchor - 3*n/8;
        const Index destination = std::llround(anchor * line.ratio) - 3*n/8;
        view.measure(source, start-n, left);
        view.measure(source, start+n, right);
        view.measure(source, start, middle);
        for (int k = 0; k < n; ++k) {
            const double floor = std::max(1.8f * left[k], (j == 0 ? 1.8f : 0.28f) * right[k]);
            const float share = std::clamp(1.12 - floor/(middle[k]+1e-20), 0.0, 1.0);
            for (auto& s : view.spectra) {
                s.real[k] *= share;
                s.imag[k] *= share;
            }
        }
        // Taper adjacent bursts at their midpoint so a short gap cannot
        // cut a waveform abruptly or send it to two destinations.
        const Index leftEdge = j > 0 ? (line.marks[j-1]+anchor)/2 : -n;
        const Index rightEdge = j+2 < line.marks.size() ? (line.marks[j+1]+anchor)/2 : length+n;
        const int lo = std::max<Index>(0, std::max<Index>(0, leftEdge)-start);
        const int hi = std::min<Index>(n, std::min(length, rightEdge)-start);
        for (size_t c = 0; c < source.size(); ++c) {
            auto& s = view.spectra[c];
            view.transform.run(s, FFT_INVERSE);
            for (int i = lo; i < hi; ++i) {
                const Index edge = std::min(start+i-leftEdge, rightEdge-(start+i));
                const float taper = std::min(1.0f, 16.0f * edge / n);
                float burst = s.real[i] * view.window[i] * taper / n;
                bed[c][start+i] -= burst;
                if (destination+i >= 0 && destination+i < target)
                    output[c][destination+i] += burst;
            }
        }
    }
    return bed;
}

// Near each attack, compare the local energy on the two timelines.
// Short windows follow the click, longer ones follow the body of a kick.
// Share the gains across channels and taper them away from the attack.
void matchEdges(const Audio& source, Timeline& line, int order, Audio& output, bool bass) {
    const int n = 1 << order, half = n/2, step = n/4;
    Analysis view(source.size(), order);
    Buffer wanted(half+1), actual(half+1), gain(half+1);
    Audio pending(source.size(), Buffer(n));
    std::vector<double> reference(half+2), processed(half+2);
    const Index length = output[0].size();
    line.next = 1;
    for (Index y = -step; y < length+half; y += step) {
        Index x = line.position(y);
        // Compare an attack with the same part of its waveform even if
        // compression puts it close to the start or end of the file.
        double distance = line.guard * 3;
        for (size_t j : {line.next-1, line.next}) {
            if (j == 0 || j+1 == line.marks.size()) continue;
            const Index offset = y - std::llround(line.marks[j]*line.ratio);
            if (std::abs(offset) >= distance) continue;
            distance = std::abs(offset);
            if (distance <= half) x = line.marks[j]+offset;
        }
        double proximity = std::clamp(1.5 - distance/(2*line.guard), 0.0, 1.0);
        const double mix = bass ? 0.7*proximity : proximity;
        // Accumulate only the change in gain. Outside an attack the
        // earlier windows can finish without another pair of transforms.
        const int lo = std::max<Index>(0, half-y);
        const int hi = std::min<Index>(n, length+half-y);
        if (mix == 0) {
            for (size_t c = 0; c < source.size(); ++c) {
                for (int i = lo; i < std::min(step,hi); ++i) {
                    const Index pos = y-half+i;
                    output[c][pos] += pending[c][pos % n];
                    pending[c][pos % n] = 0;
                }
            }
            continue;
        }
        view.measure(source, x-half, wanted);
        view.measure(output, y-half, actual);
        for (int k = 0; k <= half; ++k) {
            reference[k+1] = reference[k] + wanted[k];
            processed[k+1] = processed[k] + actual[k];
        }
        for (int k = 0; k <= half; ++k) {
            const int radius = 2 + k/4;
            const int left = std::max(0,k-radius), right = std::min(half,k+radius)+1;
            const double ideal = reference[right]-reference[left]+1e-14;
            const double measured = processed[right]-processed[left]+1e-14;
            const double level = std::sqrt(ideal/measured);
            const double strength = bass ? std::clamp((20-k)/14.0, 0.0, 1.0)
                                         : std::clamp((k-2)/4.0, 0.0, 1.0);
            const double delta = std::clamp(level-1.0, -0.98, 1.4);
            gain[k] = mix * strength * delta * (delta < 0 ? 0.96 : 0.76);
        }
        for (size_t c = 0; c < source.size(); ++c) {
            auto& s = view.spectra[c];
            for (int k = 0; k < n; ++k) {
                float g = gain[std::min(k, n-k)];
                s.real[k] *= g;
                s.imag[k] *= g;
            }
            view.transform.run(s, FFT_INVERSE);
            // Four squared cosine windows sum to 1.5. Commit each sample
            // once the next analysis window can no longer read it.
            for (int i = lo; i < hi; ++i) {
                const Index pos = y-half+i;
                float& sum = pending[c][pos % n];
                sum += s.real[i] * view.window[i] / (1.5*n);
                if (i < step) {
                    output[c][pos] += sum;
                    sum = 0;
                }
            }
        }
    }
}

// The time map is already moving at the original rate near an onset.
// Bring the upper bands into phase with its waveform during that interval.
void alignEdge(Regions& regions, const Timeline& line, Index y, double binHz) {
    const size_t j = line.next;
    if (j+1 == line.marks.size() || line.kicks[j]) return;
    const double lead = std::min(line.guard, 0.18*(line.marks[j]-line.marks[j-1]));
    const double until = line.marks[j]*line.ratio-y;
    if (until >= lead) return;
    const double amount = std::min(1.0, 1.5*(1-until/lead));
    for (auto& r : regions) {
        const double mix = amount*std::clamp((r.centre*binHz-650)/950, 0.0, 1.0);
        if (mix == 1) r.rotation = 1;
        else if (mix > 0) r.rotation = std::polar(1.0, std::arg(r.rotation)*(1-mix));
    }
}

Audio changeLength(const Audio& source, double rate, double ratio, Index length, bool fixedPitch, Slowdown mode) {
    const double span = std::min<double>(rate * 0.17, source.front().size());
    const int base = std::clamp<int>(std::lround(std::log2(span)), 7, 15);
    // Keep the longer view only when it resolves steady partials.
    // A shorter one lets moving overtones stay together through vibrato.
    const int chosen = chooseOrder(source, base);
    const int order = chosen > base ? chosen : std::max(7,base-1);
    const int n = 1 << order, half = n/2;
    const int hop = std::max(1, int((1 << (base-6)) * std::min(1.0, ratio)));
    const bool extend = fixedPitch && ratio > 1 && base >= 10;
    const bool adaptive = extend && chosen == base && span >= 0.05*rate;
    const bool crisp = adaptive && mode == Slowdown::Crisp;
    Timeline timeline{attacks(source, rate, extend, crisp), ratio, rate * 0.012, {}};
    if (extend) {
        timeline.kicks.resize(timeline.marks.size());
        for (size_t j = 1; j+1 < timeline.marks.size(); ++j)
            timeline.kicks[j] = isKick(source, timeline.marks[j], rate);
    }
    Audio output(source.size(), Buffer(length));
    Audio input = placeAttacks(source, timeline, base-2, output);
    Analysis view(input.size(), order);
    // Four overlapping slices share each handoff between regions.
    const int radius = 2*hop;
    Buffer blend(2*radius), power(half+1), previousPower(half+1);
    for (int j = -radius; j < radius; ++j)
        blend[j+radius] = (0.25 + 0.25 * std::cos(pi * j / radius)) / (n * view.window[half+j]);
    std::optional<UpperWindow> upper;
    if (adaptive) upper.emplace(view, radius, rate);
    Regions previous, current;
    std::vector<int> boundaries(power.size());
    previous.reserve(half+1);
    current.reserve(half+1);
    Index lastX = 0;
    for (Index y = -hop; y < length + radius; y += hop) {
        const Index x = timeline.position(y);
        // Release the incoming phase before a kick. From the click through
        // the first bass cycles all frequencies then advance together.
        bool restart = false;
        double dry = 0;
        if (!timeline.kicks.empty() && timeline.kicks[timeline.next]) {
            const double until = timeline.marks[timeline.next]*ratio-y;
            const double gap = timeline.marks[timeline.next]-timeline.marks[timeline.next-1];
            const double lead = std::min(timeline.guard, 0.18*gap);
            dry = std::clamp(1.5 - until/lead*1.5, 0.0, 1.0);
            restart = dry >= 1.0 || until < hop;
        }
        view.measure(input, x-half, power);
        if (upper) upper->apply(view, power);
        float peakPower;
        vDSP_maxv(power.data(), 1, &peakPower, power.size());
        if (peakPower == 0) {
            previous.clear();
            continue;
        }
        partition(power, current, boundaries);
        if (!restart) transfer(previous, current, previousPower, power, tau * (hop - (x-lastX)) / n);
        if (extend && chosen == base && !restart) alignOvertones(current, rate/n);
        if (crisp && !restart) alignEdge(current, timeline, y, rate/n);
        for (const auto& region : current) {
            const float a = (1-dry)*region.rotation.real()+dry, b = (1-dry)*region.rotation.imag();
            for (auto& s : view.spectra) {
                for (int k = std::max(1, region.first); k < std::min(half, region.last); ++k) {
                    const double u = s.real[k], v = s.imag[k];
                    s.real[n-k] = s.real[k] = u*a - v*b;
                    s.imag[k] = u*b + v*a;
                    s.imag[n-k] = -s.imag[k];
                }
            }
        }
        const int lo = std::max<Index>(-radius, -y);
        const int hi = std::min<Index>(radius, length-y);
        for (size_t c = 0; c < input.size(); ++c) {
            auto& s = view.spectra[c];
            view.transform.run(s, FFT_INVERSE);
            for (int j = lo; j < hi; ++j)
                output[c][y+j] += s.real[half+j] * blend[radius+j];
        }
        previous.swap(current);
        previousPower.swap(power);
        lastX = x;
    }
    if (base >= 10 && timeline.marks.size() > 2) {
        if (chosen == base)
            matchEdges(source, timeline, base-3, output, true);
        matchEdges(source, timeline, base-5, output, false);
    }
    return output;
}

// Evaluate the intermediate waveform directly at the requested pitch.
// Narrow the passband before skipping samples on upward shifts.
Audio readAtPitch(const Audio& source, Index length, double step) {
    constexpr int phases = 2048;
    const double scale = std::max(1.0, step);
    const int radius = int(std::ceil(64 * scale));
    const int width = 2*radius;
    const double cutoff = 0.952 / scale;
    Buffer table((phases+1) * width);
    for (int p = 0; p <= phases; ++p) {
        float* row = table.data()+p*width;
        double sum = 0;
        for (int j = 0; j < width; ++j) {
            double t = (j-radius+1) - double(p)/phases;
            double a = pi * t / radius;
            double window = 0.35875 + 0.48829*std::cos(a) + 0.14128*std::cos(2*a) + 0.01168*std::cos(3*a);
            double tap = t == 0 ? cutoff : std::sin(pi*cutoff*t)/(pi*t);
            row[j] = window*tap;
            sum += row[j];
        }
        for (int j = 0; j < width; ++j) row[j] /= sum;
    }
    Audio output(source.size(), Buffer(length));
    for (Index i = 0; i < length; ++i) {
        double x = i * step;
        Index base = Index(x) - radius + 1;
        double phase = (x - Index(x)) * phases;
        int p = int(phase);
        float fraction = phase - p;
        int begin = std::max<Index>(0, -base);
        int end = std::min<Index>(width, Index(source[0].size())-base);
        if (end <= begin) continue;
        const float* taps = table.data()+p*width+begin;
        for (size_t c = 0; c < source.size(); ++c) {
            const float* samples = source[c].data() + (base+begin);
            float a, b;
            vDSP_dotpr(samples, 1, taps, 1, &a, end-begin);
            vDSP_dotpr(samples, 1, taps+width, 1, &b, end-begin);
            output[c][i] = a + fraction * (b-a);
        }
    }
    return output;
}
}

Audio render(const Audio& source, double rate, Settings settings) {
    if (source.empty() || source.size() > 2 || source[0].empty())
        throw std::invalid_argument("Expected nonempty mono or stereo audio");
    if (!(rate >= 8000 && rate <= 192000))
        throw std::invalid_argument("Expected a sample rate from 8000 to 192000 Hz");
    if (!(settings.duration >= 0.25 && settings.duration <= 4))
        throw std::invalid_argument("Duration multiplier must be between 0.25 and 4");
    if (!(std::abs(settings.semitones) <= 12))
        throw std::invalid_argument("Pitch shift must be between -12 and 12 semitones");
    bool silent = true;
    for (const auto& channel : source) {
        if (channel.size() != source[0].size()) throw std::invalid_argument("Channel lengths differ");
        for (float sample : channel) {
            if (!std::isfinite(sample)) throw std::invalid_argument("Non-finite audio sample");
            if (std::abs(sample) > 1e12f) throw std::invalid_argument("Audio level overflow");
            silent &= sample == 0;
        }
    }
    const double step = std::exp2(settings.semitones / 12);
    const double ratio = step * settings.duration;
    const Index length = std::max<Index>(1, std::llround(source[0].size() * settings.duration));
    if (settings.duration == 1 && settings.semitones == 0) return source;
    if (silent) return Audio(source.size(), Buffer(length));
    Audio result;
    if (std::abs(ratio-1) < 1e-14)
        result = readAtPitch(source, length, step);
    else if (step == 1)
        result = changeLength(source, rate, ratio, length, true, settings.slowdown);
    else
        result = readAtPitch(changeLength(source, rate, ratio, std::ceil(length*step), false, settings.slowdown), length, step);
    float peak = 0;
    for (const auto& channel : result) {
        float level;
        vDSP_maxmgv(channel.data(), 1, &level, channel.size());
        peak = std::max(peak, level);
    }
    if (!std::isfinite(peak)) throw std::runtime_error("Audio level overflow");
    if (peak > 1) {
        const float gain = std::nextafter(1.0f / peak, 0.0f);
        for (auto& channel : result)
            vDSP_vsmul(channel.data(), 1, &gain, channel.data(), 1, channel.size());
    }
    return result;
}
}
