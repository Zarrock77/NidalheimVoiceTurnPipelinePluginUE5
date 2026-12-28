"""Builds NidalheimVoiceHeadTable.inl from the MIT KEMAR "compact" head measurements.

Data: Gardner and Martin, "HRTF Measurements of a KEMAR Dummy-Head Microphone", MIT Media Lab, 1994
(https://sound.media.mit.edu/resources/KEMAR.html, compact.zip). Free to use provided the authors are cited.

    python BuildHeadTable.py <folder of the unpacked compact.zip> <output .inl> [table as .npy, to study it]

Each ear filter is diffuse-field equalized (the average of all directions is flat, so the voice keeps its
timbre), brought to 24 kHz, made minimum phase (the interaural delay is applied apart, by the mixer) and cut
to TAPS coefficients. One ear is stored for every direction around the head; the other ear is its mirror.
"""
import glob
import os
import re
import sys

import numpy as np
from scipy.io import wavfile

RATE = 24000
TAPS = 32
FFT = 1024
AZIMUTH_STEP = 5
ELEVATIONS = list(range(-40, 91, 10))
HEAD_FROM_HZ = 400.0
SCALE = 16384


def load(root):
    rings = {}
    for elevation in ELEVATIONS:
        paths = sorted(glob.glob(os.path.join(root, "elev%d" % elevation, "H*.wav")),
                       key=lambda p: int(re.search(r"e(\d+)a\.wav$", p).group(1)))
        if not paths:
            raise SystemExit("no measurement for elevation %d under %s" % (elevation, root))
        named = [int(re.search(r"e(\d+)a\.wav$", p).group(1)) for p in paths]
        # File names round the angle. A ring that ends at 180 degrees is evenly spread; the others are named exactly.
        angles = [float(a) for a in named] if named[-1] != 180 else [i * 180.0 / (len(named) - 1) for i in range(len(named))]
        ring = {}
        for angle, path in zip(angles, paths):
            rate, samples = wavfile.read(path)
            if rate != 44100 or samples.shape != (128, 2):
                raise SystemExit("unexpected format: %s" % path)
            pair = samples.astype(np.float64) / 32768.0
            # Angle towards the ear: the right ear hears a source at +angle, the left ear the same source at -angle.
            ring[angle] = pair[:, 1]
            ring[-angle] = pair[:, 0]
        rings[elevation] = ring
    return rings


def magnitude(impulse, source_rate):
    """Magnitude on the 24 kHz grid (FFT/2+1 points from 0 to 12 kHz)."""
    size = 4096
    spectrum = np.abs(np.fft.rfft(impulse, size))
    hz = np.fft.rfftfreq(size, 1.0 / source_rate)
    grid = np.fft.rfftfreq(FFT, 1.0 / RATE)
    return np.interp(grid, hz, spectrum)


