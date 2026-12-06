"""Build a private AU from independently booted V4.10 factory records."""
import argparse
import gzip
import hashlib
import json
import os
import plistlib
from pathlib import Path
import shutil
import struct
import subprocess

from src.catalog import ROOT, Rom, load_catalog
from src.experimental_prom import build_proms
from src.factory_smoke import load_diagnostics
from src.native_hsp import NativeProms
from tools.build_larc_scales import factory_only_positions, generate
from tools.pack_pcode import PcodePack
from tools.verify_hall_irq_phase import run_guest
from tools.verify_hall_reset_clock import join_code

STAGE = ROOT / "analysis/local/controller-aot-v410"
OUT = STAGE / "factory-reverbs-v410"
CANDIDATE = OUT / "program-1.12.0"
PREVIOUS = OUT / "program-1.11.0"
CINEOL_JUCE = ROOT.parent / "cineol-float/build/float-mac/_deps/juce-src"
BASE = STAGE / "hall-size-tail-quality-v410/logic-audition-1.4.2/candidate/Lexicon480LProbe.component"
CAPTURES = ROOT / "analysis/local/corpus-live-v410/stream-corpus.json"
MEMORY = 0x100000
EXTENDED_MAPS = {103: ("11.1", "--random-hall"), 104: ("13.1", "--ambience")}
DAB_CAPTURES = ROOT / "analysis/local/dabrd-v410/final/report.json"
DISTRESSION_CAPTURES = ROOT / "analysis/local/catalog-audit-au-v410/distression-prep/ready.json"
EFFECTS_CAPTURES = ROOT / "analysis/local/effects-au-v410/sources.json"
PANORAMA_CAPTURE = ROOT / "analysis/local/catalog-audit-au-v410/panorama-capture/9.0/native-controller"
PITCH_CAPTURES = ROOT / "analysis/local/followup-v410/pitch/pitch-sources.json"
PITCH_LARC = ROOT / "analysis/local/pitch-au-v410/larc-8.3"
PRIME_TIME = ROOT / "analysis/local/prime-time-edits-v410"
DOPPLER = ROOT / "analysis/local/doppler-au-v410/larc-8.8"
DOPPLER_PROM = ROOT / "analysis/local/doppler-prom-v410"
MASTERING = ROOT / "analysis/local/mastering-au-v410"
MASTERING_CAPTURES = ROOT / "analysis/local/followup-v410/prom/mastering-sources.json"
Z80_ROM_RANGES = ((0, 0x27), (0x29, 0x2a), (0x2c, 0x39), (0x3b, 0xb00))
BUILTINS = {0x03: "6.2", 0x25: "15.1", 0x69: "10.1", 0x6a: "14.9", 0x6b: "16.1",
            0x78: "17.9", 0x89: "17.0", 0x04: None, 0x05: "5.1", 0x13: "9.0", 0x12: "8.3", 0x0b: "8.8"}
PARAMETRIC_EQ = {0x32: "9.7", 0x70: "9.9"}
MASTERING_PREVIEW = {0x0f: "9.2", 0x82: "9.3", **PARAMETRIC_EQ}
EQ_CAPTURE = ROOT / "analysis/local/verb86-eq-host-investigation"
ALGORITHM_NAMES = {
    0x02: "Hall", 0x03: "Twin Delays", 0x04: "In / Out", 0x05: "Effects", 0x06: "Room / Plate",
    0x0b: "Doppler", 0x0f: "Stereo Adjust", 0x12: "Pitch Effects", 0x13: "Panorama", 0x25: "Prime Time III",
    0x32: "Stereo Parametric EQ", 0x70: "Mono Parametric EQ",
    0x67: "Random Hall", 0x68: "Ambience", 0x69: "Compressor", 0x6a: "Frequency Distression",
    0x6b: "Frequency Dynamics", 0x78: "Pink Noise", 0x82: "PONS Adjust", 0x89: "Binaural Simulator",
}


