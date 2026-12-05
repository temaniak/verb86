"""Verify an unregistered Size AU against the archived 1.3.0 host fixtures before promotion."""
import csv
import hashlib
import json
import math
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import tempfile

from tools.build_larc_scales import generate, scales
from tools.verify_au_probe import fixture
from tools.verify_hall_irq_phase import check, run_guest
from tools.verify_hall_size_cycle import BLOCK, EDITS, HITS, OUT, RES, ROOT, STAGE, TOTAL, WORDS, driver_bus, fixture_text, prepare_hall

ARCHIVE = STAGE/"larc-all-v410"


def build(work, inputs, *, controller_source=ROOT/"native/live_controller.cpp", build_number=9, version=(1, 4, 0)):
    hall,delay = prepare_hall(inputs)
    (hall/"reset-clock.txt").write_text(fixture_text(driver_bus(),79))
    bundle = work/"validation.bundle"
    contents = bundle/"Contents"
    binary = contents/"MacOS/Lexicon480LProbe"
    binary.parent.mkdir(parents=True)
    resources = contents/"Resources"
    resources.mkdir()
    (resources/"prepared-paths.txt").write_text(f"{hall}\n{delay}\n")
    shutil.copyfile(RES/"experimental-proms.bin",resources/"experimental-proms.bin")
    maps = OUT/"maps"
    maps.mkdir(exist_ok=True)
    size_map = maps/"hall-dependent.tsv"
    if not size_map.exists():
        run_guest(Path((RES/"prepared-paths.txt").read_text().splitlines()[0]),maps,script="ReadLarc.java",
                  extra=("--all-hall-sizes",),success="All Hall Size display positions complete")
    generate(STAGE/"larc-v410/maps",work/"larc-scales.inc",size_map=size_map)
    flags = ["clang++","-std=c++20","-arch","arm64","-O3","-Wall","-Wextra","-Werror","-DLEX480_HALL_SIZE_CONTROL"]
    frameworks = ["-framework","AudioToolbox","-framework","CoreFoundation"]
    subprocess.run([*flags,"-flto=thin","-DLEX480_PRECOMPILED_HOST","-DLEX480_PRECOMPILED_Z80",
                    "-DLEX480_HALL_RESET_PROBE","-DLEX480_HALL_PAGE_SEAM","-I",str(ROOT/"native"),"-I",str(ROOT/"tools"),
                    "-I",str(work),"-bundle",*[str(ROOT/"native"/s) for s in ("au_probe.cpp","hsp.cpp","pcode_cpu.cpp")],
                    str(controller_source),
                    str(STAGE/"host-specializations.cpp"),str(STAGE/"z80-specializations.cpp"),*frameworks,"-o",str(binary)],check=True)
    info = plistlib.loads((RES.parent/"Info.plist").read_bytes())
    major, minor, patch = version
    info.update(CFBundleShortVersionString=f"{major}.{minor}.{patch}",CFBundleVersion=str(build_number))
    info["AudioComponents"][0]["version"] = (major << 16) | (minor << 8) | patch
    (contents/"Info.plist").write_bytes(plistlib.dumps(info))
    subprocess.run(["codesign","--force","--sign","-",str(bundle)],check=True)
    subprocess.run(["codesign","--verify","--strict",str(bundle)],check=True)
    return bundle,binary


