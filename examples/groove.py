"""Generate a stereo listening sample with overlapping notes and drum hits."""
from pathlib import Path
import subprocess
import numpy as np
import soundfile as sf

rate = 48000
beat = 0.5
mix = np.zeros((int(8.8 * rate), 2))
random = np.random.default_rng(312)


def place(start, signal, pan=0):
    offset = round(beat * start * rate)
    count = min(len(signal), len(mix) - offset)
    mix[offset:offset+count] += signal[:count, None] * np.sqrt([1-pan, 1+pan])


def seconds(duration):
    return np.arange(round(duration * rate)) / rate


def note(start, midi, level, pan, length, bass=False):
    freq = 440 * 2**((midi-69)/12)
    t = seconds(length)
    tone = np.zeros_like(t)
    for partial, amplitude in enumerate([1, .34, .18, .07, .04, .025, .02], 1):
        phase = 2*np.pi*freq*partial*(1+.00004*partial**2)*t
        tone += amplitude*np.sin(phase)*np.exp(-t*(1.2+partial*.85))
    tone *= level * (1-np.exp(-t*520)) * np.minimum(1, (length-t)*12)
    place(start, tone, pan)
    if not bass:
        place(start+.37, tone*.13, -pan)


def synthesize():
    for bar, (root, chord) in enumerate([(38, [53, 60, 64, 69]), (33, [52, 55, 60, 67]),
                                         (34, [53, 57, 62, 65]), (36, [52, 58, 62, 67])]):
        for start, velocity in [(0, 1), (1.55, .62), (2.5, .82)]:
            for index, key in enumerate(chord):
                note(4*bar+start+.012*index, key, .079*velocity, -.67+.42*index, 1.24)
        for start, key in [(0, root), (1.55, root+12), (2.5, root), (3.52, root+7)]:
            note(4*bar+start, key, .21, 0, .63, True)
        for start in [0, 1.56, 2.5]:
            t = seconds(.42)
            kick = np.sin(2*np.pi*(48*t+3.1*(1-np.exp(-50*t))))*np.exp(-13*t)
            place(4*bar+start, .4*kick+.04*random.normal(size=len(t))*np.exp(-500*t))
        for start in [1, 3]:
            t = seconds(.25)
            snare = .19*np.sin(2*np.pi*185*t)*np.exp(-28*t)
            place(4*bar+start, snare+.125*random.normal(size=len(t))*np.exp(-21*t), -.1)
        for index in range(8):
            t = seconds(.15)
            hat = np.diff(random.normal(size=len(t)+1))*np.exp(-t*(30 if index%2 else 65))
            place(4*bar+index*.5+.055*(index%2), .033*hat, .45)

    mix[:] *= .81 / np.max(np.abs(mix))
    return mix


def render_examples():
    root = Path(__file__).resolve().parents[1]
    source = root / 'examples' / 'Groove.wav'
    for name in ['Groove', 'Longer', 'Higher', 'FasterLower', 'Comparison']:
        file = source.with_name(name + '.wav')
        if file.exists():
            raise SystemExit(f'{file.name} already exists')
    sf.write(source, synthesize(), rate, subtype='FLOAT')
    clips = [sf.read(source)[0]]
    for name, duration, semitones in [('Longer', '1.35', '0'), ('Higher', '1', '4'),
                                      ('FasterLower', '0.8', '-3')]:
        file = source.with_name(name + '.wav')
        subprocess.run([root / 'build' / 'flect', source, file, duration, semitones], check=True)
        clips.extend([np.zeros((round(.6 * rate), 2)), sf.read(file)[0]])
    sf.write(source.with_name('Comparison.wav'), np.concatenate(clips), rate, subtype='FLOAT')


if __name__ == '__main__':
    render_examples()
