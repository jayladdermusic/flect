# Flect

Flect changes duration and pitch independently on Apple silicon Macs. Use `flect::Stream` for mono or stereo callbacks and `flect::render` or the command-line tool for whole files.

## Use the arm64 package

From the unpacked package directory, build and run the [standalone player example](examples/player/main.cpp).

```sh
cmake -S examples/player -B build/player -DCMAKE_PREFIX_PATH="$PWD"
cmake --build build/player
./build/player/player
```

## Build and test from source

Use CMake 3.20 or later and the Xcode command line tools. The engine uses Apple's Accelerate framework for Fourier transforms and vector arithmetic.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

## Use the C++ library

Install the static library, header and CMake package from the source build.

```sh
cmake --install build --prefix "$PWD/build/install"
```

Set `CMAKE_PREFIX_PATH` to the unpacked or installed directory containing `include` and `lib`. In your project’s CMake file, link the exported target.

```cmake
find_package(Flect CONFIG REQUIRED)
target_link_libraries(my_target PRIVATE Flect::flect)
```

For a source checkout, replace `find_package` with `add_subdirectory(Flect)` if the checkout is in a subdirectory named `Flect`. The library builds with C++20. The [public header](include/flect.h) works with C++14 or later.

### Process a stream

Construct one stream per source outside the callback. Keep all calls on one thread at a time. Destroy the stream outside the callback. Each channel uses a separate float buffer at the same sample rate, from 8 to 192 kHz. A frame contains one sample per channel.

```cpp
#include <flect.h>

flect::Stream player(48000, 2, {1.35, -3, flect::Slowdown::Smooth});

flect::Frames processStereo(const float* left, const float* right, std::size_t frames,
                            float* outLeft, float* outRight, std::size_t capacity) {
    const float* input[] = {left, right};
    float* output[] = {outLeft, outRight};
    return player.process(input, frames, output, capacity);
}
```

- Keep input and output buffers separate. Supply valid pointers for each channel. Only the first `produced` output frames are valid. Advance the source by `consumed` and offer the rest again. Either count can be zero. A zero output capacity consumes nothing.
- For playback, feed up to `latency()` input frames before the first callback. Use positive output capacity. Then request the remaining space in each output block until it is full or the source ends. Block sizes can vary.
- At the end, call `drain(output, capacity)` with positive capacity until it returns zero. This returns the remaining audio without adding startup silence. A constant setting produces the input length times the duration, rounded to the nearest frame, with at least one frame for nonempty input.
- Call `setSettings` on the processing thread before the next input. Duration and pitch ratio ramp over 20 ms of input. The attack mode applies to new input. Invalid targets and changes after draining return `false`. Invalid constructor arguments throw `std::invalid_argument`.
- Call `reset()` for a seek or a new source. It discards buffered audio and starts at the last accepted target. Allow for the initial delay again.

### Live pitch and playback speed

For lower monitoring delay, select `Live` when you construct the stream.

```cpp
flect::Stream live(48000, 2, {1, 4}, flect::StreamMode::Live);
```

Give each call equal input and output frame counts. During startup put silence **before** the returned samples. After startup, each block produces exactly as many frames as it consumes. Report `latency()` to the host. The example runs both playback and live callbacks in memory without opening an audio device.

At 48 kHz, a duration of 1.5 needs 32,000 source frames per second of playback. A live source delivering 48,000 would build up 16,000 frames per second. A duration of 0.8 needs 60,000 frames per second and would exhaust any finite reserve. Use a seekable or buffered source that can supply the requested rate, or limit live duration changes to the available buffer.

| Stream mode | Default delay at 48 kHz | Original delay at 48 kHz |
| --- | ---: | ---: |
| `Standard` | 5,696 frames (118.7 ms) | 6,513 frames (135.7 ms) |
| `Live` | 1,440 frames (30 ms) | 1,440 frames (30 ms) |
| `PitchOnly` | 3,284 frames (68.4 ms) | 4,389 frames (91.4 ms) |
| `Sustained` | 22,080 frames (460 ms) | 22,897 frames (477 ms) |

Both `Live` and `PitchOnly` require duration 1 and allow pitch automation. At 48 kHz, `Live` keeps the 4,096-point FFT and uses 2,048 past frames and 936 frames from the analysis centre onward. It isolates strong attacks after about 6 ms and checks the bass later to decide how long to preserve the start of a kick. It runs more transforms per second than `PitchOnly`. For deep bass, sustained notes or octave shifts, compare both modes. `Live` can introduce more level variation or change the body of a kick.

Use `Standard` for mixes and vocals with duration changes. `Sustained` separates closely spaced steady notes with an eightfold longer analysis window. It costs more CPU and can blur fast changes.

For `Standard`, `PitchOnly` and `Sustained`, the default `flect::Lookahead::Reduced` keeps the same analysis windows and buffers less future audio. This can change how the stream handles nearby attacks. To keep the earlier delay and attack timing, pass `flect::Lookahead::Original` as the fifth constructor argument.

