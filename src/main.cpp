#include "flect.h"
#include <AudioToolbox/AudioToolbox.h>
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>

namespace {
namespace fs = std::filesystem;
using File = std::unique_ptr<std::remove_pointer_t<ExtAudioFileRef>, decltype(&ExtAudioFileDispose)>;
using URL = std::unique_ptr<std::remove_pointer_t<CFURLRef>, decltype(&CFRelease)>;

URL fileURL(const fs::path& path) {
    auto absolute = fs::absolute(path);
    URL url(CFURLCreateFromFileSystemRepresentation(nullptr,
        reinterpret_cast<const UInt8*>(absolute.c_str()), absolute.native().size(), false), CFRelease);
    if (!url) throw std::runtime_error("Invalid file path");
    return url;
}

void check(OSStatus result, std::string action) {
    if (result != noErr)
        throw std::runtime_error(action + " failed (Core Audio " + std::to_string(result) + ")");
}

AudioStreamBasicDescription pcm(double rate, UInt32 channels) {
    AudioStreamBasicDescription format{};
    format.mSampleRate = rate;
    format.mFormatID = kAudioFormatLinearPCM;
    format.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    format.mBytesPerPacket = format.mBytesPerFrame = channels * sizeof(float);
    format.mFramesPerPacket = 1;
    format.mChannelsPerFrame = channels;
    format.mBitsPerChannel = 32;
    return format;
}

constexpr UInt32 chunk = 16384;
flect::Audio readAudio(const fs::path& path, double& rate) {
    ExtAudioFileRef raw{};
    check(ExtAudioFileOpenURL(fileURL(path).get(), &raw), "Opening input");
    File file(raw, ExtAudioFileDispose);
    AudioStreamBasicDescription original{};
    UInt32 size = sizeof(original);
    check(ExtAudioFileGetProperty(raw, kExtAudioFileProperty_FileDataFormat, &size, &original), "Reading format");
    rate = original.mSampleRate;
    auto channels = original.mChannelsPerFrame;
    if (channels < 1 || channels > 2) throw std::runtime_error("Expected mono or stereo audio");
    auto format = pcm(rate, channels);
    check(ExtAudioFileSetProperty(raw, kExtAudioFileProperty_ClientDataFormat, sizeof(format), &format), "Setting input format");
    std::vector<float> buffer(chunk * channels);
    flect::Audio audio(channels);
    for (;;) {
        AudioBufferList list{1, {{channels, chunk * format.mBytesPerFrame, buffer.data()}}};
        UInt32 count = chunk;
        check(ExtAudioFileRead(raw, &count, &list), "Reading audio");
        if (!count) break;
        for (UInt32 c = 0; c < channels; ++c) {
            auto offset = audio[c].size();
            audio[c].resize(offset + count);
            for (UInt32 i = 0; i < count; ++i) audio[c][offset+i] = buffer[i*channels+c];
        }
    }
    return audio;
}

void writeAudio(const fs::path& path, const flect::Audio& audio, double rate) {
    auto format = pcm(rate, audio.size());
    if (audio.front().size() > (UINT32_MAX - 4096) / format.mBytesPerFrame)
        throw std::runtime_error("Output exceeds WAV size limit");
    ExtAudioFileRef raw{};
    check(ExtAudioFileCreateWithURL(fileURL(path).get(), kAudioFileWAVEType, &format, nullptr, 0, &raw), "Creating output");
    try {
        File file(raw, ExtAudioFileDispose);
        std::vector<float> buffer(chunk * audio.size());
        for (size_t start = 0; start < audio[0].size(); start += chunk) {
            UInt32 count = std::min<size_t>(chunk, audio[0].size() - start);
            for (UInt32 i = 0; i < count; ++i)
                for (size_t c = 0; c < audio.size(); ++c)
                    buffer[i*audio.size()+c] = audio[c][start+i];
            AudioBufferList list{1, {{format.mChannelsPerFrame, count * format.mBytesPerFrame, buffer.data()}}};
            check(ExtAudioFileWrite(raw, count, &list), "Writing audio");
        }
        check(ExtAudioFileDispose(file.release()), "Closing output");
    } catch (...) {
        std::remove(path.c_str());
        throw;
    }
}

double number(const char* text) {
    char* end = nullptr;
    errno = 0;
    double value = std::strtod(text, &end);
    if (text == end || *end || errno == ERANGE || !std::isfinite(value))
        throw std::invalid_argument("Invalid number");
    return value;
}
}

int main(int argc, char** argv) {
    if (argc != 5 && argc != 6) {
        std::cerr << "Usage: flect input output.wav duration-multiplier semitones [smooth|crisp]\n";
        return 2;
    }
    try {
        flect::Settings settings{number(argv[3]), number(argv[4])};
        if (argc == 6) {
            const std::string mode = argv[5];
            if (mode == "crisp") settings.slowdown = flect::Slowdown::Crisp;
            else if (mode != "smooth") throw std::invalid_argument("Expected smooth or crisp");
        }
        if (fs::exists(argv[2])) throw std::runtime_error("Output already exists");
        double rate{};
        auto source = readAudio(argv[1], rate);
        auto output = flect::render(source, rate, settings);
        writeAudio(argv[2], output, rate);
        std::cout << output[0].size() << " frames at " << rate << " Hz\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
