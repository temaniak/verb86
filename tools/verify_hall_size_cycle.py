"""One AU instance per signal and bus hypothesis, including all three Hall Size edits."""
import csv
import argparse
import hashlib
import itertools
import json
from pathlib import Path
import struct
import subprocess
import tempfile
from dataclasses import astuple, replace

from src.hsp import AruPromClock, MicroWord, aru_cycles

from tools.build_larc_scales import generate
from tools.verify_hall_irq_phase import ROOT, STAGE, check, run_guest
from tools.verify_hall_reset_clock import OUT as CLOCK, READY, RES, WORD, fixture_text, input_bundle, join_code, save_wave

OUT = STAGE/"hall-size-cycle-v410"
EDITS = (8192, 32768, 57344)
HITS = (16384, 40960, 65536)
WORDS = (31, 0, 30)
METERS = (38, 4, 37)
TOTAL = 90112
BLOCK = 256
EVENT = struct.Struct("<QiIIIII")


def prepare_hall(work):
    driver = (READY/"driver-ram.bin").read_bytes()
    report = json.loads((CLOCK/"clock-report.json").read_text())
    check(hashlib.sha256(driver).hexdigest() == report["driver_sha256"], "Unexpected driver handoff")
    prepared = Path(json.loads((STAGE/"hall-kernel-root-v410/patched-preparation/report.json").read_text())["prepared"])
    bundle = input_bundle(work,driver,prepared)
    factory,delay = map(Path,(RES/"prepared-paths.txt").read_text().splitlines())
    for i in range(2):
        join_code(bundle/f"z80-{i}.pcode", [WORD/f"z80-{i}.pcode",factory/f"z80-{i}.pcode",
                  READY/f"hsp{i}-command04.pcode",CLOCK/f"guard-hsp{i}.pcode"])
    return bundle,delay


def driver_bus():
    with (CLOCK/"driver-bus.tsv").open() as f:
        return [(int(r["nominal_clocks_from_slaveint"]),int(r["pc"],16),int(r["address"],16),int(r["value"],16))
                for r in csv.DictReader(f,delimiter="\t")]


def build(work, page_edges):
    bundle,delay = prepare_hall(work)
    resources = work/"Resources"
    resources.mkdir()
    (resources/"experimental-proms.bin").symlink_to(RES/"experimental-proms.bin")
    (resources/"prepared-paths.txt").write_text(f"{bundle}\n{delay}\n")
    binary = work/"MacOS/hall-size-cycle"
    binary.parent.mkdir()
    generate(STAGE/"larc-v410/maps",work/"larc-scales.inc",diagnostic_size=True)
    sources = [ROOT/"tools/hall_ready_au.cpp", *[ROOT/"native"/n for n in ("hsp.cpp","live_controller.cpp","pcode_cpu.cpp")],
               STAGE/"host-specializations.cpp",STAGE/"z80-specializations.cpp"]
    subprocess.run(["clang++","-std=c++20","-arch","arm64","-O3","-flto=thin","-Wall","-Wextra","-Werror",
                    "-DLEX480_PRECOMPILED_HOST","-DLEX480_PRECOMPILED_Z80","-DLEX480_HALL_RESET_PROBE",
                    *(["-DLEX480_HALL_PAGE_SEAM"] if page_edges else []),
                    "-I",str(ROOT/"native"),"-I",str(ROOT/"tools"),"-I",str(work),*map(str,sources),
                    "-framework","AudioToolbox","-framework","CoreFoundation","-o",str(binary)],check=True)
    return binary,bundle,driver_bus()


def load_run(directory,mode,signal):
    name = f"{mode}-{signal}"
    raw = directory/(name+".pcm")
    with (directory/(name+".tsv")).open() as f:
        rows = list(csv.DictReader(f,delimiter="\t"))
    failed = next((r for r in rows if int(r["status"])),None)
    return dict(pcm=raw.read_bytes(), rows=rows, error=failed,
                events=list(EVENT.iter_unpack(raw.with_suffix(".pcm.events").read_bytes())),
                contexts=raw.with_suffix(".pcm.contexts").read_bytes())