def extended_maps(source):
    layouts = {}
    script_files = [ROOT / "tools" / n for n in ("ReadLarc.java", "CachedPcodeCpu.java")]
    for role, (slot, flag) in EXTENDED_MAPS.items():
        path = OUT / "random-ambience-probes" / f"larc-{slot}"
        path.mkdir(parents=True, exist_ok=True)
        extra = (source["14.7"],) if role == 104 else ()
        stamp = hashlib.sha256(b"".join(p.read_bytes() for p in
                               [*script_files, source[slot] / "host.state", *(p / "host.state" for p in extra)])).hexdigest()
        marker = path / "inputs.sha256"
        if not marker.exists() or marker.read_text() != stamp:
            run_guest(source[slot], path, script="ReadLarc.java", extra=(flag, *extra), success="Reverb LARC displays complete")
            marker.write_text(stamp)
        layouts[role] = path
    return layouts


def pitch_map(capture, descriptor):
    PITCH_LARC.mkdir(parents=True, exist_ok=True)
    files = [ROOT / "tools/ReadLarc.java", ROOT / "tools/CachedPcodeCpu.java", capture / "host.state"]
    stamp = hashlib.sha256(b"".join(path.read_bytes() for path in files)).hexdigest()
    marker = PITCH_LARC / "inputs.sha256"
    if not marker.exists() or marker.read_text() != stamp:
        run_guest(capture, PITCH_LARC, script="ReadLarc.java", extra=("--algorithm", "0x12", hex(descriptor)),
                  success="Algorithm LARC displays complete")
        marker.write_text(stamp)
    return PITCH_LARC


def prime_time_code(capture):
    files = [ROOT / "tools/ReadPrimeTimeZ80.java", ROOT / "tools/CachedPcodeCpu.java", capture / "z80-0.state"]
    stamp = hashlib.sha256(b"".join(path.read_bytes() for path in files)).hexdigest()
    marker = PRIME_TIME / "inputs.sha256"
    code = PRIME_TIME / "z80-controls.pcode"
    PRIME_TIME.mkdir(parents=True, exist_ok=True)
    if not code.is_file() or not marker.exists() or marker.read_text() != stamp:
        run_guest(capture, PRIME_TIME, script="ReadPrimeTimeZ80.java", success="Prime Time III Z80 translation complete")
        marker.write_text(stamp)
    return code


def doppler_map(capture, descriptor):
    DOPPLER.mkdir(parents=True, exist_ok=True)
    files = [ROOT / "tools" / name for name in ("ReadLarc.java", "ReadDopplerZ80.java", "CachedPcodeCpu.java")]
    files.extend(capture / name for name in ("host.state", "z80-1.state"))
    stamp = hashlib.sha256(b"".join(path.read_bytes() for path in files)).hexdigest()
    marker = DOPPLER / "inputs.sha256"
    if not marker.is_file() or marker.read_text() != stamp:
        run_guest(capture, DOPPLER, script="ReadLarc.java", extra=("--algorithm", "0x0b", hex(descriptor)),
                  success="Algorithm LARC displays complete")
        run_guest(capture, DOPPLER, script="ReadDopplerZ80.java", success="Doppler Z80 translation complete")
        marker.write_text(stamp)
    return DOPPLER


def mastering_map(capture, slot, algorithm, descriptor):
    output = MASTERING / f"larc-{slot}"
    output.mkdir(parents=True, exist_ok=True)
    files = [ROOT / "tools/ReadLarc.java", ROOT / "tools/CachedPcodeCpu.java", capture / "host.state"]
    stamp = hashlib.sha256(b"".join(path.read_bytes() for path in files)).hexdigest()
    marker = output / "inputs.sha256"
    if not marker.is_file() or marker.read_text() != stamp:
        run_guest(capture, output, script="ReadLarc.java", extra=("--algorithm", hex(algorithm), hex(descriptor)),
                  success="Algorithm LARC displays complete")
        marker.write_text(stamp)
    return output


def mastering_proms(baseline):
    # Keep the existing known rows and add the wider sequencer only to
    # the programs in the local Mastering probe.
    table = list(struct.unpack("<2048H", baseline))
    diagnostics = load_diagnostics()
    regular, _ = NativeProms(build_proms(diagnostics)).images()
    wide, _ = NativeProms(build_proms(diagnostics, wide_multiply=True)).images()
    for i, (before, after) in enumerate(zip(regular, wide)):
        if before != after and table[i] > 0xff:
            table[i] = after
    return struct.pack("<2048H", *table)


