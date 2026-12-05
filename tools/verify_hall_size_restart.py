"""Probe a warm Hall Size edit on the local CPU/HSP board. Keep incomplete renders explicit."""

import argparse
import csv
import ctypes
import json
from pathlib import Path

from src.experimental_prom import build_proms
from src.factory_smoke import load_diagnostics
from src.live_engine import FirmwareError, FirmwareSession, PACK_CODE
from src.native_controller import EVENTS, Event, NativeController


BLOCK = 256
EDIT_FRAME = 8192
FRAMES = 16384
POSITIONS = {4: 0, 37: 30, 38: 31}


def stimulus(frame):
    return (0x10000, 0x8000) if frame in (0, 4096, 12288) else (0, 0)


def prepare(directory, edits):
    failure = None
    with (directory / "preparation.log").open("w") as log:
        session = FirmwareSession("1.1", log)
        try:
            with session:
                session.command("E")
                for start in range(0, FRAMES, BLOCK):
                    if start in edits:
                        session.command(f"P 0 {edits[start]}")
                    data = b"".join(PACK_CODE.pack(*stimulus(i)) for i in range(start, start + BLOCK))
                    session.command("B " + data.hex())
                    session.writes.clear()
        except FirmwareError as error:
            failure = str(error)
    if session.directory is None:
        raise RuntimeError(f"Firmware did not start: {failure}")
    prepared = session.directory / "native-controller"
    if failure and not (prepared / "partial-reset-trace").is_file():
        raise RuntimeError(f"Unexpected preparation failure: {failure}")
    return prepared, failure


def capture(prepared, library, proms, edits, single_step):
    unit = NativeController(prepared, proms, library=library)
    events, samples, durations = [], [], []
    failure, frame = None, 0
    while frame < FRAMES:
        count = 1 if single_step and frame >= EDIT_FRAME else BLOCK
        local_edits = [(at - frame, 0, value) for at, value in edits.items() if frame <= at < frame + count]
        try:
            audio, seconds = unit.process([stimulus(i) for i in range(frame, frame + count)], local_edits)
            samples.extend(audio)
            if count == BLOCK:
                durations.append(seconds * 1000)
        except RuntimeError as error:
            failure = str(error)
        raw = unit.trace()
        for event in (Event * (len(raw) // ctypes.sizeof(Event))).from_buffer_copy(raw):
            kind = EVENTS[event.kind]
            if kind in ("parameter_start", "parameter_done", "im1", "reti", "page_select", "strobe"):
                events.append(dict(t=event.tick, slave=event.slave, kind=kind, pc=f"{event.pc:04x}",
                                   address=f"{event.address:04x}", value=event.value))
        if failure:
            break
        frame += count
    report = dict(completed_input_frames=frame, returned_pcm_frames=len(samples), error=failure,
                  peak_256_ms=max(durations), completed_256_blocks=len(durations),
                  missed_256_blocks=sum(t > 1000 * BLOCK / 48000 for t in durations),
                  pre_edit_wet_peak=[max(abs(pair[ch]) for pair in samples[EDIT_FRAME-257:EDIT_FRAME-1])
                                     for ch in (0, 1)], events=events)
    return samples, report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("library", type=Path)
    parser.add_argument("meters", type=int, choices=POSITIONS)
    args = parser.parse_args()
    directory = args.output.resolve()
    directory.mkdir(parents=True, exist_ok=True)
    # At 37 m all three requests use the same factory word. A changed Size
    # must return before later edits in the same instance can be assessed.
    edits = {EDIT_FRAME: POSITIONS[args.meters], 10240: 30 if args.meters != 4 else 31, 11264: 30}
    prepared, firmware_error = prepare(directory, edits)
    words = directory / "word-clock-input"
    words.mkdir(exist_ok=True)
    for name in ("board.state", "host.state", "host.pcode", "z80-0.state", "z80-0.pcode", "z80-1.state", "z80-1.pcode"):
        link = words / name
        if link.is_symlink():
            link.unlink()
        link.symlink_to(prepared / name)
    (words / "dab-feedback").touch()
    proms = build_proms(load_diagnostics())
    report = dict(size_m=args.meters, sample_rate=48000, requested_edits=edits, prepared=str(prepared),
                  preparation_error=firmware_error, input_impulse_frames=[0, 4096, 12288])
    with (prepared.parent / "live-bus.csv").open() as bus:
        report["last_host_boundary"] = [row for row in csv.DictReader(bus) if row["kind"] == "unclocked_pctl"]
    block_pcm, report["page_plan"] = capture(prepared, args.library, proms, edits, False)
    word_pcm, report["word_clock"] = capture(words, args.library, proms, edits, False)
    if block_pcm != word_pcm[:len(block_pcm)]:
        raise ValueError("Page and word renderers differ before their first stop")
    if report["word_clock"]["error"]:
        detail_pcm, report["word_clock_at_failure"] = capture(words, args.library, proms, edits, True)
        if word_pcm != detail_pcm[:len(word_pcm)]:
            raise ValueError("Changing block size changed the PCM preceding the stop")
        window = detail_pcm[EDIT_FRAME-1:]
        report["wet_after_edit_before_stop"] = dict(frames=len(window),
            nonzero_frames=sum(pair != (0, 0) for pair in window),
            last_stereo_words=window[-8:])
    (directory / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print(args.meters, report["word_clock"]["error"] or "render completed")


if __name__ == "__main__":
    main()