def render(binary,directory,mode,signal):
    name = f"{mode}-{signal}"
    with (directory/(name+".tsv")).open("w") as log:
        subprocess.run([str(binary),mode,str(signal),str(directory/(name+".pcm"))],stdout=log,check=True)
    with (directory/(name+".tsv")).open() as f:
        last = list(csv.DictReader(f,delimiter="\t"))[-1]
    print(directory.name,name,last["frame"],last["status"],last["fault"],flush=True)


def fetch_page(events,hsp,frame):
    page = [None]*80
    for tick,slave,kind,_,slot,lo,hi in events:
        if kind == 27 and slave == hsp and tick//80 <= frame:
            page[slot] = MicroWord(lo&65535,lo>>16&255,lo>>24,hi&255,hi>>8)
    check(all(page), "Missing initial WCS fetch")
    return tuple(page)


def boundary_witness(directory):
    """Compare the nine real ARU phases against a conventional two-word multiply."""
    run = load_run(directory,"cycle",7)
    check(run["error"]["fault"].endswith("(53b40000)"), "Different initial page boundary")
    frame,slot = 32947,59
    old,page = [fetch_page(run["events"],0,i) for i in (frame-1,frame)]
    previous,current = page[slot-1:slot+1]
    check(not previous.dp_n and current.dp_n and current.clock_enabled, "Unexpected latch/DP combination")
    pins,ra = current.coefficient_n&31,current.multiply&3
    # Encode the very same 5 coefficient pins and 2 register pins in U80.
    # The preceding U79 low digit and RA stay identical. Only this offline
    # electrical comparison uses the conventional pair; the AU runs original WCS.
    conventional = list(page)
    conventional[slot-1] = replace(previous,coefficient_n=(previous.coefficient_n&31)|(pins&7)<<5,
                                   multiply=(previous.multiply&15)|(pins&24)<<3|ra<<4)
    conventional[slot] = replace(current,multiply=current.multiply|4)
    raw = struct.unpack("<2048H",(RES/"experimental-proms.bin").read_bytes())
    prom = [n if n != 65535 else raw[i+1024] for i,n in enumerate(raw[:1024])]
    def trace(prog):
        state = 0 if old[-1].clock_enabled and old[-1].dp_n and old[-2].dp_n else 4
        clock = AruPromClock(prom[:512],prom[512:],state=state,sc_latch_n=1-old[-1].dp_n)
        for cycle in aru_cycles(old):
            clock.clock_addresses(cycle.control_base,cycle.coefficient_base)
        result = []
        for cycle in aru_cycles(prog,previous=old):
            if cycle.slot > slot+1 or (cycle.slot == slot+1 and cycle.phase != "B"): break
            ctl,coeff = cycle.control_base|clock.state,cycle.coefficient_base|clock.state
            check(prom[ctl] <= 255 and prom[512+coeff] <= 255, "Unresolved PROM pins")
            value = clock.clock_addresses(cycle.control_base,cycle.coefficient_base)
            if cycle.slot >= slot-1:
                result.append((cycle.slot,cycle.phase,ctl,coeff,cycle.read_register,astuple(value)))
        return result
    real,canonical = trace(page),trace(conventional)
    check(len(real) == 9 and real == canonical, "Canonical pair has different electrical inputs")
    return dict(block=32768,frame=frame,slot=slot,hsp=0,original_fault=run["error"]["fault"],
                original_words=[astuple(previous),astuple(current)],
                offline_reference_words=[astuple(v) for v in conventional[slot-1:slot+1]],
                equal_prom_addresses_pins_ra=True,phase_rows=real)


