"""Verify the original vector installer on the saved Large Hall 37 -> 38 m case."""

import argparse
import ctypes
import hashlib
import json
import os
from pathlib import Path
import struct
import tempfile

from src.experimental_prom import build_proms
from src.factory_smoke import load_diagnostics
from src.native_controller import NativeController
from tools.prepare_native_controller import prepare
from tools.verify_hall_irq_phase import STAGE, check, rows, run_guest
from tools.verify_hall_size_restart import BLOCK, EDIT_FRAME, stimulus


def memory(state):
    data = (state/"host.state").read_bytes()
    check(struct.unpack_from(">I", data, len(data)-0x100004)[0] == 0x100000, "Invalid 68008 checkpoint")
    return data[-0x100000:]


def low_ram(data):
    return {f"{a:04x}": data[a:a+n].hex() for a, n in [(0x80,4),(0x100,4),(0x108,4),(0x51c,2)]}


def render(bundle, proms, library, edit):
    board = NativeController(bundle, proms, library=library)
    samples = []
    checkpoints = {}
    error = None
    for frame in range(0, EDIT_FRAME+1024, BLOCK):
        if frame in (0, EDIT_FRAME):
            state = board.snapshot(-1)
            checkpoints[str(frame)] = low_ram(ctypes.string_at(state.ram, 0x520))
        try:
            data, _ = board.process([stimulus(i) for i in range(frame, frame+BLOCK)],
                                    [(0, 0, 31)] if edit and frame == EDIT_FRAME else [])
        except RuntimeError as exc:
            error = str(exc)
            break
        samples.extend(data)
    state = board.snapshot(-1)
    frozen = ctypes.string_at(state.ram, state.ram_size)
    checkpoints["end"] = low_ram(frozen)
    return samples, frozen, dict(error=error, failed_block_start=frame if error else None,
                                 host_pc=hex(state.pc), host_zclk=state.tick,
                                 completed_frames=len(samples), low_ram=checkpoints)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stage", type=Path, default=STAGE)
    parser.add_argument("--prepare", action="store_true", help="Regenerate the 1-frame patched Hall startup")
    args = parser.parse_args()
    stage = args.stage.resolve()
    out = stage/"hall-kernel-root-v410"
    out.mkdir(parents=True, exist_ok=True)
    prep = out/"patched-preparation"
    if args.prepare or not (prep/"report.json").is_file():
        with tempfile.TemporaryDirectory() as prefs:
            old_opts = os.environ.get("JAVA_TOOL_OPTIONS")
            os.environ["JAVA_TOOL_OPTIONS"] = (old_opts or "") + " -Duser.home=" + prefs
            try:
                prepare("1.1", prep, 1, [])
            finally:
                if old_opts is None:
                    del os.environ["JAVA_TOOL_OPTIONS"]
                else:
                    os.environ["JAVA_TOOL_OPTIONS"] = old_opts
    fixed = Path(json.loads((prep/"report.json").read_text())["prepared"])
    probe = stage/"hall-pctl-38-v410/probe"
    old = probe/"word-clock-input"
    candidate_paths = stage/"larc-all-v410/candidate/Lexicon480LProbe.component/Contents/Resources/prepared-paths.txt"
    working = Path(candidate_paths.read_text().splitlines()[0])
    archived, patched = memory(old), memory(fixed)
    check(archived[0x400:] == patched[0x400:], "Fresh host RAM differs outside the vector table")
    check(all((old/n).read_bytes() == (fixed/n).read_bytes() for n in
              ("z80-0.state", "z80-1.state", "board.state")), "Non-host boot state differs")
    check(archived[0x100:0x104] == bytes(4) and patched[0x100:0x104] == patched[0x60100:0x60104],
          "Unexpected kernel configuration slot")
    proms = build_proms(load_diagnostics())
    library = stage/"hall-size-v410/native-build/liblex480_controller.dylib"
    with tempfile.TemporaryDirectory() as temp:
        # Reuse the archived decoded Size path and both HSPs. Only host.state
        # comes from the staged startup generated with the one-line boot fix.
        bundle = Path(temp)
        for file in old.iterdir():
            (bundle/file.name).symlink_to(fixed/"host.state" if file.name == "host.state" else file)
        baseline, _, control = render(old, proms, library, False)
        original, _, before = render(old, proms, library, True)
        repaired, frozen, after = render(bundle, proms, library, True)
    check(control["error"] is None and len(baseline) > len(original), "Unedited Hall control did not continue")
    check(before["error"] and "clocked HSP reset edge" in before["error"] and
          after["error"] == before["error"] and before["host_pc"] == after["host_pc"] == "0x893c4",
          "Size no longer stops at the archived boundary; inspect post-edit audio")
    check(original == repaired and baseline[:EDIT_FRAME-1] == original[:EDIT_FRAME-1], "Different pre-stop PCM")
    check(after["low_ram"]["0"] == after["low_ram"]["end"], "One of the inspected root fields changed")
    stop = json.loads((probe/"stop.json").read_text())
    tail = original[EDIT_FRAME-1-BLOCK:EDIT_FRAME-1]
    peak = [max(abs(sample[ch]) for sample in tail) for ch in range(2)]
    check(len(original) == stop["returned_pcm_frames"] and peak == stop["pre_edit_wet_peak"] and
          after["host_zclk"] == stop["host_cursor"], "Different archived edit or timing")
    with (out/"patched-stop-ram.tsv").open("w") as stream:
        for a, (start, end) in enumerate(zip(patched, frozen)):
            if start != end:
                check(a < 0x20000 or 0x40000 <= a < 0x60000 or a >= 0xc0000, "ROM changed")
                stream.write(f"{a:x}\t{end:02x}\n")
    run_guest(probe, out, script="TraceHallKernelRoot.java", extra=(working, fixed),
              success="Hall kernel root comparison complete")
    trace = rows(out/"kernel-entry.csv")
    by_arm = {arm: {r["operation"]: r["value"] for r in trace if r["arm"] == arm}
              for arm in ("working_candidate","archived_stop","patched_start","patched_stop","boot_mask_reference")}
    check(by_arm["working_candidate"] == by_arm["archived_stop"] == {"irq2_vector": "00000000"},
          "Archived IRQ entry differs")
    expected = dict(irq2_vector="000673ae", trap0_vector="00060118", configuration="0006703e",
                    workspace="00000422", loaded_sr="00000000")
    check(by_arm["patched_start"] == by_arm["patched_stop"] == expected, "Patched IRQ entry differs")
    check(by_arm["boot_mask_reference"] == dict(expected, loaded_sr="00002700") and
          any(r["operation"] == "kernel_sr_store" and r["pc"] == "060f96" and r["address"] == "00051c"
              and r["value"] == "00002700" for r in trace), "Different original kernel mask or writer")
    vector_writes = {r["address"]: r["value"] for r in trace if r["operation"] == "vector_store"}
    check(vector_writes == {"000080":"00060118","000100":"0006703e","000108":"000673ae"},
          "Unexpected stores in the original vector installer")
    report = dict(sample_rate=48000, block=BLOCK, edits=[[EDIT_FRAME, 37, 38]],
                  prepared=str(fixed), working_au_prepared=str(working),
                  changed_initial_ram_bytes=sum(a != b for a,b in zip(archived,patched)),
                  initial_ram_identical_from="0x0400", original_vector_writes=vector_writes,
                  irq_prefix=by_arm, unedited_37m=control, original_38m=before, patched_38m=after,
                  pre_edit_wet_peak=peak, identical_completed_edit_frames=len(original),
                  signed_18bit_in_stereo_s32le_sha256=hashlib.sha256(
                      b"".join(struct.pack("<ii", *s) for s in original)).hexdigest(),
                  post_restart_wet_verified=False)
    path = out/"kernel-root-report.json"
    path.write_text(json.dumps(report, indent=2)+"\n")
    print(path)


if __name__ == "__main__":
    main()
