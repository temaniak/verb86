"""Render the signed VST3 with the same stereo input and compare every sample to the audited AU."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile

import numpy as np

from verify_verb86 import digest
from verb86_fixture import BLOCK, PLAY, stimulus


def compare(host, vst, au_report, au_host, rom, out, slots, arch, jobs):
    baseline = json.loads(au_report.read_text())
    reference = Path(baseline["reference"])
    candidate_au = Path(baseline["candidate"])
    if (baseline["passed"] != baseline["catalog_count"] or baseline["block"] != BLOCK
            or baseline["reference_sha256"] != digest(reference.read_bytes())
            or baseline["candidate_sha256"] != digest(candidate_au.read_bytes())):
        raise ValueError("A completed matching AU reference audit is required")
    signal = stimulus()
    if digest(signal.tobytes()) != baseline["stimulus_sha256"]:
        raise ValueError("The A/B input changed")
    launch = ["/usr/bin/arch", "-" + arch] if arch else []
    menu = subprocess.check_output([*launch, host, vst, "--menu"], text=True).splitlines()
    titles = {p["program"]: f"{p['slot']} {p['name']}" for p in baseline["programs"]}
    titles.update({int(i): "Unavailable" for i in baseline.get("reserved_programs", {})})
    count = baseline.get("program_positions", len(titles))
    expected = [f"programs\t{count}", *(f"program\t{i}\t{titles[i]}" for i in range(count))]
    if [row for row in menu if row.startswith("program")] != expected:
        raise ValueError("VST3 factory program list differs from AU")
    contract = subprocess.check_output([au_host, "--factory-contract", baseline["candidate"]], text=True)
    names = {int(row[2]):row[3] for row in (v.split("\t") for v in contract.splitlines()) if row[0] == "parameter"}
    params = {int(row[1]):row[2] for row in (v.split("\t") for v in menu) if row[0] == "parameter"}
    if not all(params.get(identifier) == label for identifier, label in names.items()):
        raise ValueError("VST3 native parameter ID or name differs from AU")
    if set(names) != set(baseline["exposed_parameter_ids"]):
        raise ValueError("AU parameter contract changed")
    chosen = [p for p in baseline["programs"] if not slots or p["slot"] in slots]
    if slots and set(slots) != {p["slot"] for p in chosen}:
        raise ValueError("Unknown factory slot")
    # Each tuple is native ParamID, AU value, VST3 normalized fader position.
    # The Delay AU coordinate is milliseconds truncated to the ROM's hundredth.
    live_edits = {
        "1.1": (0, 62, 31 / 255), "6.2": (2, (4096 * 832 // 100) / 100, 4096 / 16363),
        "2.1": (19, 128, 128 / 255), "5.1": (176, 128, 128 / 255),
        "11.1": (57, 128, 128 / 255), "13.1": (75, 128, 128 / 255),
        "15.1": (86, 1033, 1033 / 12499), "9.2": (209, 176, 176 / 220),
    }
    for program in chosen:
        gain_id = program.get("eq_gain_id")
        if gain_id is not None:
            live_edits[program["slot"]] = (gain_id, 48, 1.0)
    if "9.2" in baseline.get("reserved_programs", {}).values():
        live_edits["9.4"] = live_edits.pop("9.2")
    with tempfile.TemporaryDirectory(prefix="verb86-vst3-ab-") as name:
        work = Path(name)
        selection = work / "rom.txt"
        selection.write_text(str(rom))
        env = dict(os.environ, LEX480_ROM_SELECTION_FILE=str(selection))
        fixture = work / "input.bin"
        fixture.write_bytes(struct.pack("<II", len(signal),0) + signal.tobytes())
        def render(p):
            with tempfile.TemporaryDirectory(dir=work) as folder:
                output = Path(folder) / "vst.pcm"
                result = subprocess.run([*launch, host, vst, "--render", str(p["program"]), fixture, output,
                                         str(BLOCK), str(PLAY if p["algorithm"] == 11 else -1)],
                                        env=env, capture_output=True, text=True)
                if result.returncode:
                    raise RuntimeError(f"{p['slot']} VST3 host exited {result.returncode}: {result.stderr}")
                pcm = output.read_bytes()
                actual = digest(pcm)
                match = actual == p["reference_sha256"] and len(pcm) == len(signal)*8
                values = dict(slot=p["slot"], name=p["name"], algorithm=p["algorithm"], program=p["program"],
                              samples=len(pcm)//4, candidate_sha256=actual, reference_sha256=p["reference_sha256"],
                              byte_identical=match)
                if p["slot"] in live_edits:
                    identifier, au_value, vst_value = live_edits[p["slot"]]
                    folder = Path(folder)
                    plan = folder / "edit.txt"
                    plan.write_text(f"0 program {p['program']}\n0 init 0\n0 rom-read 2 1\n8192 set {identifier} {au_value}\n")
                    au_pcm = folder / "au.pcm"
                    # The native-controller tests compare these single-fader
                    # transactions directly to ROM. Compare plugin formats here.
                    native_live = p["algorithm"] in {0x02, 0x03, 0x05, 0x06, 0x25, 0x32, 0x67, 0x68, 0x70}
                    live_au = candidate_au if native_live else reference
                    subprocess.run([*launch, au_host, "--factory-plan", live_au, fixture, plan, au_pcm,
                                    folder / "times.csv", str(BLOCK)], env=env, check=True, capture_output=True)
                    subprocess.run([*launch, host, vst, "--render", str(p["program"]), fixture, output, str(BLOCK),
                                    "-1", str(identifier), str(vst_value)], env=env, check=True, capture_output=True)
                    edited = output.read_bytes()
                    changed = int(np.count_nonzero(np.frombuffer(edited,"<i4") != np.frombuffer(pcm,"<i4")))
                    values["live_edit"] = dict(id=identifier, frame=8192, au_value=au_value, normalized=vst_value,
                                               changed_samples=changed, sha256=digest(edited),
                                               reference_au=str(live_au),
                                               matches_au=edited == au_pcm.read_bytes() and changed > 0)
                if not match:
                    print(f"{p['slot']} mismatch", flush=True)
                return values
        with ThreadPoolExecutor(max_workers=jobs) as pool:
            programs = []
            for v in pool.map(render, chosen):
                programs.append(v)
                if len(programs)%24 == 0:
                    print(f"{len(programs)}/{len(chosen)} VST3 programs compared", flush=True)
    executable = vst / "Contents/MacOS/verb86"
    result = dict(reference=str(reference), vst3=str(vst), reference_sha256=baseline["reference_sha256"],
                  vst3_sha256=digest(executable.read_bytes()), host=str(host), arch=arch or os.uname().machine,
                  sample_rate=baseline["rate"], block=BLOCK, frames_per_program=len(signal), catalog_match=True,
                  bank_count=baseline["banks"], algorithms=baseline["algorithms"], native_parameter_ids=len(names),
                  fixture_sha256=digest(signal.tobytes()), programs=programs, passed=sum(p["byte_identical"] for p in programs))
    result["live_edits"] = sum("live_edit" in p for p in programs)
    result["matching_live_edits"] = sum(p.get("live_edit", {}).get("matches_au", False) for p in programs)
    out.write_text(json.dumps(result, indent=2)+"\n")
    print(f"{result['passed']}/{len(chosen)} VST3 PCM matches. {out}", flush=True)
    return result["passed"] == len(chosen) > 0 and result["live_edits"] == result["matching_live_edits"]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("host", "vst", "au-report", "au-host", "rom", "out"):
        parser.add_argument("--"+key, type=Path, required=True)
    parser.add_argument("--slots", nargs="+")
    parser.add_argument("--arch", choices=("arm64","x86_64"))
    parser.add_argument("--jobs", type=int, default=3, choices=range(1,9))
    args = parser.parse_args()
    raise SystemExit(0 if compare(*(p.resolve() for p in (args.host,args.vst,args.au_report,args.au_host,args.rom,args.out)),
                                  args.slots,args.arch,args.jobs) else 1)
