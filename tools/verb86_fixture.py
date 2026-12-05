"""Create the deterministic stereo fixture used by the internal AU and VST3 hosts."""
import argparse
from pathlib import Path
import struct
import numpy as np

RATE = 48000
BLOCK = 128
PLAY = 73728

def stimulus():
    signal = np.zeros((144000, 2), dtype="<i4")
    signal[8192, 0] = 22000
    signal[20480, 1] = -18000
    angle = 2 * np.pi * np.arange(73728) / RATE
    # Unequal stereo, two dynamics levels, and continued input after Doppler Play.
    for channel, frequency in enumerate((997, 631)):
        tone = np.sin(frequency * angle) + 0.3 * np.sin(77 * angle)
        tone *= np.where(np.arange(len(tone)) < 24000, 1350, 14900)
        signal[32768:32768 + len(tone), channel] = np.rint(tone)
    return signal


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    samples = stimulus()
    args.output.write_bytes(struct.pack("<II", len(samples), 0) + samples.tobytes())
