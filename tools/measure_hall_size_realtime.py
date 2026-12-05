"""Paced, internal AU comparisons of the two Size restart clocks on one machine."""
import argparse
import bisect
from collections import Counter
import csv
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess

from tools.verify_au_probe import fixture
from tools.verify_hall_size_candidate import ARCHIVE
from tools.verify_hall_size_cycle import BLOCK, OUT, STAGE, TOTAL, driver_bus, fixture_text

REALTIME = STAGE / "hall-size-realtime-v410"
BASELINE = OUT / "validation-32vlzh4b"
DEADLINE = BLOCK / 48
METRICS = ("thread_cpu_ms", "wall_ms", "scheduled_ms")


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def clock_image(binary, directory, grant):
    # Keep both the original signed image and its prepared inputs immutable.
    # Only this internal host uses these separate runtime resource paths.
    resources = binary.parents[1] / "Resources"
    hall, delay = map(Path, (resources / "prepared-paths.txt").read_text().splitlines())
    private = directory / "hall"
    private.mkdir(parents=True)
    for path in hall.iterdir():
        if path.name != "reset-clock.txt":
            (private / path.name).symlink_to(path.resolve())
    (private / "reset-clock.txt").write_text(fixture_text(driver_bus(), grant))
    local = directory / "MacOS" / binary.name
    local.parent.mkdir()
    shutil.copyfile(binary, local)
    res = directory / "Resources"
    res.mkdir()
    (res / "prepared-paths.txt").write_text(f"{private}\n{delay}\n")
    (res / "experimental-proms.bin").symlink_to((resources / "experimental-proms.bin").resolve())
    if digest(local) != digest(binary):
        raise ValueError("Executable copy differs")
    return local


def read_blocks(path, total):
    with path.open() as stream:
        return [dict(frame=int(r["frame"]), **{k: float(r[k]) for k in (*METRICS, "wake_ms")})
                for r in csv.DictReader(stream) if int(r["frame"]) + BLOCK <= total]


def summarize(rows):
    result = {"blocks":len(rows)}
    for metric in METRICS:
        sorted_rows = sorted(rows, key=lambda x: x[metric])
        result[metric] = dict(p99=sorted_rows[math.ceil(0.99 * len(rows)) - 1][metric],
                              max=sorted_rows[-1][metric], late=sum(r[metric] > DEADLINE for r in rows),
                              worst_block=sorted_rows[-1])
    return result


