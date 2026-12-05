"""Verify the uninstalled 480L AU bundle through a process-local Core Audio host."""

import argparse
from array import array
import csv
from hashlib import sha256
import json
from pathlib import Path
from struct import Struct
import subprocess

from src.experimental_render import pcm24, write_wave
from src.live_engine import SAMPLE_RATE, load_wave, summarize_latency
from tools.verify_native_controller import EDITS, stimulus


COUNT = Struct("<II")
EVENT = Struct("<III")
SELECT_PROGRAM = 0xffffffff  # Other fixture indices address the original firmware parameter.


def fixture(path, frames, edits):
    with path.open("wb") as file:
        file.write(COUNT.pack(len(frames), len(edits)))
        array("i", (value for pair in frames for value in pair)).tofile(file)
        for edit in edits:
            file.write(EVENT.pack(*edit))


def render(host, binary, output, size, kind, frames, edits, installed=False, *, allow_silence=False):
    input_path = output / f"{kind}-{size}-fixture.pcm"
    output_path = output / f"{kind}-{size}-result.pcm"
    timings = output / f"{kind}-{size}-timing.csv"
    fixture(input_path, frames, edits)
    command = [str(host), str(binary), str(input_path), str(output_path), str(timings), str(size)]
    if installed:
        command.append("--system")
    completed = subprocess.run(command,
                               check=True, stdout=subprocess.PIPE, text=True)
    route = completed.stdout.splitlines()[0]
    print(f"{kind}, {size}: {route}", flush=True)
    result = array("i")
    result.frombytes(output_path.read_bytes())
    samples = tuple(zip(result[::2], result[1::2]))
    if len(samples) != len(frames) + 1 or (not allow_silence and not any(left or right for left, right in samples)):
        raise ValueError(f"{kind}: missing audio or wrong length")
    audio = pcm24(samples)
    wav = output / f"{kind}-{size}.wav"
    write_wave(wav, audio)
    budget = size / SAMPLE_RATE
    with timings.open() as file:
        rows = [row for row in csv.DictReader(file) if int(row["frame"]) + size <= len(samples)][8:]
    report = {"size": size, "stream": kind, "frames": len(samples), "latency_samples": 1, "host_route": route,
            "wav": wav.name, "first_nonzero": onsets(samples), "peak": [max(abs(s[ch]) for s in samples) for ch in (0, 1)],
            "pcm24_sha256": sha256(audio).hexdigest(),
            "wall": summarize_latency([float(row["wall_ms"]) / 1000 for row in rows], budget),
            "scheduled": summarize_latency([float(row["scheduled_ms"]) / 1000 for row in rows], budget)}
    return samples, report


def onsets(samples):
    return [next((n for n, pair in enumerate(samples) if pair[ch]), None) for ch in (0, 1)]


def test(host, binary, output, size, kind, frames, edits, expected, installed=False):
    samples, report = render(host, binary, output, size, kind, frames, edits, installed)
    reference = ((0, 0),) + load_wave(expected)
    if samples != reference:
        first = next((i for i, (found, want) in enumerate(zip(samples, reference)) if found != want), None)
        raise ValueError(f"{kind}, block {size}: AU output differs at frame {first}")
    report["reference"] = str(expected)
    report["reference_pcm24_sha256"] = sha256(pcm24(reference[1:])).hexdigest()
    return report


