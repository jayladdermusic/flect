#include "flect.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <iostream>
#include <numbers>
#include <random>
#include <stdexcept>
#include <string_view>

namespace {
using flect::Audio;
constexpr double tau = 2*std::numbers::pi;

void require(bool passed, const char* message) {
    if (!passed) throw std::runtime_error(message);
}

bool streaming = false;

Audio renderAudio(const Audio& source, int rate, flect::Settings settings = {},
                  flect::StreamMode mode = flect::StreamMode::Standard) {
    if (!streaming) return flect::render(source,rate,settings);
    flect::Stream stream(rate,source.size(),settings,mode);
    const size_t total = std::max<long long>(1,std::llround(source[0].size()*settings.duration));
    Audio result(source.size(),std::vector<float>(total+512));
    size_t read = 0, written = 0;
    for (size_t block = 0; ; ++block) {
        const float* in[2];
        float* out[2];
        for (size_t c = 0; c < source.size(); ++c) {
            in[c] = source[c].data()+read;
            out[c] = result[c].data()+written;
        }
        size_t capacity = 1+block*71%512;
        if (read < source[0].size()) {
            size_t frames = std::min(source[0].size()-read,1+block*23%379);
            auto count = stream.process(in,frames,out,capacity);
            require(count.consumed <= frames && count.produced <= capacity, "Buffer overrun");
            require(count.consumed || count.produced, "Stalled stream");
            read += count.consumed;
            written += count.produced;
        } else {
            auto n = stream.drain(out,capacity);
            if (!n) break;
            written += n;
        }
        require(written <= total, "Long stream");
    }
    require(written == total, "Short stream");
    for (auto& channel : result) channel.resize(written);
    return result;
}

void live(flect::StreamMode mode) {
    constexpr size_t block = 113;
    flect::Stream stream(48000,1,{},mode);
    require(!stream.setSettings({.8,0}), "Fixed-rate stream accepted a duration change");
    std::array<float,block> samples{}, result{};
    const float* in = samples.data();
    float* out = result.data();
    for (int pass = 0; pass < 2; ++pass) {
        size_t input = 0, output = 0;
        for (int j = 0; j < 800; ++j) {
            if (pass == 0) {
                // Let the neutral input wrap the ring before the first pitch change.
                if (j >= 200 && j%100 == 0) stream.setSettings({1,j%200 ? -7. : 5.});
                for (size_t i = 0; i < block; ++i)
                    samples[i] = .3*std::sin((input+i)*tau*330/48000);
            }
            auto n = stream.process(&in,block,&out,block);
            input += n.consumed;
            output += n.produced;
            require(n.consumed == block && output == input-std::min(input,stream.latency()),
                    "Live clock drifted");
            for (size_t i = 0; i < n.produced; ++i) {
                require(pass ? result[i] == 0 : std::abs(result[i]) <= 1, "Invalid live sample");
                if (!pass && j == 200) {
                    double expected = .3*std::sin((output-n.produced+i)*tau*330/48000);
                    require(std::abs(result[i]-expected) < .001, "Gap leaving neutral playback");
                }
            }
        }
        while (auto n = stream.drain(&out,block)) output += n;
        require(output == input, "Live tail lost");
        stream.reset();
        samples.fill(0);
    }
}

double amplitude(const std::vector<float>& audio, double hz, double rate) {
    std::complex<double> sum{};
    const size_t trim = audio.size()/5;
    for (size_t i = trim; i < audio.size()-trim; ++i)
        sum += double(audio[i]) * std::polar(1.0, -tau * hz * i / rate);
    return 2 * std::abs(sum) / (audio.size()-2*trim);
}

void monitor() {
    constexpr int rate = 48000;
    const auto mode = flect::StreamMode::Live;
    flect::Stream stream(rate,1,{1,4},mode);
    require(stream.latency() == 1440, "Unexpected monitoring delay");
    // Run an impulse through single-frame callbacks, including startup.
    // The sample peak should reach the host at the reported delay.
    constexpr int hit = 17323;
    float sample = 0, result = 0;
    const float* in = &sample;
    float* out = &result;
    size_t peakAt = 0;
    float peak = 0;
    for (size_t t = 0; t < rate; ++t) {
        sample = t == hit ? .7f : 0;
        auto n = stream.process(&in,1,&out,1);
        require(n.consumed == 1 && n.produced == (t >= stream.latency()), "Incorrect startup");
        if (!n.produced) continue;
        auto distance = std::abs(int(t)-int(stream.latency())-hit);
        if (std::abs(result) > peak) {
            peakAt = t;
            peak = std::abs(result);
        }
        if (distance > 96) require(std::abs(result) < .0001f, "Echo around live attack");
    }
    require(peakAt == hit+stream.latency() && peak > .4f, "Displaced live attack");
    // A weak sidelobe must not pull a sustained upper note off pitch.
    Audio tone(2, std::vector<float>(rate));
    for (int i = 0; i < rate; ++i) {
        tone[0][i] = .2*std::sin(tau*1003*i/rate);
        tone[1][i] = -tone[0][i];
    }
    auto shifted = renderAudio(tone,rate,{1,-4},mode);
    require(amplitude(shifted[0],1003*std::exp2(-4./12),rate) > .19, "Live pitch drift");
    for (int i = 0; i < rate; ++i)
        require(std::abs(shifted[0][i]+shifted[1][i]) < 1e-6, "Live stereo cancellation lost");
}

void notes() {
    constexpr int rate = 48000;
    Audio source(2, std::vector<float>(3 * rate));
    for (size_t i = 0; i < source[0].size(); ++i) {
        double angle = tau*i/rate;
        source[0][i] = 0.2 * (std::sin(220*angle) + std::sin(226*angle));
        source[1][i] = -source[0][i];
    }
    require(renderAudio(source, rate) == source, "Neutral render changed samples");
    const auto out = renderAudio(source, rate, {1.5, 4}, flect::StreamMode::Sustained);
    require(out.size() == 2 && out[0].size() == 216000, "Wrong duration or channel count");
    for (size_t i = 0; i < out[0].size(); ++i)
        require(std::abs(out[0][i]+out[1][i]) < 1e-6, "Lost stereo cancellation");
    for (double hz : {220, 226}) {
        auto level = amplitude(out[0], hz*std::exp2(4.0/12), rate);
        std::cout << hz << " Hz shifted up four semitones, amplitude " << level << '\n';
        require(std::abs(level-0.2) < 0.012, "Lost a shifted note");
    }
}

void vibrato(int harmonic, flect::Slowdown mode) {
    // All harmonics have a fixed level. Follow a moving overtone to
    // detect rapid level fluctuations that average pitch tests miss.
    constexpr int rate = 48000, window = 1920;
    auto frequency = [](double t) { return 193 + 5*std::sin(tau*5.1*t); };
    Audio source(1, std::vector<float>(2*rate));
    double phase = 0;
    for (int i = 0; i < 2*rate; ++i) {
        phase += tau*frequency(double(i)/rate)/rate;
        for (int k = 1; k <= 26; ++k)
            source[0][i] += 0.2 * std::sin(k*phase) / k;
    }
    auto out = renderAudio(source, rate, {2, 0, mode});
    double error = 0;
    int count = 0;
    for (int start = rate/2; start < 7*rate/2; start += window/2) {
        std::complex<double> sum{};
        phase = 0;
        for (int i = 0; i < window; ++i) {
            phase += harmonic*tau*frequency((start+i)/(2.0*rate))/rate;
            double weight = 1 - std::cos(tau*i/window);
            sum += weight*out[0][start+i]*std::polar(1.0, -phase);
        }
        double relative = 2*std::abs(sum)*harmonic/(window*0.2);
        error += (relative-1)*(relative-1);
        ++count;
    }
    double rms = std::sqrt(error/count);
    std::cout << "Harmonic " << harmonic << " RMS level error " << rms << '\n';
    require(rms < 0.06, "Unstable harmonic level during vibrato");
}

void attacks() {
    for (int rate : {44100, 96000}) {
        Audio source(1, std::vector<float>(rate));
        for (int i = rate/40; i < rate; i += rate/4) source[0][i] = 0.7;
        for (double duration : {0.5, 1.6}) {
            auto out = renderAudio(source, rate, {duration, 0});
            for (int i = rate/40; i < rate; i += rate/4) {
                size_t hit = std::llround(i*duration);
                require(std::abs(out[0].at(hit)-0.7) < 1e-4, "Missing or displaced attack");
                out[0][hit] = 0;
            }
            for (float sample : out[0])
                require(std::abs(sample) < 1e-4, "Echo around isolated attack");
        }
    }
}

void drumOverBass() {
    constexpr int rate = 48000, hit = rate/2;
    Audio source(1, std::vector<float>(rate));
    std::mt19937 noise(312);
    for (int i = 0; i < rate; ++i) {
        double bass = 0.18 * std::sin(tau*80*i/rate);
        double burst = i < hit ? 0 : (double(noise())/noise.max()-0.5)*std::exp(-(i-hit)/1800.0);
        source[0][i] = bass + burst;
    }
    // Compare the first 8 ms of the hit with the 8 ms just before it.
    auto contrast = [](const auto& channel, int onset) {
        auto energy = [&](int start) {
            double sum = 0;
            for (int i = start; i < start+384; ++i) {
                double difference = channel[i] - channel[i-1];
                sum += difference*difference;
            }
            return sum;
        };
        return 10 * std::log10(energy(onset)/energy(onset-384));
    };
    double original = contrast(source.front(), hit);
    auto out = renderAudio(source, rate, {2.0, 0});
    double stretched = contrast(out.front(), 2*hit);
    std::cout << "Attack contrast in dB, original " << original << ", doubled " << stretched << '\n';
    require(stretched > 25, "Drum energy leaked ahead of the attack");
}

void noteUnderAttack(bool stereo) {
    // Doubling the duration puts the held tone out of phase at the
    // attack. A new sound on either channel must not cancel the tone.
    constexpr int rate = 48000, hit = rate/2;
    const int frequency = stereo ? 501 : 331;
    Audio source(stereo ? 2 : 1, std::vector<float>(rate));
    for (int i = 0; i < rate; ++i) {
        double t = (i-hit)/double(rate);
        source[0][i] = 0.25*std::sin(tau*frequency*i/rate);
        if (t < 0) continue;
        if (stereo) source[1][i] = 0.42*std::sin(tau*500*t);
        else source[0][i] += 0.034*std::sin(tau*5000*t)*std::exp(-t/0.007);
    }
    for (auto mode : {flect::Slowdown::Smooth, flect::Slowdown::Crisp}) {
        auto result = renderAudio(source, rate, {2, 0, mode});
        for (int start = 2*hit-624; start <= 2*hit; start += 48) {
            double energy = 0;
            for (int j = 0; j < 144; ++j) {
                double sample = result[0][start+j];
                energy += sample*sample;
            }
            require(energy/144 > 0.02, "Sustained note dropped out under an attack");
        }
    }
}

void kickTiming() {
    constexpr int rate = 48000, hit = 17323;
    Audio source(1, std::vector<float>(rate));
    for (int i = 0; i < rate; ++i) {
        double t = (i-hit)/double(rate);
        double value = 0.075*std::sin(tau*326*i/rate);
        if (t >= 0) {
            double cycles = 55*t + 2.4*(1-std::exp(-t/0.009));
            value += 0.6*std::sin(tau*cycles)*std::exp(-t/0.1);
            value += 0.27*std::cos(tau*7400*t)*std::exp(-t/0.001);
        }
        source[0][i] = value;
    }
    for (auto mode : {flect::Slowdown::Smooth, flect::Slowdown::Crisp}) {
        for (double duration : {1.35, 2.0}) {
            auto result = renderAudio(source, rate, {duration, 0, mode});
            int start = std::lround(hit*duration);
            double energy = 0, error = 0;
            for (int i = 0; i < 960; ++i) {
                double x = source[0][hit+i];
                double d = result[0][start+i]-x;
                energy += x*x;
                error += d*d;
            }
            std::cout << (mode == flect::Slowdown::Smooth ? "Smooth" : "Crisp")
                      << " kick waveform error at " << duration << "x " << std::sqrt(error/energy) << '\n';
            require(error < 0.01*energy, "Kick click and body separated");
        }
    }
}

void grainStretch() {
    constexpr int rate = 48000;
    flect::Granular grains(rate,2);
    std::vector<float> source(24013);
    for (size_t i = 0; i < source.size(); ++i)
        source[i] = .25*std::sin(tau*220*i/rate)+.1*std::cos(tau*1457*i/rate);
    auto stretch = [&](flect::GrainStretchSettings s, size_t frames, size_t block) {
        require(grains.setStretchSettings(s), "Rejected grain stretch settings");
        grains.reset();
        const float* input[] = {source.data(),source.data()};
        size_t expected = std::max(1LL,std::llround(frames*s.duration));
        Audio result(2,std::vector<float>(expected+block));
        size_t total = 0;
        while (total <= expected) {
            float* output[] = {result[0].data()+total,result[1].data()+total};
            size_t count = grains.stretch(input,frames,output,block);
            if (!count) break;
            total += count;
        }
        require(total == expected && result[0] == result[1], "Granular stretch drifted in time or stereo");
        result[0].resize(total);
        return result[0];
    };
    require(stretch({1,0,2,1,1},source.size(),113) == source, "Neutral stretch changed samples");
    require(stretch({},1,64)[0] == source[0], "Granular stretch lost a short clip");
    auto stretched = stretch({3,4,80,0,0},source.size(),97);
    require(stretched == stretch({3,4,80,0,0},source.size(),512), "Granular stretch depends on block size");
    auto timing = stretch({3,4,80,1,0},source.size(),97);
    auto position = stretch({3,4,80,0,1},source.size(),97);
    require(stretched != timing && stretched != position && timing != position,
            "Grain timing and position must vary independently");
    auto octave = stretch({.5,12},source.size(),128);
    require(amplitude(octave,440,rate) > .22, "Granular octave shift lost pitch");
}

void soundDesign() {
    constexpr int rate = 48000;
    std::vector<float> signal(rate*3), result(signal.size());
    const float* in = signal.data();
    float* out = result.data();
    for (size_t i = 0; i < signal.size(); ++i)
        signal[i] = .25*std::sin(tau*220*i/rate);

    flect::GranularSettings g{80,4,0,0,0,0,0};
    flect::Granular grains(rate,1,g);
    auto coverage = [&] {
        grains.process(&in,signal.size(),&out);
        return std::count_if(result.begin()+rate,result.end(),
                             [](float x) { return std::abs(x) > .005; });
    };
    auto sparse = coverage();
    require(sparse > rate*.4 && sparse < rate*.7, "Wrong grain duration or rate");
    g.overlap = 1;
    require(grains.setSettings(g) && coverage() > rate*1.8, "Missing grain overlap");
    g.freeze = true;
    std::fill(signal.begin(),signal.end(),0);
    g.overlap = 0;
    require(grains.setSettings(g) && std::abs(coverage()-sparse) < rate*.02, "Grain freeze lost its source");
    grains.reset();
    require(coverage() == 0, "Grain reset leaked history");

    flect::Pad pad(rate,1,{250,60,0,0});
    for (int i = 0; i < rate/3; ++i) signal[i] = .25*std::sin(tau*55*i/rate);
    pad.process(&in,signal.size(),&out);
    require(amplitude(result,55,rate) > .12, "Pad lost the bass pitch or sustain");
    pad.reset();
    std::fill(signal.begin(),signal.end(),0);
    pad.process(&in,signal.size(),&out);
    for (float x : result) require(x == 0, "Pad reset leaked history");
}

void aliasing() {
    constexpr int rate = 48000;
    Audio source(1, std::vector<float>(rate));
    for (int i = 0; i < rate; ++i)
        source[0][i] = 0.2*(std::sin(tau*18000*i/rate) + std::sin(tau*500*i/rate));
    auto out = renderAudio(source, rate, {1, 12});
    require(std::abs(amplitude(out[0], 1000, rate)-0.2) < 0.01, "Passband level changed");
    require(amplitude(out[0], 12000, rate) < 1e-5, "Octave shift folded 18 kHz into 12 kHz");
}
}

int main(int argc, char** argv) {
    try {
        streaming = argc == 2 && std::string_view(argv[1]) == "stream";
        if (streaming) {
            live(flect::StreamMode::PitchOnly);
            live(flect::StreamMode::Live);
            monitor();
            soundDesign();
            grainStretch();
            noteUnderAttack(false);
            noteUnderAttack(true);
        }
        notes();
        vibrato(8, flect::Slowdown::Smooth);
        vibrato(21, flect::Slowdown::Crisp);
        attacks();
        drumOverBass();
        kickTiming();
        aliasing();
        for (auto size : {1, 31, 512}) {
            Audio silence(1, std::vector<float>(size));
            auto out = renderAudio(silence, 48000, {0.25, -12});
            for (float sample : out[0]) require(sample == 0, "Silence changed");
        }
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