def compare(host,binary,out,source,kind,expected):
    trace = out/(kind+"-timing.csv")
    pcm = out/"returned.pcm"
    process = subprocess.run([str(host),str(binary),str(source),str(pcm),str(trace),str(BLOCK)],capture_output=True,text=True)
    if process.returncode:
        return dict(case=kind,error=process.stderr.strip(),exit=process.returncode,identical=False)
    got = pcm.read_bytes()
    want = expected.read_bytes()
    eq = got == want
    with trace.open() as f:
        readings = [r for r in csv.DictReader(f) if int(r["frame"])+BLOCK<=len(got)//8]
    def timing(field):
        readings_ms = [float(r[field]) for r in readings]
        worst = max(readings_ms)
        return dict(worst_ms=worst,frame=int(readings[readings_ms.index(worst)]["frame"]),
                    p99_ms=sorted(readings_ms)[math.ceil(.99*len(readings_ms))-1],
                    missed=sum(t>BLOCK/48 for t in readings_ms))
    first = next((i for i in range(min(len(got),len(want))//8) if got[i*8:i*8+8]!=want[i*8:i*8+8]),None) if not eq else None
    return dict(case=kind,identical=eq,frames=len(got)//8,blocks=len(readings),route=process.stdout.splitlines()[0],
                sha256=hashlib.sha256(got).hexdigest(),reference_sha256=hashlib.sha256(want).hexdigest(),
                first_difference=first,observed=struct.unpack_from("<ii",got,8*first) if first is not None else None,
                expected=struct.unpack_from("<ii",want,8*first) if first is not None else None,
                wall=timing("wall_ms"),scheduled=timing("scheduled_ms"),thread_cpu=timing("thread_cpu_ms"))


def audit(host,binary,out):
    # Redirect the archived audit's render destinations into this new test.
    # Especially protect the reference PCM when running a build that may fail.
    source = ARCHIVE/"state-audit"
    commands = []
    outputs = []
    for line in (source/"larc-checks.tsv").read_text().splitlines():
        fields = line.split("\t")
        if fields[0] == "render" and len(fields) == 3:
            name = Path(fields[2]).name
            fields[2] = str(out/name)
            outputs.append(name)
        commands.append("\t".join(fields))
    coords = scales(STAGE/"larc-v410/maps",2)
    extra = []
    with (OUT/"maps/hall-dependent.tsv").open() as f:
        prior = None
        for r in csv.DictReader(f,delimiter="\t"):
            size,mode,idx,word = [int(r[k]) for k in ("size","dco_group","index","word")]
            if prior != (size,mode):
                extra += [f"set\t45\t{size}",f"set\t18\t{mode}"]
                prior = (size,mode)
            value = coords[2][word].split()[1] if idx==2 else str(word)
            extra.append(f"point\t{3 if idx==2 else 5}\t{value}\t{r['display']}")
    extra += ["set\t45\t30","set\t18\t7","set\t3\t2.19","set\t5\t190"]
    plan = out/"checks.tsv"
    plan.write_text("\n".join(extra+commands)+"\n")
    proc = subprocess.run([str(host),"--larc-audit",str(binary),str(plan)],capture_output=True,text=True)
    diffs = [n for n in outputs if not (out/n).exists() or (out/n).read_bytes() != (source/n).read_bytes()]
    return dict(ok=not proc.returncode and not diffs,different_captures=diffs,summary=proc.stdout.strip(),
                error=proc.stderr.strip(),size_dependent_points=sum(s.startswith("point") for s in extra))


def check_deadlines(host,binary,out,hall):
    results = []
    stock = ARCHIVE/"coreaudio-regression"
    for kind in ("automation","switch"):
        results.append(compare(host,binary,out,stock/(kind+"-256-fixture.pcm"),kind,stock/(kind+"-256-result.pcm")))
    clock = hall/"reset-clock.txt"
    original = clock.read_bytes()
    try:
        for grant in (79,92):
            clock.write_text(fixture_text(driver_bus(),grant))
            for mask in (7,0):
                hits = (0,4096,*HITS) if mask else (0,4096)
                signal = tuple((65536,32768) if i in hits else (0,0) for i in range(TOTAL-1))
                file = out/f"cycle-{mask}-fixture.pcm"
                fixture(file,signal,[(t,0x10000+45,struct.unpack("<I",struct.pack("<f",v))[0]) for t,v in zip(EDITS,WORDS)])
                results.append(compare(host,binary,out,file,f"cycle-{grant}-{mask}",OUT/f"{grant}T/cycle-{mask}.pcm"))
    finally:
        clock.write_bytes(original)
    return results


def main():
    cycle = json.loads((OUT/"cycle-report.json").read_text())
    check(all(cycle["identical_pcm"].values()) and all(o["identical"] for o in cycle["wcs"].values()),
          "Different functional results for the two grants")
    work = Path(tempfile.mkdtemp(prefix="validation-",dir=OUT))
    inputs = work/"prepared"
    inputs.mkdir()
    bundle,binary = build(work,inputs)
    if not verify_build(work,bundle,binary):
        raise SystemExit(1)


def verify_build(work,bundle,binary):
    inputs = work/"prepared"
    host = work/"au-probe-smoke"
    subprocess.run(["clang++","-std=c++20","-O3","-Wall","-Wextra","-Werror","-DLEX480_HALL_SIZE_CONTROL",
                    "-I",str(ROOT/"native"),str(ROOT/"tools/au_probe_smoke.cpp"),
                    "-framework","AudioToolbox","-framework","CoreFoundation","-o",str(host)],check=True)
    out = work/"regression"
    out.mkdir()
    checks = []
    report = dict(phase_choice_T=79,physical_phase_measured=False,executable_sha256=hashlib.sha256(binary.read_bytes()).hexdigest(),
                  work=str(work),prepared=str(inputs/"hall"),local_candidate=None,cases=checks)
    def record():
        serialized = json.dumps(report,indent=2)+"\n"
        (work/"regression.json").write_text(serialized)
        (OUT/"candidate-regression.json").write_text(serialized)
    focus = work/"focused"
    focus.mkdir()
    report["focused"] = check_deadlines(host,binary,focus,inputs/"hall")
    report["focused_pcm_matches"] = all(c["identical"] for c in report["focused"])
    report["focused_late_blocks"] = [
        {"case":c["case"],"wall":c["wall"],"scheduled":c["scheduled"]} for c in report["focused"]
        if "wall" in c and (c["wall"]["missed"] or c["scheduled"]["missed"])]
    record()
    if any(not c["identical"] or c["wall"]["missed"] or c["scheduled"]["missed"] for c in report["focused"]):
        report["decision"] = "Validation build only. Focused PCM/deadline gate did not pass."
        record()
        print("Focused deadline/PCM gate:",[(c["case"],c.get("wall"),c.get("scheduled")) for c in report["focused"]],flush=True)
        return False
    full_regression(host,binary,out,report,record)
    if report["failed_cases"] or not report["larc"]["ok"] or report["late_render_cases"] or report["late_scheduled_cases"]:
        report["decision"] = "Validation build only. Full regression gate did not pass."
        record()
        print("Validation gate:",report["failed_cases"],report["late_render_cases"],report["late_scheduled_cases"],report["larc"]["error"],flush=True)
        return False
    from tools.measure_hall_size_realtime import BASELINE, combined, series
    from tools.verify_hall_size_state import witness
    repeated = series(host,binary,work/"paced-repeats")
    original = BASELINE/"validation.bundle/Contents/MacOS/Lexicon480LProbe"
    chain = combined(host,original,binary,work/"paced-combined")
    report["repeated_timing"] = str(work/"paced-repeats/repetitions.json")
    report["continuous_timing"] = str(work/"paced-combined/combined.json")
    if any(not r["pcm_match"] or r["all"]["scheduled_ms"]["late"]
           for r in repeated["runs"] + chain["runs"][1:]):
        report["decision"] = "Validation build only. Repeated or continuous AU playback missed its gate."
        record()
        return False
    state_dir = work/"state-wcs"
    state_dir.mkdir()
    report["state_and_wcs"] = witness(binary,state_dir)
    record()
    destination = OUT/"candidate/Lexicon480LProbe.component"
    destination.parent.mkdir(exist_ok=True)
    check(not destination.exists(),"A local candidate already exists at the destination")
    bundle.rename(destination)
    report["local_candidate"]=str(destination)
    report["decision"]="Passed internal AU validation."
    record()
    return True


def full_regression(host,binary,out,report,record):
    """Replay the actual archived inputs, including the independent factory impulses."""
    checks = report["cases"]
    for name in ("coreaudio-regression","coreaudio-controls","state-audit"):
        folder = ARCHIVE/name
        for path in sorted(folder.glob("*-256-fixture.pcm")):
            kind = path.name.removesuffix("-256-fixture.pcm")
            checks.append(compare(host,binary,out,path,kind,folder/(kind+"-256-result.pcm")))
        print(name,sum(r["identical"] for r in checks),"/",len(checks),flush=True)
        record()
    check(len(checks) == 58, "Expected eight core, 44 faders, four endpoint and two gated cases")
    signal = tuple((65536,32768) if i in (0,4096,*HITS) else (0,0) for i in range(TOTAL-1))
    fixture_path = out/"size-sequence-fixture.pcm"
    fixture(fixture_path,signal,[(t,0x10000+45,struct.unpack("<I",struct.pack("<f",v))[0]) for t,v in zip(EDITS,WORDS)])
    checks.append(compare(host,binary,out,fixture_path,"size-cycle",OUT/"79T/cycle-7.pcm"))
    report["larc"]=audit(host,binary,out)
    report["matching_cases"]=sum(r["identical"] for r in checks)
    report["failed_cases"]=[r["case"] for r in checks if not r["identical"]]
    report["late_render_cases"]=[r["case"] for r in checks if r.get("wall",{}).get("missed")]
    report["late_scheduled_cases"]=[r["case"] for r in checks if r.get("scheduled",{}).get("missed")]
    record()


if __name__ == "__main__":
    main()
