"""Freeze one 37-to-38 m edit at the first unclocked PCTL write on the local word-clock host."""

import argparse
import csv
import ctypes
import json
import os
from pathlib import Path
import subprocess
import tempfile

from src.experimental_prom import build_proms
from src.factory_smoke import load_diagnostics
from src.native_controller import EVENTS, HOST_REGISTERS, Event, NativeController
from tools.verify_hall_size_restart import BLOCK, EDIT_FRAME, stimulus


def continue_bus(out):
    root = Path(__file__).resolve().parents[1]
    installs = Path.home() / ".local/share/rea-tools"
    headless = os.environ.get("GHIDRA_HEADLESS", str(installs / "ghidra_12.1.4_PUBLIC/support/analyzeHeadless"))
    jdk = os.environ.get("JAVA_HOME", str(installs / "jdk-21.0.12.1+1/Contents/Home"))
    console = out / "bus-console.log"
    with tempfile.TemporaryDirectory() as prefs, console.open("w") as log:
        env = dict(os.environ, JAVA_HOME=jdk, PATH=jdk+"/bin:"+os.environ["PATH"],
                   JAVA_TOOL_OPTIONS=os.environ.get("JAVA_TOOL_OPTIONS", "")+" -Duser.home="+prefs)
        subprocess.run([headless, str(root/"ghidra"), "Lexicon480L", "-process", "host-68008-v410.bin",
                        "-readOnly", "-noanalysis", "-scriptPath", str(root/"tools"), "-postScript",
                        "TraceHallPctl.java", str(out/"word-clock-input"), str(out),
                        "-log", str(out/"bus-ghidra.log")], env=env, stdout=log, stderr=subprocess.STDOUT, check=True)
    if "Hall PCTL continuation reached its first slave SRAM byte cycle" not in console.read_text():
        raise RuntimeError(f"68008 continuation failed. See {console}")
    with (out / "host-bus.csv").open() as stream:
        rows = [r for r in csv.DictReader(stream) if r["domain"] == "continuation"]
    bus = [(r["pc"], r["operation"], r["address"], r["width"], r["value"])
           for r in rows if r["operation"] not in ("instruction", "kernel_boundary")]
    expected = [("0893c4", "store", "0c0015", "1", "d"), ("08949e", "store", "04000e", "1", "10"),
                ("0894a6", "store", "0c0015", "1", "f"), ("0894c2", "object_rom_read", "08a82a", "2", ""),
                ("0894c2", "slave_write_attempt", "049b00", "2", "")]
    if bus != expected:
        raise ValueError(f"Unexpected restart bus order: {bus}")
    pcs = [r["pc"] for r in rows if r["operation"] == "instruction"]
    if len(pcs) != 18 or pcs[0] != "0894a6" or pcs[-1] != "0894c2":
        raise ValueError("Unexpected instruction path between release and first SRAM access")
    # After the first nonsequential branch, none of these distinct opcode
    # words could already be in the 68008's prefetch queue at reset release.
    fetched = pcs[pcs.index("0894f2"):]
    if len(fetched) != len(set(fetched)) or len(fetched) != 10:
        raise ValueError("Unexpected fetch path after the branch")
    min_bytes = 2 * len(fetched) + 2  # opcode words and the MOVE.W source in ROM
    report = dict(ordered_bus_events=bus, complete_instructions_between_release_and_access=len(pcs)-2,
                  counted_distinct_opcode_words=len(fetched), minimum_rom_byte_reads=min_bytes,
                  conservative_minimum_us=min_bytes/8, conservative_minimum_zclk_periods=min_bytes*12/25,
                  bound_assumption="At most one external byte per 8 MHz host clock. Additional bus time excluded.",
                  physical_audio_slot=None, dma_ack_observed=False)
    (out / "bus-verification.json").write_text(json.dumps(report, indent=2) + "\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    capture = commands.add_parser("capture", help="render one Size edit, then inspect the stopped guest")
    capture.add_argument("initial", type=Path, help="factory-state preparation report")
    capture.add_argument("coverage", type=Path, help="prior 38 m report containing the original decoded instructions")
    capture.add_argument("library", type=Path)
    capture.add_argument("output", type=Path)
    resume = commands.add_parser("resume", help="inspect the existing guest snapshot without rendering again")
    resume.add_argument("output", type=Path)
    args = parser.parse_args()
    if args.command == "resume":
        continue_bus(args.output.resolve())
        return
    initial, old = (Path(json.loads(p.read_text())["prepared"]) for p in (args.initial, args.coverage))
    out = args.output.resolve()
    bundle = out / "word-clock-input"
    bundle.mkdir(parents=True, exist_ok=True)
    changes = []
    for name in ("board", "host", "z80-0", "z80-1"):
        state = name + ".state"
        a, b = ((p / state).read_bytes() for p in (old, initial))
        if name == "host":
            prefix = len(b) - 0x100000
            if len(a) != len(b) or a[:prefix] != b[:prefix]:
                raise ValueError("Host checkpoint layout changed")
            changes = [i for i in range(0x100000) if a[prefix+i] != b[prefix+i]]
            if changes != [0xe450, 0xc0015] or any((a[prefix+i], b[prefix+i]) != (0, 15) for i in changes):
                raise ValueError("Factory state differs beyond the PCTL shadow and latch")
        elif a != b:
            raise ValueError(f"{state} differs before the edit")
        files = [(state, initial)]
        if name != "board":
            files.append((name + ".pcode", old))
        for filename, origin in files:
            link = bundle / filename
            if not link.exists():
                link.symlink_to(origin / filename)
            if link.resolve() != (origin / filename).resolve():
                raise ValueError(f"Different checkpoint already bound at {link}")
    (bundle / "dab-feedback").touch()
    unit = NativeController(bundle, build_proms(load_diagnostics()), library=args.library)
    peak = [0, 0]
    writes, returned = [], 0
    for start in range(0, EDIT_FRAME+2048, BLOCK):
        edits = [(0, 0, 31)] if start == EDIT_FRAME else []
        error = None
        try:
            pcm, _ = unit.process([stimulus(i) for i in range(start, start+BLOCK)], edits)
            returned += len(pcm)
            if start == EDIT_FRAME-BLOCK:
                peak = [max(abs(sample[ch]) for sample in pcm) for ch in (0, 1)]
        except RuntimeError as exc:
            error = str(exc)
        raw = unit.trace()
        for e in (Event * (len(raw) // ctypes.sizeof(Event))).from_buffer_copy(raw):
            kind = EVENTS[e.kind]
            if kind in ("parameter_start", "parameter_done", "reti", "page_select", "im1"):
                writes.append(dict(zclk=e.tick, kind=kind, slave=e.slave, pc=f"{e.pc:04x}", value=e.value))
        if error:
            break
    stopped = unit.snapshot(-1)
    if stopped.pc != 0x893c4 or not error or not all(peak):
        raise ValueError(f"Expected a sounding Hall stopped at the first PCTL write, found {error}")
    frozen = ctypes.string_at(stopped.ram, stopped.ram_size)
    base = (initial / "host.state").read_bytes()[-len(frozen):]
    if stopped.register_count != len(HOST_REGISTERS) or len(base) != len(frozen):
        raise ValueError("Unexpected stopped CPU layout")
    regs = dict(zip(HOST_REGISTERS, stopped.registers[:stopped.register_count]))
    if (regs["A0"], regs["D1"] & 255, frozen[0xe450], frozen[0xc0015]) != (0xc0015, 13, 13, 15):
        raise ValueError("Unexpected port, driven byte, shadow or previous latch")
    # Only writable data changed by the guest is needed for the offline bus continuation.
    # Its original code is read in place from the existing checkpoint.
    with (out / "stopped-ram.tsv").open("w") as stream:
        for address, (before, after) in enumerate(zip(base, frozen)):
            if before != after:
                if 0x20000 <= address < 0x40000 or 0x60000 <= address < 0xc0000:
                    raise ValueError("ROM differs at the stop")
                stream.write(f"{address:x}\t{after:02x}\n")
    (out / "stopped-registers.tsv").write_text("".join(f"{r}\t{v:x}\n" for r, v in regs.items()))
    last_reti = next(e["zclk"] for e in reversed(writes) if e["kind"] == "reti")
    if len([e for e in writes if e["kind"] == "parameter_start"]) != 1:
        raise ValueError("Expected exactly one Size command")
    report = dict(sample_rate=48000, block=BLOCK, edits=[[EDIT_FRAME, 0, 31]], pre_edit_wet_peak=peak,
                  returned_pcm_frames=returned, failed_block_start=start, error=error,
                  changed_factory_addresses=[hex(a) for a in changes], prepared=str(initial),
                  frozen_pc=hex(stopped.pc), previous_latch=frozen[0xc0015], shadow=frozen[0xe450],
                  pending_write=regs["D1"] & 255, host_cursor=stopped.tick, last_reti=last_reti,
                  cursor_delta_since_reti=stopped.tick-last_reti,
                  model_audio_frame_and_slot=divmod(stopped.tick, 80), events=writes)
    (out / "stop.json").write_text(json.dumps(report, indent=2) + "\n")
    continue_bus(out)
    print(f"One edit; PCTL {frozen[0xc0015]:02x} -> {regs['D1'] & 255:02x}, model cursor {stopped.tick}")


if __name__ == "__main__":
    main()