```cpp
flect::Stream player(48000, 2, {1.35, -3}, flect::StreamMode::Standard,
                     flect::Lookahead::Original);
```

`Live` uses the same delay for both lookahead settings. Use `latency()` at the actual sample rate. The interpolation filter can bring the delay above 30 ms at lower rates. The values above exclude device and host buffers.

The stream preallocates its rings, FFT state and interpolation table. It processes on the calling thread. Work varies with the requested frame counts, sample rate, pitch and analysis window. A small callback can contain a complete FFT. Priming and draining very short sources can also concentrate work in one call. Measure your host's worst callback time with the intended block size and channel count.

The stream tracks input, stretched audio and output on separate clocks. It removes short bursts from the analysis signal and restores each once at the new time. Crisp detects smaller rises than Smooth. A linked gain envelope uses about 1 ms of lookahead to keep sample peaks within full scale. Leave headroom for intersample peaks.

## Render a file

For offline C++ processing, pass one vector per channel to `flect::render` on a worker thread. It allocates buffers for the source, intermediate stretch and output.

To make a recording 35% longer at the original pitch, choose Smooth or Crisp. Smooth is the default. Crisp also preserves the start of more syllables and instrument notes.

```sh
./build/flect input.wav longer.wav 1.35 0
./build/flect input.wav longer-crisp.wav 1.35 0 crisp
```

To raise the pitch by four semitones at the original duration, run

```sh
./build/flect input.wav higher.wav 1 4
```

The two numbers set duration (0.25 to 4 times the original) and pitch (−12 to 12 semitones). Both accept decimals. To change tempo, divide the original BPM by the target BPM. For example, 120 BPM to 100 BPM takes a multiplier of 1.2.

The optional last argument, `smooth` or `crisp`, applies to slowdowns at the original pitch. In C++, use `flect::Slowdown::Smooth` or `flect::Slowdown::Crisp` in `Settings::slowdown`.

The tool reads audio through Core Audio at 8 to 192 kHz and writes a new 32-bit floating-point WAV at the input sample rate. It refuses to overwrite an existing file. Neutral settings preserve the decoded samples. If processing pushes a sample above full scale, the engine turns down both channels by the same amount across the entire file.

## Listen

After building the tool, run `python3 examples/groove.py` with NumPy and SoundFile installed. The script synthesizes a stereo groove with keys, bass, kick, snare and hi-hat. It stops if any example WAV already exists.

Play `examples/Comparison.wav` to hear all four versions in order.

| Start | File | Duration | Pitch |
| --- | --- | --- | --- |
| 0 s | `Groove.wav` | 8.8 s | Original |
| 9.4 s | `Longer.wav` | 11.88 s | Original |
| 21.88 s | `Higher.wav` | 8.8 s | +4 semitones |
| 31.28 s | `FasterLower.wav` | 7.04 s | −3 semitones |

## How the offline renderer works

The engine measures how much of the spectrum the signal occupies at several analysis lengths. It chooses a longer window when that separates sustained notes more clearly. The choice applies to the whole file.

The engine compares each sharp rise with recent peaks over several milliseconds. This helps distinguish a drum hit from the repeating peaks of a sustained note. It locates the steepest part of the attack and compares it with the sound on either side. It moves the burst of new energy directly to the new beat position. The underlying sound stays in the material to stretch.

When slowing a recording at its original pitch, the engine looks for a sharp click followed by a rise in bass energy. It keeps up to 24 ms after the click at the original speed so the click and the first bass cycles stay together. The extra time goes into the rest of the beat.

For that remaining sound, the engine groups neighboring frequencies by shared energy across both channels. Each group needs extra or fewer cycles according to the difference between elapsed input and output time. A group inherits phase corrections from earlier groups in proportion to their spectral overlap. Both channels receive the same correction. Four overlapping slices contribute to each output sample. Timing adjustments fade out near each hit so they do not shift an entire phrase.

When slowing a mix at its original pitch, the engine looks for a prominent low note with several matching overtones. It nudges their phase corrections toward multiples of the low note’s correction. This helps preserve the waveform of a sustained vowel.

Both modes give more weight to the centre of the analysis window at higher frequencies. The shorter view helps follow moving overtones while the longer view keeps nearby bass notes separate. Crisp also looks for sustained rises in treble energy and aligns the upper frequencies with the source as each attack begins. Clips shorter than 50 ms and recordings that need the longest analysis windows skip these adjustments.

A second pass compares the input and output around each attack. A short window follows the click of a drum. A longer one follows the bass on rhythmically dense material. The gain changes gradually across neighboring frequencies, with the same adjustment on both channels.

For a pitch shift of `s` semitones, the engine first stretches by the duration multiplier times `2^(s/12)`. It then reads the result at `2^(s/12)` times the original speed through a band-limited interpolator.

## Limits

Dense percussion can still smear. Pitch changes move vocal formants. The offline renderer can examine the whole file, choose a window and adjust gain across the entire recording. Streaming uses a fixed window and local gain control, so the results can differ. The automated tests use generated signals.

## License

Flect is licensed under the [Apache License, Version 2.0](LICENSE).