def render_cases(initial=False):
    OUT.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=OUT) as directory:
        binary,bundle,bus = build(Path(directory),not initial)
        for grant in (79,92):
            folder = (OUT/"before" if initial else OUT)/f"{grant}T"
            folder.mkdir(parents=True,exist_ok=True)
            (bundle/"reset-clock.txt").write_text(fixture_text(bus,grant))
            capture = bundle/"capture-fetches"
            capture.touch()
            render(binary,folder,"cycle",7)
            capture.unlink()
            if initial:
                continue
            for signal in (0,1,3,"noise","silence"):
                render(binary,folder,"cycle",signal)
            render(binary,folder,"cycle-effects",7)


def plateau(raw, start, end):
    offset = start
    longest = (0,0,(0,0))
    for pair,group in itertools.groupby(struct.iter_unpack("<ii",raw[start*8:end*8])):
        count = sum(1 for _ in group)
        if count > longest[0]:
            longest = (count,offset,pair)
        offset += count
    count,first,value = longest
    return dict(first=first, frames=count, ms=count/48, value=value)


def display_checks():
    factory = Path((RES/"prepared-paths.txt").read_text().splitlines()[0])
    run_guest(factory,OUT,script="ReadLarc.java",extra=("--size-cycle",),success="Live Hall Size cycle displays complete")
    expected = {}
    with (STAGE/"hall-size-v410/maps/hall-dependent.tsv").open() as f:
        for r in csv.DictReader(f,delimiter="\t"):
            expected[tuple(int(r[k]) for k in ("size","dco_group","index","word"))] = r["display"]
    groups = {}
    with (OUT/"live-displays.tsv").open() as f:
        for r in csv.DictReader(f,delimiter="\t"):
            size,dco,idx,w = [int(r[k]) for k in ("size","dco","index","word")]
            step = int(r["step"])
            check(size == (30,*WORDS)[step] and (dco >= 10) == (r["group"] == "cycle-effects"),"Unexpected live LARC state")
            check(expected[size,10 if dco >= 10 else 0,idx,w] == r["display"],"Live formatter differs from 4.10 archive")
            key = (r["grant"],r["group"],step)
            entry = groups.setdefault(key,dict(size_word=size,dco=dco,scale=int(r["size_scale"]),positions=0))
            entry["positions"] += 1
            if w == int(r["current"]): entry["rt_mid" if idx == 2 else "spread"] = r["display"]
    check(len(groups) == 16 and all(g["positions"] == 320 for g in groups.values()), "Missing live display check")
    return {f"{g}-{mode}-{step}":value for (g,mode,step),value in groups.items()}


