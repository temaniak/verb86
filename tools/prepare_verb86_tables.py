"""Express the existing generated factory records as standard C++ data."""
import argparse
from pathlib import Path


def generate(inputs, out):
    out.mkdir(parents=True, exist_ok=True)
    for original, neutral in (("factory-banks.inc", "browser-banks.inc"),
                              ("factory-reverbs.inc", "firmware-presets.inc"),
                              ("larc-scales.inc", "firmware-scales.inc")):
        text = (inputs / original).read_text()
        text = text.replace("CFSTR(", "(").replace("AudioUnitParameterID", "std::uint32_t")
        text = text.replace("kAudioUnitParameterUnit_", "ParameterUnit::")
        destination = out / neutral
        if not destination.exists() or destination.read_text() != text:
            destination.write_text(text)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("inputs", type=Path)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    generate(args.inputs, args.out)