def series(host, binary, output, repeats=3):
    output.mkdir(parents=True)
    images = {g:clock_image(binary, output / f"{g}T", g) for g in (79, 92)}
    stock = ARCHIVE / "coreaudio-regression"
    cases = [("switch", 79, stock/"switch-256-fixture.pcm", stock/"switch-256-result.pcm")]
    for grant in (79, 92):
        for mask in (7, 0):
            cases.append((f"cycle-{grant}-{mask}",grant,BASELINE/f"focused/cycle-{mask}-fixture.pcm",
                          OUT/f"{grant}T/cycle-{mask}.pcm"))
    report = dict(binary=str(binary), executable_sha256=digest(binary), host_sha256=digest(host),
                  sample_rate=48000, block=BLOCK, deadline_ms=DEADLINE, repetitions=repeats, runs=[])
    output_pcm = output / "returned.pcm"
    for repetition in range(repeats):
        # Rotate the initial case between passes. Runs never overlap.
        for name,grant,fixture,reference in cases[repetition:]+cases[:repetition]:
            trace = output / f"{name}-{repetition+1}.csv"
            proc = subprocess.run([str(host), str(images[grant]), str(fixture), str(output_pcm), str(trace), str(BLOCK)],
                                  check=True, capture_output=True, text=True)
            rows = read_blocks(trace,output_pcm.stat().st_size//8)
            for r in rows:
                r["run"] = repetition+1
            start,end,frame = (22784,28160,23040) if name=="switch" else (32768,40960,36608)
            window = [r for r in rows if start <= r["frame"] < end]
            row = dict(case=name,run=repetition+1,range=[start,end],route=proc.stdout.splitlines()[0],
                       pcm_match=digest(output_pcm)==digest(reference),all=summarize(rows),transition=summarize(window),
                       previous_peak_frame=next(r for r in window if r["frame"]==frame))
            report["runs"].append(row)
            (output/"repetitions.json").write_text(json.dumps(report,indent=2)+"\n")
            print(name,repetition+1,row["pcm_match"],*(row["transition"][k]["max"] for k in METRICS),
                  "late",row["all"]["scheduled_ms"]["late"],flush=True)
    return report


def combined(host, baseline, binary, output):
    """Append the actual switch input to the Size cycle without resetting the AU."""
    output.mkdir(parents=True)
    def unpack(path):
        data = path.read_bytes()
        n,k = struct.unpack_from("<II",data)
        samples = list(struct.iter_unpack("<ii",data[8:8+8*n]))
        edits = list(struct.iter_unpack("<III",data[8+8*n:]))
        if len(edits) != k:
            raise ValueError("Invalid fixture")
        return samples, edits
    a, ae = unpack(BASELINE/"focused/cycle-7-fixture.pcm")
    b, be = unpack(ARCHIVE/"coreaudio-regression/switch-256-fixture.pcm")
    if len(a)+1 != TOTAL:
        raise ValueError("Unexpected Size cycle length")
    source = output/"combined-fixture.pcm"
    fixture(source,a+[(0,0)]+b,ae+[(TOTAL+t,i,v) for t,i,v in be])
    expected = output/"baseline.pcm"
    records = []
    for pass_num in range(4):
        image = binary if pass_num else baseline
        pcm = output/"observed.pcm" if pass_num else expected
        trace = output/f"run-{pass_num}.csv"
        subprocess.run([str(host),str(image),str(source),str(pcm),str(trace),str(BLOCK)],check=True)
        if pcm.read_bytes()[:8*TOTAL] != (OUT/"79T/cycle-7.pcm").read_bytes():
            raise ValueError("Size cycle prefix differs")
        rows = read_blocks(trace,pcm.stat().st_size//8)
        records.append(dict(run=pass_num,sha256=digest(image),pcm_match=digest(pcm)==digest(expected),
                            all=summarize(rows),return_to_hall=summarize([r for r in rows
                            if TOTAL+22784 <= r["frame"] < TOTAL+28160])))
    report=dict(baseline_run=0,runs=records,pcm_sha256=digest(expected),size_end=TOTAL,
                delay_start=TOTAL+4219,hall_return=TOTAL+22985)
    (output/"combined.json").write_text(json.dumps(report,indent=2)+"\n")
    return report


def symbols(binary):
    listing = subprocess.check_output(["nm","-nC",str(binary)],text=True)
    entries = [(int(m[1],16),m[2]) for line in listing.splitlines()
               if (m:=re.match(r"([0-9a-f]+) [tT] (.+)",line))]
    addresses = [a for a,_ in entries]
    def resolve(pc):
        i = bisect.bisect_right(addresses,pc)-1
        if i < 0 or pc > addresses[-1]+0x100:
            return "outside AU text"
        return entries[i][1].replace("(anonymous namespace)::","").split("(")[0]
    return resolve


def profile_counts(resolve, paths, first, end):
    leaves = Counter()
    callers = Counter()
    for path in paths:
        with path.open() as stream:
            for r in csv.DictReader(stream):
                if first <= int(r["frame"]) < end:
                    pc,lr = (resolve(int(r[k],16)) for k in ("pc_from_base","lr_from_base"))
                    leaves[pc] += 1
                    callers[pc+" <- "+lr] += 1
    return dict(observations=sum(leaves.values()),leaf=leaves.most_common(12),pc_lr=callers.most_common(12))


def isolate_delay_edit(host, sampler, binary, combined_dir, output, *,
                       removed=(TOTAL+6267,6,345), block=TOTAL+6400, prefix_end=None,
                       fixture_name="factory-left-time.pcm", report_name="left-time-differential.json"):
    output.mkdir()
    original = combined_dir/"combined-fixture.pcm"
    payload = original.read_bytes()
    count,n_edits = struct.unpack_from("<II",payload)
    event_start = 8+8*count
    edits = list(struct.iter_unpack("<III",payload[event_start:]))
    if edits.count(removed)!=1 or len(edits)!=n_edits:
        raise ValueError("Expected exactly one selected parameter edit")
    edits.remove(removed)
    control = output/fixture_name
    control.write_bytes(struct.pack("<II",count,len(edits))+payload[8:event_start]+
                        b"".join(struct.pack("<III",*e) for e in edits))
    prefix_end = removed[0] if prefix_end is None else prefix_end
    result = dict(frame=block,removed_edit=removed,actual=digest(binary),identical_prefix_frames=prefix_end,
                  control=[],sampled={})
    for i in range(3):
        trace = output/f"control-{i+1}.csv"
        pcm = output/"control-output.pcm"
        subprocess.run([str(host),str(binary),str(control),str(pcm),str(trace),str(BLOCK)],check=True)
        if pcm.read_bytes()[:8*prefix_end] != (combined_dir/"baseline.pcm").read_bytes()[:8*prefix_end]:
            raise ValueError("Differential input changed the earlier output")
        result["control"].append(next(r for r in read_blocks(trace,count+1) if r["frame"]==block))
    resolve = symbols(binary)
    for label,source in (("original",original),("control",control)):
        traces = []
        for i in range(2):
            trace = output/f"{label}-sample-{i+1}.csv"
            subprocess.run([str(sampler),str(binary),str(source),str(output/"sampled.pcm"),str(trace),str(BLOCK)],
                           env={**os.environ,"LEX480_PROFILE_RANGE":f"{block-256}-{block+1024}"},check=True)
            traces.append(trace.with_suffix(".csv.pcs"))
        result["sampled"][label] = profile_counts(resolve,traces,block,block+1)
    (output/report_name).write_text(json.dumps(result,indent=2)+"\n")
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary",type=Path)
    parser.add_argument("output",type=Path)
    args = parser.parse_args()
    series(REALTIME/"au-probe-smoke",args.binary.resolve(),args.output.resolve())