def analyze():
    programs = {}
    audio = {}
    for grant in (79,92):
        folder = OUT/f"{grant}T"
        runs = {str(s):load_run(folder,"cycle",s) for s in (0,1,3,7,"noise","silence")}
        runs["effects"] = load_run(folder,"cycle-effects",7)
        audio[grant] = runs
        timing = {}
        for name,r in runs.items():
            check(not r["error"] and len(r["pcm"]) == TOTAL*8 and len(r["rows"]) == TOTAL//BLOCK, f"{grant}/{name}: incomplete AU render")
            times = [(int(row["render_ns"]),int(row["frame"])) for row in r["rows"]]
            maximum,frame = max(times)
            timing[name] = dict(blocks=len(times),max_ns=maximum,frame=frame,missed=sum(t*48000>BLOCK*10**9 for t,_ in times))
        main = runs["7"]
        changes = [e for e in main["events"] if e[2] == 9]
        returns = [e for e in main["events"] if e[2] == 10]
        check([e[5] for e in returns] == list(WORDS) and [(e[0]//80,e[5]) for e in changes] == list(zip(EDITS,WORDS)),
              "Incorrect sequence of Size edits")
        tail = []
        for j,(edit,hit,done,limit) in enumerate(zip(EDITS,HITS,returns,(*EDITS[1:],TOTAL))):
            check(done[0] < hit*80,"Strike preceded original Size handler return")
            segment = [e for e in main["events"] if edit*80 <= e[0] < done[0]]
            first = next(e for e in segment if e[2] == 23 and e[1] == 0)
            ack = next(e for e in segment if e[2] == 17 and e[1] == 0)
            check(ack[4]==0x49b00 and ack[0]-first[0]==grant and sum(e[2]==17 for e in segment)==32
                  and [e[5] for e in segment if e[2]==14]==[13,15,13,15,7,15,7,15]
                  and [(e[1],e[4],e[5]) for e in segment if e[2]==20]==[(h,0x4001,1) for h in (0,0,1,1)],
                  "Missing original reset, bus grants or IOEN writes")
            pos = runs[str((1<<(j+1))-1)]["pcm"]
            neg = runs[str((1<<j)-1)]["pcm"]
            check(pos[:8*(hit+2)]==neg[:8*(hit+2)],"Wet control differs before or at the direct frame")
            diffs = [(i+hit, (l-x,r-y)) for i,((l,r),(x,y)) in enumerate(zip(
                struct.iter_unpack("<ii",pos[hit*8:limit*8]),struct.iter_unpack("<ii",neg[hit*8:limit*8]))) if l!=x or r!=y]
            check(diffs and all(any(p[ch] for _,p in diffs) for ch in (0,1)),"No new stereo wet")
            held = plateau(runs["noise"]["pcm"],edit,hit)
            impulse_hold = plateau(main["pcm"],edit,hit)
            check((held["first"],held["frames"]) == (impulse_hold["first"],impulse_hold["frames"]),
                  "Held interval depends on excitation")
            tail.append(dict(meters=METERS[j],edit=edit,done_zclk=done[0],handler_ms=(done[0]/80-edit)/48,
                             hit=hit,response=diffs[0][0],response_ms=(diffs[0][0]-hit)/48,wet_frames=len(diffs),
                             delta_peak=[max(abs(p[ch]) for _,p in diffs) for ch in (0,1)],
                             broadband_hold=held,impulse_hold=impulse_hold,first_busack_t=ack[0]-first[0]))
        programs[str(grant)] = dict(transitions=tail,timing=timing,
                pcm_sha256={k:hashlib.sha256(r["pcm"]).hexdigest() for k,r in runs.items()})
    a,b = audio[79],audio[92]
    same = {k:a[k]["pcm"]==b[k]["pcm"] for k in a}
    observations = {}
    for kind,name in [(0,"wcs_writes"),(11,"page_selection"),(27,"words_fetched")]:
        one,two = ([e for e in runs["7"]["events"] if e[2]==kind] for runs in (a,b))
        observations[name] = dict(count=len(one),identical=one==two,
            first_difference=next(([x,y] for x,y in itertools.zip_longest(one,two) if x!=y),None))
    waves = {name:save_wave(OUT/(name+".wav"),a[key]["pcm"]) for name,key in
             (("Large-Hall-37-38-4-37-new-strikes","7"),("Large-Hall-37-38-4-37-no-new-strikes","0"))}
    displays = display_checks()
    report = dict(rate=48000,block=BLOCK,frames=TOTAL,deadline_ms=1000*BLOCK/48000,cases=programs,
                  identical_pcm=same,wcs=observations,displays=displays,waves=waves,
                  pause_definition="Longest constant stereo output under continuous deterministic broadband input; verified with impulses.")
    (OUT/"cycle-report.json").write_text(json.dumps(report,indent=2)+"\n")
    check(all(same.values()) and all(o["identical"] for o in observations.values()),"Bus windows differ; see cycle-report.json")
    return report


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--render-only",action="store_true")
    group.add_argument("--analyze-only",action="store_true")
    group.add_argument("--initial",action="store_true",help="Reproduce the original page-seam failure only")
    args = parser.parse_args()
    if args.initial:
        render_cases(True)
    elif not args.analyze_only:
        if not (OUT/"before/79T/cycle-7.pcm.events").is_file():
            render_cases(True)
        evidence = boundary_witness(OUT/"before/79T")
        (OUT/"page-boundary.json").write_text(json.dumps(evidence,indent=2)+"\n")
        render_cases()
    if not args.render_only and not args.initial:
        analyze()