def verify_record(rom, program, path):
    count = program["parameters"]
    record = rom.read(program["address"], 16 + 2 * count)
    if (path / "board.state").read_bytes()[12:] != record:
        raise ValueError(f"{program['slot']} captured a different factory record")
    memory = (path / "host.state").read_bytes()[-MEMORY:]
    if memory[0xbba2:0xbba2+2*count] != record[16:] or memory[0xbe70:0xbe72] != record[:2]:
        raise ValueError(f"{program['slot']} differs from the active guest parameter bank")
    return list(struct.unpack(f">{count}H", record[16:]))


def larc_controls(rom, descriptor):
    layout = rom.integer(descriptor + 22, 4)
    if not layout:
        return {}
    table = rom.integer(descriptor + 10, 4)
    pos = layout + 6
    result = {}
    for _ in range(rom.integer(layout+4, 1)):
        pos += 4
        for _ in range(6):
            name = rom.integer(pos, 4)
            if name and rom.integer(pos + 4, 1) != 4:
                index = rom.integer(pos + 6)
                handler = rom.integer(table + 2 + 4*index, 4)
                result[index] = (rom.read(name, 24), rom.read(pos+4, 10), rom.read(handler, 10))
            pos += 14
    return result


def prepare(path, source, control, hall, common_code):
    path.mkdir(exist_ok=True)
    image = bytearray((source / "host.state").read_bytes())
    # The V4.10 IRQ vectors, ready driver mailbox and PCTL idle latch were
    # captured separately during Hall bring-up. Preserve every patch's own
    # CPU registers, sample RAM, factory parameter bank and both Z80s.
    prefix = len(image) - MEMORY
    for start, stop in ((0, 0x400), (0xe408, 0xe474), (0xc0015, 0xc0016)):
        region = slice(prefix + start, prefix + stop)
        if image[region] != control[region]:
            raise ValueError(f"{source} has different driver startup at {start:x}")
        image[region] = hall[region]
    (path / "host.state").write_bytes(image)
    for name in ("board.state", "z80-0.state", "z80-1.state"):
        dest = path / name
        if not dest.exists():
            dest.symlink_to(source / name)
    for name, target in common_code.items():
        dest = path / name
        if not dest.exists():
            dest.symlink_to(target)


def build_bank_menu(out, banks, manifest):
    # Iterate the physical ROM slots (1–9, then 0). The flat AU Program
    # indices are a separate published mapping and retain their old values.
    available = {p["slot"]: dict(title=f"{p['slot']} {p['name']}", slot=p["slot"],
                                 key=int(p["slot"].split(".")[1]), algorithm=p["algorithm"],
                                 number=p["number"], program_index=i) for i, p in enumerate(manifest)}
    rows = []
    for bank in banks:
        programs = [available[slot] for slot in bank["slots"] if slot in available]
        if programs:
            rows.append(dict(bank=bank["bank"], label=f"{bank['bank']} {bank['name']}", programs=programs))
    if sum(len(bank["programs"]) for bank in rows) != len(manifest):
        raise ValueError("Every published preset must occur in the ROM bank menu")
    lines = []
    for row in rows:
        lines.append(f"const BrowserProgram bank{row['bank']}[] = {{")
        lines.extend(f"    {{{p['number']}, {p['key']}, {p['algorithm']}, CFSTR({json.dumps(p['title'])})}},"
                     for p in row["programs"])
        lines.append("};")
    lines.append("const BrowserBank browserBanks[] = {")
    lines.extend(f"    {{{r['bank']}, CFSTR({json.dumps(r['label'])}), bank{r['bank']}}}," for r in rows)
    lines.append("};")
    (out / "factory-banks.inc").write_text("\n".join(lines) + "\n")
    (out / "bank-menu.json").write_text(json.dumps(rows, indent=2) + "\n")


