"""Alternate two local AU binaries on the archived Delay 1 L and Hall Size inputs."""
import json
import os
from pathlib import Path
import struct
import subprocess

from tools.measure_hall_size_realtime import ARCHIVE, DEADLINE, REALTIME, STAGE, digest, read_blocks, summarize
from tools.verify_hall_size_cycle import ROOT

WORK = STAGE / "delay-plan-realtime-v410"
IMAGE = Path("validation.bundle/Contents/MacOS/Lexicon480LProbe")
BASE = REALTIME / "paired" / IMAGE
FINAL = WORK / "validated" / IMAGE
HOST = REALTIME / "au-probe-smoke"
TRACE_RECORD = struct.Struct("<II" + "480s" * 6)


def verify_plan_inputs(out):
    """Compare every prepare input and its native frame to the original timed capture."""
    from tools.verify_hall_size_candidate import build
    prep = out/"prepared"
    prep.mkdir(parents=True)
    _,binary = build(out,prep,controller_source=ROOT/"tools/delay_plan_trace.cpp")
    cases = {
        "edited": (REALTIME/"combined/combined-fixture.pcm", REALTIME/"combined/baseline.pcm"),
        "factory-left": (REALTIME/"delay-edit/factory-left-time.pcm", REALTIME/"delay-edit/control-output.pcm"),
    }
    results = {}
    for case,(source,expected) in cases.items():
        trace = out/(case+".trace")
        returned = out/(case+".pcm")
        subprocess.run([str(HOST),str(binary),str(source),str(returned),str(out/(case+".csv")),"256"],
                       env={**os.environ,"LEX480_PLAN_TRACE":str(trace)},check=True)
        original = WORK/"input-trace"/trace.name
        if trace.read_bytes()!=original.read_bytes() or returned.read_bytes()!=expected.read_bytes():
            raise ValueError(f"{case}: changed plan inputs, timestamps, seed, or PCM")
        results[case] = dict(calls=trace.stat().st_size//TRACE_RECORD.size,
                             wcs_sha256=digest(trace),pcm_sha256=digest(returned))
    (out/"wcs-input-comparison.json").write_text(json.dumps(results,indent=2)+"\n")
    return results


def paired_runs(out):
    out.mkdir()
    fixtures = {
        "delay-1-l": (ARCHIVE/"coreaudio-controls", "delay-word-6", (2048,6144), 2304),
        "switch": (ARCHIVE/"coreaudio-regression", "switch", (6144,10496), 6400),
        "combined": (REALTIME/"combined", "combined", (96256,100608), 96512),
    }
    results = dict(host=digest(HOST), baseline=digest(BASE), final=digest(FINAL), deadline_ms=DEADLINE, runs=[])
    grouped = {version: {case: [] for case in fixtures} for version in ("baseline","final")}
    cases = list(fixtures)
    observed = out/"returned.pcm"
    for run in range(4):
        order = (("baseline",BASE),("final",FINAL))
        if run % 2:
            order = tuple(reversed(order))
        start = run % len(cases)
        for case in cases[start:]+cases[:start]:
            folder,stem,(lo,hi),target = fixtures[case]
            source = folder/(stem+"-fixture.pcm" if case=="combined" else stem+"-256-fixture.pcm")
            reference = folder/("baseline.pcm" if case=="combined" else stem+"-256-result.pcm")
            for version,binary in order:
                trace = out/f"{case}-{version}-{run+1}.csv"
                proc = subprocess.run([str(HOST),str(binary),str(source),str(observed),str(trace),"256"],
                                      check=True,capture_output=True,text=True)
                total = observed.stat().st_size//8
                rows = read_blocks(trace,total)
                for row in rows:
                    row["run"] = run+1
                sample = next(r for r in rows if r["frame"]==target)
                match = observed.read_bytes()==reference.read_bytes()
                record = dict(case=case,version=version,run=run+1,route=proc.stdout.splitlines()[0],
                              frames=total,pcm_match=match,all=summarize(rows),target_block=sample)
                grouped[version][case].extend(rows)
                results["runs"].append(record)
                print(case,version,run+1,match,sample["thread_cpu_ms"],record["all"]["scheduled_ms"]["max"],
                      "late",record["all"]["scheduled_ms"]["late"],flush=True)
                if not match:
                    raise ValueError(f"{case}/{version}: PCM differs from the original output")
    results["metrics"] = {}
    for version,groups in grouped.items():
        results["metrics"][version] = {}
        for case,rows in groups.items():
            lo,hi = fixtures[case][2]
            summary = dict(all=summarize(rows),edit=summarize([r for r in rows if lo<=r["frame"]<hi]),
                           overdue=[r for r in rows if r["scheduled_ms"]>DEADLINE])
            if case in ("switch","combined"):
                base = 90112 if case=="combined" else 0
                summary["return_to_hall"] = summarize([r for r in rows if base+22784<=r["frame"]<base+28160])
            results["metrics"][version][case] = summary
    (out/"paired.json").write_text(json.dumps(results,indent=2)+"\n")
    return results


if __name__ == "__main__":
    paired_runs(WORK/"validated-timing")