def minimum_phase(mag):
    log_mag = np.log(np.maximum(mag, 1.0e-5))
    full = np.concatenate([log_mag, log_mag[-2:0:-1]])
    cepstrum = np.fft.ifft(full).real
    fold = np.zeros_like(cepstrum)
    fold[0] = cepstrum[0]
    fold[1:FFT // 2] = 2.0 * cepstrum[1:FFT // 2]
    fold[FFT // 2] = cepstrum[FFT // 2]
    return np.fft.ifft(np.exp(np.fft.fft(fold))).real


def main():
    root, out_path = sys.argv[1], sys.argv[2]
    rings = load(root)
    grid_hz = np.fft.rfftfreq(FFT, 1.0 / RATE)

    mags = {}
    power = np.zeros(FFT // 2 + 1)
    weight_sum = 0.0
    for elevation, ring in rings.items():
        # Every measurement stands for the same share of its ring; a ring weighs as much as the sphere it covers.
        ring_weight = max(np.cos(np.radians(elevation)), 0.02) / len(ring)
        for angle, impulse in ring.items():
            mag = magnitude(impulse, 44100)
            mags[(elevation, angle)] = mag
            power += ring_weight * mag * mag
            weight_sum += ring_weight
    diffuse = np.sqrt(power / weight_sum)

    azimuths = list(range(-180, 180, AZIMUTH_STEP))
    table = np.zeros((len(ELEVATIONS), len(azimuths), TAPS))
    worst = 0.0
    lost = 0.0
    low = grid_hz < HEAD_FROM_HZ
    band = (grid_hz >= 200.0) & (grid_hz <= 10000.0)
    for e, elevation in enumerate(ELEVATIONS):
        ring = rings[elevation]
        known = sorted(ring)
        for a, azimuth in enumerate(azimuths):
            if len(known) == 1:
                target = mags[(elevation, known[0])]
            else:
                # Neighbours on the ring, wrapping behind the head.
                ext = [(known[-1] - 360.0, known[-1])] + [(k, k) for k in known] + [(known[0] + 360.0, known[0])]
                upper = next(i for i, (angle, _) in enumerate(ext) if angle >= azimuth)
                lower = max(upper - 1, 0)
                t = 0.0 if ext[upper][0] == ext[lower][0] else (azimuth - ext[lower][0]) / (ext[upper][0] - ext[lower][0])
                m0 = mags[(elevation, ext[lower][1])]
                m1 = mags[(elevation, ext[upper][1])]
                target = np.exp((1.0 - t) * np.log(np.maximum(m0, 1.0e-5)) + t * np.log(np.maximum(m1, 1.0e-5)))
            equalized = target / diffuse
            # The measurement resolves nothing below a few hundred hertz, where the head is less and less of an
            # obstacle: from 400 Hz down, what it does (in dB) shrinks with the frequency, to nothing at 0 Hz.
            equalized[low] = equalized[np.argmax(~low)] ** (grid_hz[low] / HEAD_FROM_HZ)
            impulse = minimum_phase(equalized)
            kept = impulse[:TAPS].copy()
            kept[-4:] *= np.array([0.8, 0.6, 0.4, 0.2])
            lost = max(lost, 1.0 - np.sum(kept * kept) / np.sum(impulse * impulse))
            got = np.abs(np.fft.rfft(kept, FFT))
            worst = max(worst, np.max(np.abs(20.0 * np.log10(got[band] / equalized[band]))))
            table[e, a] = kept

    peak = np.max(np.abs(table))
    if peak * SCALE > 32767.0:
        raise SystemExit("table peak %.3f does not fit in 16 bits at scale %d" % (peak, SCALE))
    quantized = np.round(table * SCALE).astype(np.int64)

    with open(out_path, "w", encoding="ascii", newline="\n") as out:
        out.write("// Generated by ThirdParty/KEMAR/BuildHeadTable.py from the MIT KEMAR head measurements (Gardner and Martin, MIT Media Lab, 1994).\n")
        out.write("// Do not edit by hand.\n")
        out.write("constexpr int32 HeadRate = %d;\n" % RATE)
        out.write("constexpr int32 HeadTaps = %d;\n" % TAPS)
        out.write("constexpr int32 HeadElevations = %d;\n" % len(ELEVATIONS))
        out.write("constexpr int32 HeadAzimuths = %d;\n" % len(azimuths))
        out.write("constexpr float HeadFirstElevation = %d.f;\n" % ELEVATIONS[0])
        out.write("constexpr float HeadElevationStep = %d.f;\n" % (ELEVATIONS[1] - ELEVATIONS[0]))
        out.write("constexpr float HeadAzimuthStep = %d.f;\n" % AZIMUTH_STEP)
        out.write("constexpr float HeadScale = 1.f / %d.f;\n" % SCALE)
        out.write("// [elevation][angle towards the ear, from -180 degrees][tap]\n")
        out.write("static const int16 HeadTable[HeadElevations * HeadAzimuths * HeadTaps] = {\n")
        for e in range(len(ELEVATIONS)):
            for a in range(len(azimuths)):
                out.write(",".join(str(int(v)) for v in quantized[e, a]) + ",\n")
        out.write("};\n")

    front = table[ELEVATIONS.index(0), azimuths.index(0)]
    print("directions %d x %d, %d taps, peak %.3f" % (len(ELEVATIONS), len(azimuths), TAPS, peak))
    print("worst deviation from the measured response, 200 Hz to 10 kHz: %.2f dB" % worst)
    print("largest share of energy lost by the cut: %.4f" % lost)
    print("gain at 0 Hz, straight ahead: %.3f; over all directions: %.3f to %.3f" % (np.sum(front), table.sum(axis=2).min(), table.sum(axis=2).max()))
    if len(sys.argv) > 3:
        np.save(sys.argv[3], table)


if __name__ == "__main__":
    main()