def build_larc_pages(out, rom, descriptors, algorithms, ids):
    layouts = {}
    lines = []
    for alg in sorted(algorithms):
        layout = rom.integer(descriptors[alg] + 22, 4)
        # In/Out has no ROM faders. A blank panel keeps the normal bank and
        # algorithm pickers usable while it routes the original signal.
        pages = [] if layout else [[None] * 6]
        for page in range(rom.integer(layout + 4, 1) if layout else 0):
            address = layout + 6 + 88 * page
            names = rom.read(rom.integer(address, 4), 24).decode("ascii")
            faders = []
            for col in range(6):
                entry = address + 4 + 14 * col
                if not rom.integer(entry, 4):
                    faders.append(None)
                    continue
                if rom.integer(entry + 4, 1) == 4:
                    # The other action selectors are display-only MIDI readouts.
                    action = {0x12: ("pitch-sync", "SNC", "Play Sync"),
                              0x0b: ("doppler-play", "PLAY", "Play Doppler")}.get(alg)
                    faders.append(dict(zip(("action", "label", "title"), action))
                                  if action and rom.integer(entry + 8) == 0 else None)
                    continue
                index = rom.integer(entry + 6)
                start = 4*col + int(names.startswith("["))
                short = names[start:start + (4 if alg == 0x0b else 3)].strip("[] ")
                # The shared PRE-ECHO headings cover multiple fader positions.
                if "PRE-ECHO" in names and 7 <= index <= 18:
                    short = f"{'LV' if index % 2 == 0 else 'DL'}{(index - 7) // 2 + 1}"
                elif "PRE-ECHO" in names and alg == 103:
                    short = names[-7:].split()[col - 4]
                faders.append(dict(id=ids[alg, index], label=short))
            pages.append(faders)
        layouts[alg] = pages
        lines.append(f"constexpr LarcPage pages{alg}[] = {{")
        for page in pages:
            items = []
            for fader in page:
                if not fader:
                    items.append('{larc::invalid, ""}')
                elif fader.get("action"):
                    items.append(f"{{larc::invalid, {json.dumps(fader['label'])}, {json.dumps(fader['title'])}}}")
                else:
                    items.append(f"{{{fader['id']}, {json.dumps(fader['label'])}}}")
            lines.append("    {{" + ", ".join(items) + "}},")
        lines.append("};")
    lines.append("constexpr BrowserLayout browserLayouts[] = {")
    lines.extend(f"    {{{alg}, pages{alg}, {json.dumps(ALGORITHM_NAMES[alg])}}}," for alg in layouts)
    lines.append("};")
    (out / "factory-pages.inc").write_text("\n".join(lines) + "\n")
    (out / "larc-pages.json").write_text(json.dumps(layouts, indent=2) + "\n")


