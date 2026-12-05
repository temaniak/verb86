"""Recheck a serial sample of the factory PCM report with the arm64 HSP."""

import argparse
from hashlib import sha256
import json
from pathlib import Path

from src.experimental_prom import build_proms
from src.experimental_render import pcm24
from src.factory_smoke import load_diagnostics, render_pair
from src.native_hsp import MAX_FRAMES, NativeHspStream


PROGRAMS = ("1.1", "2.1", "6.2", "8.1", "11.1", "13.1", "15.1", "16.1", "17.0")


def samples(path, setting, stimulus, frames):
    pages = tuple((path / f"hsp{slave}-{setting}.wcs").read_bytes() for slave in range(2))
    stream = NativeHspStream(pages, build_proms(load_diagnostics()), extend=True)
    silence = ((0, 0),) * MAX_FRAMES
    result = []
    for frame in range(0, frames, MAX_FRAMES):
        size = min(MAX_FRAMES, frames - frame)
        inputs = (stimulus,) + silence[:size - 1] if frame == 0 else silence[:size]
        result.extend(stream.frames(pages, pages, inputs))
    return tuple(result)


def check_factory_entry(entry, stimulus, frames):
    path = Path(entry["capture"])
    stock = samples(path, "stock", stimulus, frames)
    silence = samples(path, "stock", (0, 0), frames)
    digest = sha256(pcm24(stock)).hexdigest()
    if digest != entry["pcm_sha256"]:
        expected, _ = render_pair(path, "stock", load_diagnostics(), frames)
        first = next(i for i, (new, old) in enumerate(zip(stock, expected)) if new != old)
        raise ValueError(f"{entry['slot']} first difference at frame {first}: {stock[first]} vs {expected[first]}")
    if any(left or right for left, right in silence) != entry["silence_nonzero"]:
        raise ValueError(f"{entry['slot']} silence differs")
    changed = entry.get("changed_pcm_frames")
    edit_digest = None
    if changed is not None and entry["parameter"] == "wcs-changed":
        edit = samples(path, "edited", stimulus, frames)
        expected, _ = render_pair(path, "edited", load_diagnostics(), frames)
        if edit != expected:
            first = next(i for i, (new, old) in enumerate(zip(edit, expected)) if new != old)
            raise ValueError(f"{entry['slot']} edit differs at frame {first}: {edit[first]} vs {expected[first]}")
        if sum(a != b for a, b in zip(stock, edit)) != changed:
            raise ValueError(f"{entry['slot']} changed frame count differs")
        edit_digest = sha256(pcm24(edit)).hexdigest()
    return {"slot": entry["slot"], "name": entry["name"], "algorithm": entry["algorithm"],
            "frames": frames, "stock_pcm_sha256": digest, "edited_pcm_sha256": edit_digest,
            "parameter_changed_frames": changed}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--program", action="append")
    args = parser.parse_args(argv)
    report = json.loads(args.reference.read_text())
    entries = {entry["slot"]: entry for entry in report["programs"] if entry.get("input_sensitive")}
    if not all(name in entries for name in (args.program or PROGRAMS)):
        parser.error("The sample requires previous input-sensitive two-HSP PCM results")
    checked = []
    for name in args.program or PROGRAMS:
        entry = entries[name]
        frames = entry.get("pcm_frames", report["frames_per_stimulus"])
        checked.append(check_factory_entry(entry, tuple(report["stimulus"]), frames))
        print(f"{name} {entry['name']}: matched", flush=True)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps({"reference": str(args.reference), "programs": checked}, indent=2) + "\n")


if __name__ == "__main__":
    main()