def switch_test(host, binary, output, size, installed, references):
    # Each switch is inside a slice at 48 kHz / 256. The return visits expose
    # a stale hall tail, frozen delay taps or a lost inactive parameter setting.
    to_delay = 4219
    to_hall = to_delay + 18766
    back_to_delay = to_hall + 24019
    hall_hit = to_hall + 16000
    delay_hit = back_to_delay + 32000
    hits = {0: (0x8000, 0x4000), to_delay + 16000: (0x10000, 0x8000),
            hall_hit: (0x9800, 0x6000), delay_hit: (0x10000, 0x8000)}
    frames = tuple(hits.get(i, (0, 0)) for i in range(delay_hit + 4000))
    edits = ((to_delay, SELECT_PROGRAM, 1), (to_delay + 2048, 6, 345), (to_delay + 4096, 4, 24),
             (to_hall, SELECT_PROGRAM, 0), (back_to_delay, SELECT_PROGRAM, 1))
    samples, report = render(host, binary, output, size, "switch", frames, edits, installed)
    hall = ((0, 0),) + load_wave(references["hall"])
    delay = ((0, 0),) + load_wave(references["delay_edit"])
    if samples[:to_delay] != hall[:to_delay] or samples[to_delay:to_hall] != delay[:to_hall - to_delay]:
        raise ValueError("Switched program PCM differs from the independent firmware reference")
    for switch, hit in ((to_hall, hall_hit), (back_to_delay, delay_hit)):
        if any(l or r for l, r in samples[switch:hit]):
            raise ValueError(f"Old tail survived program change at {switch}")
    hall_on = onsets(samples[hall_hit:back_to_delay])
    delay_on = onsets(samples[delay_hit:])
    if hall_on != references["hall_edited_offsets"] or delay_on != references["delay_edited_offsets"]:
        raise ValueError(f"Wrong time control after switching back: Hall {hall_on}, Delay {delay_on}")
    report.update(switch_frames=[to_delay, to_hall, back_to_delay], returned_hall_onset=hall_on,
                  returned_delay_onset=delay_on, silent_frames_after_return=[16000, 32000])
    return report


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build_output", type=Path)
    parser.add_argument("test_output", type=Path)
    parser.add_argument("--size", type=int, default=256)
    parser.add_argument("--installed", type=Path, help="Find the matching component through the Core Audio registry")
    args = parser.parse_args(argv)
    args.test_output.mkdir(parents=True, exist_ok=True)
    host = args.build_output.resolve() / "au-probe-smoke"
    bundle = args.installed or args.build_output.resolve() / "Lexicon480LProbe.component"
    binary = bundle / "Contents/MacOS/Lexicon480LProbe"
    old = Path("analysis/local/native-controller-v410")
    stock = Path("analysis/local/native-v410/final/stereo/output.wav")
    native = stock.parent.parent
    delay_reference = Path("analysis/local/live-factory-v410")
    inputs = Path("analysis/local/live-v410")
    late = load_wave(inputs / "input-late.wav")
    delay_late = ((0, 0),) * 16000 + ((0x10000, 0x8000),) + ((0, 0),) * 33999
    delay_mode = ((0, SELECT_PROGRAM, 1),)
    reports = [
        test(host, binary, args.test_output, args.size, "automation", stimulus(), EDITS,
             old / f"verification/jvm-repeated-{args.size}/output.wav", bool(args.installed)),
        test(host, binary, args.test_output, args.size, "stock",
             load_wave(inputs / "input-stereo.wav"), (), stock, bool(args.installed)),
    ]
    for kind, frames, edits, reference in (
        ("hall-late", late, (), native / "late-stock/output.wav"),
        ("hall-predelay", late, ((2048, 4, 24),), native / "late-edit/output.wav"),
        ("delay-factory", load_wave(inputs / "input-delay.wav"), delay_mode,
         Path("analysis/local/regression-double-delay-6.2/experimental-stereo-impulse.wav")),
        ("delay-late", delay_late, delay_mode, delay_reference / "delay-stock/output.wav"),
        ("delay-left", delay_late, (*delay_mode, (2048, 6, 345)), delay_reference / "delay-live-edit/output.wav"),
    ):
        reports.append(test(host, binary, args.test_output, args.size, kind, frames, edits, reference, bool(args.installed)))
    by_name = {r["stream"]: r for r in reports}
    def offsets(kind):
        return [v - 16000 for v in by_name[kind]["first_nonzero"]]

    hall_delta = [b - a for a, b in zip(offsets("hall-late"), offsets("hall-predelay"))]
    delay_delta = [b - a for a, b in zip(offsets("delay-late"), offsets("delay-left"))]
    if hall_delta != [1152, 1152] or delay_delta != [128, 0]:
        raise ValueError(f"Unexpected onset shift: Hall {hall_delta}, Delay {delay_delta}")
    reports.append(switch_test(host, binary, args.test_output, args.size, bool(args.installed), {
        "hall": stock, "delay_edit": delay_reference / "delay-live-edit/output.wav",
        "hall_edited_offsets": offsets("hall-predelay"), "delay_edited_offsets": offsets("delay-left"),
    }))
    summary = {"sample_rate": SAMPLE_RATE, "block": args.size, "hall_shift_frames": hall_delta,
               "delay_shift_frames": delay_delta, "renders": reports}
    (args.test_output / "report.json").write_text(json.dumps(summary, indent=2) + "\n")
    print("Both factory PCM references, live controls and three in-instance program changes passed.")


if __name__ == "__main__":
    main()