def pack_runtime(resources, manifest):
    # Strip the CPU ROM regions from the warm snapshots, so the user-supplied
    # chips are the only source of those bytes when a processor is created.
    host = (ROOT / "roms/host-68008-v410.bin").read_bytes()
    z80 = (ROOT / "roms/hsp-z80-v410.bin").read_bytes()
    chips = ((0x20000, 0x30000), (0x60000, 0x80000), (0x80000, 0xa0000), (0xa0000, 0xc0000))
    runtime = resources / "prepared"
    code = runtime / "code"
    code.mkdir(parents=True, exist_ok=True)
    pack = PcodePack(code)
    paths = []

    def link_asset(link, asset):
        target = Path("../code") / asset.name
        if not link.is_symlink() or link.readlink() != target:
            link.unlink(missing_ok=True)
            link.symlink_to(target)

    def remove_rom(path, memory_size, start, data, ranges):
        state = bytearray(path.read_bytes())
        prefix = len(state) - memory_size
        if prefix < 0:
            raise ValueError(f"Truncated snapshot {path}")
        for lo, hi in ranges:
            region = slice(prefix + lo, prefix + hi)
            if state[region] != data[lo-start:hi-start]:
                raise ValueError(f"Snapshot {path} differs from ROM 4.10 in {lo:x}–{hi:x}")
            state[region] = bytes(hi-lo)
        return state

    for preset in manifest:
        source = Path(preset["prepared"])
        folder = runtime / preset["slot"]
        folder.mkdir(exist_ok=True)
        for name in ("host", "z80-0", "z80-1"):
            ranges = Z80_ROM_RANGES
            if preset["algorithm"] == 0x0f and name == "z80-0":
                image = (source / "z80-0.state").read_bytes()[-0x10000:]
                if image[0x0c:0x0f] != bytes(3) or z80[0x0c:0x0f] != b"\x32\x00\x40":
                    raise ValueError(f"{preset['slot']} has an unexpected Stereo Adjust PGSEL overlay")
                ranges = ((0, 0x0c), (0x0f, 0x27), *ranges[1:])
            if preset["algorithm"] in (0x32, 0x70):
                # The Z80 loader uses ten 8-byte SRAM records at 07cd.
                ranges = (*ranges[:-1], (0x3b, 0x7cd), (0x81d, len(z80)))
            state = (remove_rom(source / f"{name}.state", MEMORY, 0x20000, host, chips) if name == "host"
                     else remove_rom(source / f"{name}.state", 0x10000, 0, z80, ranges))
            (folder / f"{name}.state.gz").write_bytes(gzip.compress(state, compresslevel=5, mtime=0))
            pcode = pack.add((source / f"{name}.pcode").resolve())
            link_asset(folder / f"{name}.pcode.gz", pcode)
        for name in ("board.state", "dab-feedback"):
            if (source / name).is_file():
                shutil.copyfile(source / name, folder / name)
        if preset.get("stream_word_clock"):
            (folder / "dab-feedback").touch()
        clock = source / "reset-clock.txt"
        if clock.is_file():
            data = clock.read_bytes()
            shared = code / f"reset-clock-{hashlib.sha256(data).hexdigest()}.txt"
            if not shared.exists():
                shared.write_bytes(data)
            link_asset(folder / clock.name, shared)
        path = str(folder.relative_to(resources))
        preset["runtime_cache"] = path
        paths.append(path)
    pack.write()
    (resources / "prepared-paths.txt").write_text("\n".join(paths) + "\n")


