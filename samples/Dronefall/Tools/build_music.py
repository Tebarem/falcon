"""Dronefall's music: one loop, synthesized here (python Tools/build_music.py; needs numpy and
ffmpeg for the Ogg file). Sixteen bars in A minor at 112 beats a minute: a pulsing bass, a slow pad,
a plucked arpeggio with an echo, kick, clap and hats. Every note's tail wraps round the end, so
the loop has no seam. Nothing is sampled: it is ours to ship.
"""
import os
import subprocess
import sys
import wave

import numpy as np

RATE = 44100
BPM = 112
BARS = 16
BEAT = 60.0 / BPM
LENGTH = int(round(BARS * 4 * BEAT * RATE))
HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(HERE, "Assets", "Audio", "Music", "loop.ogg")

left = np.zeros(LENGTH)
right = np.zeros(LENGTH)
rng = np.random.default_rng(11)


def hz(note):  # (MIDI note number)
    return 440.0 * 2.0 ** ((note - 69) / 12.0)


def put(sound, beat, pan=0.0, gain=1.0):
    """Mixes a sound in at a beat, wrapping past the end."""
    start = int(round(beat * BEAT * RATE)) % LENGTH
    index = (start + np.arange(len(sound))) % LENGTH
    np.add.at(left, index, sound * gain * min(1.0, 1.0 - pan))
    np.add.at(right, index, sound * gain * min(1.0, 1.0 + pan))


def envelope(n, attack, release):
    e = np.ones(n)
    a, r = max(int(attack * RATE), 1), max(int(release * RATE), 1)
    e[:a] = np.linspace(0, 1, a)
    e[-r:] *= np.linspace(1, 0, r)
    return e


def lowpass(x, cutoff):
    """One pole, twice."""
    k = 1.0 - np.exp(-2.0 * np.pi * cutoff / RATE)
    for _ in range(2):
        y = np.empty_like(x)
        acc = 0.0
        for i in range(len(x)):
            acc += k * (x[i] - acc)
            y[i] = acc
        x = y
    return x


def bass(note, beats):
    n = int(beats * BEAT * RATE)
    t = np.arange(n) / RATE
    f = hz(note)
    wave_ = np.sin(2 * np.pi * f * t) + 0.35 * np.sin(4 * np.pi * f * t) + 0.12 * np.sin(6 * np.pi * f * t)
    return wave_ * envelope(n, 0.004, 0.05) * np.exp(-t * 3.0)


def pad(notes, beats):
    n = int(beats * BEAT * RATE)
    t = np.arange(n) / RATE
    out = np.zeros(n)
    for note in notes:
        for detune in (-0.07, 0.0, 0.07):
            f = hz(note + detune)
            out += np.sin(2 * np.pi * f * t + rng.random() * 6.28) + 0.25 * np.sin(4 * np.pi * f * t)
    return out / (len(notes) * 3) * envelope(n, 0.9, 1.2)


def pluck(note, seconds=0.5):
    n = int(seconds * RATE)
    t = np.arange(n) / RATE
    f = hz(note)
    return (np.sin(2 * np.pi * f * t) + 0.4 * np.sin(4 * np.pi * f * t) * np.exp(-t * 14)) * np.exp(-t * 9) * envelope(n, 0.002, 0.03)


def kick():
    n = int(0.32 * RATE)
    t = np.arange(n) / RATE
    phase = 2 * np.pi * (48 * t + (150 - 48) * (1 - np.exp(-t * 28)) / 28)
    return np.sin(phase) * np.exp(-t * 11) * envelope(n, 0.001, 0.03)


def clap():
    n = int(0.2 * RATE)
    t = np.arange(n) / RATE
    body = rng.standard_normal(n)
    body = body - lowpass(body, 900)  # (what is left above 900 Hz)
    return body * np.exp(-t * 26) * 0.5


def hat(open_=False):
    n = int((0.16 if open_ else 0.05) * RATE)
    t = np.arange(n) / RATE
    body = rng.standard_normal(n)
    body = body - lowpass(body, 6000)
    return body * np.exp(-t * (22 if open_ else 80)) * 0.35


# Two bars each: A minor, F, C, G (roots for the bass, three notes for the pad, four for the arpeggio).
CHORDS = [
    (33, (57, 60, 64), (69, 72, 76, 81)),
    (29, (53, 57, 60), (65, 69, 72, 77)),
    (36, (55, 60, 64), (67, 72, 76, 79)),
    (31, (55, 59, 62), (67, 71, 74, 79)),
]
UP = [0, 1, 2, 3, 2, 1, 2, 3, 0, 1, 2, 3, 2, 3, 1, 2]
kick_, clap_, hat_, open_hat = kick(), clap(), hat(), hat(True)

for bar in range(BARS):
    root, triad, arp = CHORDS[(bar // 2) % 4]
    start = bar * 4
    second_half = bar >= BARS // 2
    if bar % 2 == 0:
        put(pad(triad, 8.6), start, gain=0.20)
    for eighth in range(8):
        octave = 12 if eighth in (3, 6) else 0
        put(bass(root + octave, 0.5), start + eighth * 0.5, gain=0.30)
    for step in range(16):
        if not second_half and step % 2:
            continue  # (the first eight bars: eighths only)
        note = arp[UP[step]] + (12 if second_half and step % 8 == 7 else 0)
        beat = start + step * 0.25
        put(pluck(note), beat, pan=-0.35, gain=0.13)
        put(pluck(note), beat + 0.75, pan=0.45, gain=0.05)  # (its echo, across)
        put(pluck(note), beat + 1.5, pan=-0.2, gain=0.02)
    for beat in range(4):
        put(kick_, start + beat, gain=0.55)
        put(hat_, start + beat + 0.5, pan=0.2, gain=0.5)
        if second_half:
            put(hat_, start + beat + 0.25, pan=-0.2, gain=0.25)
            put(hat_, start + beat + 0.75, pan=-0.2, gain=0.25)
    put(clap_, start + 1, pan=0.1, gain=0.5)
    put(clap_, start + 3, pan=-0.1, gain=0.5)
    if bar % 4 == 3:
        put(open_hat, start + 3.5, pan=0.2, gain=0.5)

mix = np.stack([left, right], axis=1)
mix = np.tanh(mix * 1.1)  # (a soft ceiling)
mix *= 0.89 / np.max(np.abs(mix))
wav = os.path.join(os.path.dirname(OUT), "loop.wav")
os.makedirs(os.path.dirname(OUT), exist_ok=True)
with wave.open(wav, "wb") as f:
    f.setnchannels(2)
    f.setsampwidth(2)
    f.setframerate(RATE)
    f.writeframes((mix * 32767).astype("<i2").tobytes())
done = subprocess.run(["ffmpeg", "-y", "-loglevel", "error", "-i", wav, "-c:a", "libvorbis", "-q:a", "4", OUT])
os.remove(wav)
if done.returncode != 0:
    sys.exit("ffmpeg could not write the Ogg file")
print(f"music: {LENGTH / RATE:.2f} s, {os.path.getsize(OUT) // 1024} KB")