def build(out, additional=None, juce_source=None, arm64_profile=None, builtin_ids=None):
    juce = (juce_source or CINEOL_JUCE).resolve()
    project = juce / "CMakeLists.txt"
    if not project.is_file() or "project(JUCE VERSION 8.0.14 " not in project.read_text():
        raise ValueError(f"Set --juce-source to a local JUCE 8.0.14 source tree (looked in {juce})")
    if arm64_profile is not None:
        arm64_profile = arm64_profile.resolve()
        if not arm64_profile.is_file():
            raise ValueError(f"Missing emulator profile {arm64_profile}")
    resources = BASE / "Contents/Resources"
    hall, delay = map(Path, (resources / "prepared-paths.txt").read_text().splitlines())
    catalog = load_catalog()
    rom = Rom(ROOT / "roms/host-68008-v410.bin")
    descriptors = {a["id"]: a["descriptor"] for a in catalog["algorithms"]}
    hall_larc = larc_controls(rom, descriptors[2])
    by_slot = {p["slot"]: p for p in catalog["programs"]}
    if additional is None:
        # Keep the two 06 presets at their published Program positions.
        released = ("2.1", "4.1")
        additional = [*released, *(p["slot"] for p in catalog["programs"]
                                   if p["algorithm"] == 6 and p["slot"] not in released)]
        for alg in EXTENDED_MAPS:
            additional.extend(p["slot"] for p in catalog["programs"] if p["algorithm"] == alg)
    source = {p["slot"]: Path(p["preparation"]["prepared"]) for p in json.loads(CAPTURES.read_text())["programs"]
              if p.get("preparation", {}).get("prepared")}
    source.update({p["slot"]: Path(p["preparation"]["prepared"])
                   for p in json.loads(DAB_CAPTURES.read_text())["programs"] if p.get("status") == "audio"})
    builtin_ids = tuple(BUILTINS) if builtin_ids is None else tuple(builtin_ids)
    families = {**BUILTINS, **MASTERING_PREVIEW}
    if len(set(builtin_ids)) != len(builtin_ids) or any(alg not in families for alg in builtin_ids):
        raise ValueError("Choose distinct supported built-in algorithm IDs")
    mastering = any(alg in MASTERING_PREVIEW for alg in builtin_ids)
    source.update({slot: EQ_CAPTURE / "dma-input" / slot for alg, slot in PARAMETRIC_EQ.items() if alg in builtin_ids})
    if 0x0f in builtin_ids:
        source.update({slot: Path(path) for slot, path in json.loads(MASTERING_CAPTURES.read_text()).items()})
    if 0x6a in builtin_ids:
        source.update({slot: Path(path) for slot, path in json.loads(DISTRESSION_CAPTURES.read_text()).items()})
    if 0x05 in builtin_ids:
        source.update({slot: Path(path) for slot, path in json.loads(EFFECTS_CAPTURES.read_text()).items()})
    if 0x13 in builtin_ids:
        source["9.0"] = PANORAMA_CAPTURE
    if 0x12 in builtin_ids:
        source.update({slot: Path(path) for slot, path in json.loads(PITCH_CAPTURES.read_text()).items()})
    # Keep every existing Program coordinate, then append the new ROM slots
    # in release order. The bank browser still uses physical ROM slot order.
    builtin_slots = [p["slot"] for alg in builtin_ids for p in catalog["programs"]
                     if p["algorithm"] == alg and p["slot"] != "6.2"
                     and (alg not in PARAMETRIC_EQ or p["slot"] == PARAMETRIC_EQ[alg])]
    streamed = set(builtin_slots)
    slots = ["1.1", "6.2", *(p["slot"] for p in catalog["programs"] if p["algorithm"] == 2 and p["slot"] != "1.1"),
             *additional, *builtin_slots]
    if len(set(slots)) != len(slots) or any(by_slot[s]["algorithm"] not in (6, *EXTENDED_MAPS) for s in additional):
        raise ValueError("Additional slots must be distinct factory programs on descriptors 06, 67, 68")
    maps = extended_maps(source) if any(by_slot[s]["algorithm"] in EXTENDED_MAPS for s in slots) else None
    other_maps = {alg: pitch_map(source["8.3"], descriptors[alg]) if alg == 0x12
                  else doppler_map(source["8.8"], descriptors[alg]) if alg == 0x0b
                  else mastering_map(source[families[alg]], families[alg], alg, descriptors[alg])
                  if alg in MASTERING_PREVIEW
                  else ROOT / "analysis/local/new-larc-v410/maps" / BUILTINS[alg]
                  for alg in builtin_ids if alg != 3 and families[alg] is not None}
    prime_code = prime_time_code(source["15.1"]) if 0x25 in builtin_ids else None
    ambience_factory_only = factory_only_positions(maps[104]) if maps else {}
    contents = out / "Lexicon480LProbe.component/Contents"
    bundle_resources = contents / "Resources"
    bundle_resources.mkdir(parents=True, exist_ok=True)
    binary = contents / "MacOS/Lexicon480LProbe"
    binary.parent.mkdir(exist_ok=True)
    inputs = out / "prepared"
    inputs.mkdir(exist_ok=True)
    control = (source["1.1"] / "host.state").read_bytes()
    hall_image = (hall / "host.state").read_bytes()
    common = {name: hall / name for name in ("host.pcode", "z80-0.pcode", "z80-1.pcode", "dab-feedback", "reset-clock.txt")}
    entries, manifest = [], []
    for slot in slots:
        p = by_slot[slot]
        words = verify_record(rom, p, source[slot])
        alg = p["algorithm"]
        if alg == 0x0f:
            # LARC shows three live words beyond the eighteen-word factory record.
            memory = (source[slot] / "host.state").read_bytes()[-MEMORY:]
            words.extend(struct.unpack_from(">3H", memory, 0xbba2 + 2 * len(words)))
        board = int(alg == 3)
        family = 0 if alg in (2, 3, 6) else alg
        controls = larc_controls(rom, descriptors[alg])
        if not board and not family and any(hall_larc.get(i) != value for i, value in controls.items()):
            raise ValueError(f"{slot} needs distinct LARC parameter mapping")
        extra_words = {}
        if family:
            for index, (_, _, handler) in controls.items():
                positions = int.from_bytes(handler[8:10], "big")
                if words[index] < positions:
                    continue
                extra = ambience_factory_only.get(index) if family == 104 else None
                if not extra or extra[0] != words[index]:
                    raise ValueError(f"{slot} word {index} lies outside the supported ROM positions")
                extra_words[index] = dict(word=extra[0], display=extra[1], au_value=positions)
        mask = sum(1 << i for i in controls)
        if slot in ("1.1", "6.2"):
            path = delay if board else hall
            verify_record(rom, p, path)
        elif slot in streamed:
            # Keep each program's captured board state and WCS path. The
            # reverb-specific reset script applies only to the 02/06/67/68 path.
            path = source[slot]
            if alg in (0x0b, 0x12, 0x25, *MASTERING_PREVIEW):
                path = inputs / slot
                path.mkdir(exist_ok=True)
                if alg == 0x25:
                    overrides = {f"z80-{i}.pcode": [prime_code] for i in range(2)}
                else:
                    overrides = {"host.pcode": [source[families[alg]] / "host.pcode",
                                                 other_maps[alg] / "host-controls.pcode"]}
                    if alg == 0x0b:
                        overrides["z80-1.pcode"] = [other_maps[alg] / "z80-controls.pcode"]
                for name in ("board.state", "host.state", "z80-0.state", "z80-1.state",
                             "host.pcode", "z80-0.pcode", "z80-1.pcode"):
                    link = path / name
                    target = (source[slot] / name).resolve()
                    if name in overrides:
                        if link.is_symlink():
                            link.unlink()
                        join_code(link, [target, *overrides[name]])
                    elif not link.is_symlink() or link.readlink() != target:
                        link.unlink(missing_ok=True)
                        link.symlink_to(target)
        else:
            path = inputs / slot
            prepare(path, source[slot], control, hall_image, common)
            # Include guest code actually reached during preparation of this
            # algorithm. Identical instruction tables are shared on disk.
            for name in ("host.pcode", "z80-0.pcode", "z80-1.pcode"):
                fixture = source[slot] / name
                tables = [hall / name, fixture]
                if family and name == "host.pcode":
                    tables.append(maps[family] / "host-controls.pcode")
                digest = hashlib.sha256(b"".join(p.read_bytes() for p in tables)).hexdigest()
                joined = inputs / f"{name}-{digest}"
                if not joined.exists():
                    existing = PREVIOUS / "prepared" / joined.name
                    if existing.is_file():
                        os.link(existing, joined)
                    else:
                        join_code(joined, tables)
                link = path / name
                if link.resolve() != joined:
                    link.unlink()
                    link.symlink_to(joined)
        title = f"{slot} {p['name']}"
        entries.append('    {{%d, CFSTR(%s)}, %d, %d, 0x%x, {%s}}' %
                       (p["index"], json.dumps(title), board, family, mask, ", ".join(map(str, words))))
        manifest.append(dict(slot=slot, name=p["name"], number=p["index"], algorithm=alg,
                             words=words, faders=sorted(controls), prepared=str(path), capture=str(source[slot])))
        if slot in streamed:
            manifest[-1]["stream_word_clock"] = True
        if extra_words:
            manifest[-1]["factory_only"] = extra_words
    (out / "factory-reverbs.inc").write_text(f"const std::array<Preset, {len(entries)}> presets{{{{\n"
                                             + ",\n".join(entries) + "\n}};\n")
    build_bank_menu(out, catalog["banks"], manifest)
    pack_runtime(bundle_resources, manifest)
    shutil.copyfile(resources / "experimental-proms.bin", bundle_resources / "experimental-proms.bin")
    if mastering:
        table = mastering_proms((resources / "experimental-proms.bin").read_bytes())
        (bundle_resources / "mastering-experimental-proms.bin").write_bytes(table)
    if 0x0b in builtin_ids:
        profile = json.loads((DOPPLER_PROM / "report.json").read_text())["local_profile"]
        tables = (DOPPLER_PROM / profile["file"]).read_bytes()
        baseline_hash = hashlib.sha256((resources / "experimental-proms.bin").read_bytes()).hexdigest()
        if (len(tables) != 4096 or hashlib.sha256(tables).hexdigest() != profile["sha256"]
                or baseline_hash != profile["baseline_sha256"]):
            raise ValueError("Doppler PROM profile or its baseline differs from the verified tables")
        (bundle_resources / "doppler-experimental-proms.bin").write_bytes(tables)
    ids = generate(STAGE / "larc-v410/maps", out / "larc-scales.inc", reverb_maps=maps,
                   size_map=STAGE / "hall-size-cycle-v410/maps/hall-dependent.tsv", other_maps=other_maps, eq_fields=EQ_CAPTURE)
    build_larc_pages(out, rom, descriptors, {p["algorithm"] for p in manifest}, ids)
    for preset in manifest:
        preset["parameter_ids"] = {index: ids[preset["algorithm"], index] for index in preset["faders"]}
    flags = ["clang++", "-std=c++20", "-arch", "arm64", "-arch", "x86_64", "-mmacosx-version-min=12.0",
             "-O3", "-Wall", "-Wextra", "-Werror",
             "-DLEX480_HALL_SIZE_CONTROL", "-I", ROOT / "native", "-I", ROOT / "tools", "-I", out]
    if maps:
        flags.append("-DLEX480_EXTENDED_REVERBS")
    frameworks = ["-framework", "AudioToolbox", "-framework", "CoreFoundation"]
    build_dir = out / "au-build"
    subprocess.run(["cmake", "-S", ROOT / "native", "-B", build_dir, "-G", "Ninja",
                    "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_OSX_ARCHITECTURES=arm64;x86_64", "-DCMAKE_OSX_DEPLOYMENT_TARGET=12.0",
                    f"-DLEX480_JUCE_SOURCE={juce}", f"-DLEX480_STAGE={STAGE}",
                    f"-DLEX480_GENERATED={out}", f"-DLEX480_BINARY_DIR={binary.parent}",
                    f"-DLEX480_ARM64_PROFILE={arm64_profile or ''}",
                    f"-DLEX480_EXTENDED_REVERBS={'ON' if maps else 'OFF'}"], check=True)
    subprocess.run(["cmake", "--build", build_dir, "--parallel", "4"], check=True)
    subprocess.run(["/usr/bin/strip", "-S", "-x", binary], check=True)
    info = plistlib.loads((BASE / "Contents/Info.plist").read_bytes())
    info.update(CFBundleShortVersionString="1.13.0" if mastering else "1.12.0",
                CFBundleVersion="28" if mastering else "27")
    info["AudioComponents"][0]["version"] = 0x10d00 if mastering else 0x10c00
    (contents / "Info.plist").write_bytes(plistlib.dumps(info))
    subprocess.run(["codesign", "--force", "--sign", "-", contents.parent], check=True)
    subprocess.run(["codesign", "--verify", "--strict", contents.parent], check=True)
    subprocess.run([*flags, ROOT / "tools/au_probe_smoke.cpp", *frameworks, "-o", out / "au-factory-host"], check=True)
    (out / "catalog.json").write_text(json.dumps(manifest, indent=2) + "\n")
    return binary


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, default=CANDIDATE)
    parser.add_argument("--additional", nargs="*", help="Choose the additional 06, 67, and 68 programs")
    parser.add_argument("--juce-source", type=Path, help="Path to a local JUCE 8.0.14 source checkout")
    parser.add_argument("--arm64-profile", type=Path, help="Use an Apple Clang emulator profile for arm64")
    parser.add_argument("--builtin-ids", nargs="*", type=lambda value: int(value, 16),
                        help="Select additional built-in ROM IDs for a partial test build (hexadecimal)")
    options = parser.parse_args()
    print(build(options.out.resolve(), options.additional, options.juce_source, options.arm64_profile, options.builtin_ids))
