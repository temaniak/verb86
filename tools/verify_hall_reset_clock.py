"""Compare the unmodified guard and two bus-grant cases on the verified Hall driver handoff."""
import csv
import ctypes as ct
from hashlib import sha256
import json
import math
from pathlib import Path
import struct
import subprocess
import tempfile
import wave

from src.experimental_prom import build_proms
from src.experimental_render import pcm24, write_wave
from src.factory_smoke import load_diagnostics
from src.native_controller import Event, NativeController
from tools.build_larc_scales import generate
from tools.verify_hall_irq_phase import ROOT, STAGE, check, run_guest
from tools.verify_hall_readiness import verify
from tools.verify_hall_size_restart import BLOCK, EDIT_FRAME

OUT = STAGE/"hall-reset-clock-v410"
READY = STAGE/"hall-ready-v410"
WORD = STAGE/"hall-pctl-38-v410/probe/word-clock-input"
RES = STAGE/"larc-all-v410/candidate/Lexicon480LProbe.component/Contents/Resources"


def original_driver(m, factory_ram, prepared):
    digest = json.loads((READY/"readiness.json").read_text())["audio_unit"]["driver_ram_sha256"]
    check(sha256(factory_ram[0xe408:0xe474]).hexdigest() == digest, "Different factory readiness state")
    events, pcs = [], set()
    releases = 0
    for _ in range(25000):
        pc = m.pc
        if pc == 0x89930 and releases == 2:
            break
        pcs.add(pc)
        m.step()
        clocks = m.lib.hall_nominal_clocks() - m.last_strobe_clock
        for i in range(m.lib.hall_events()):
            e = m.lib.hall_bus()[i]
            if e.write and (e.address == 0xc0015 or
                            e.pc in (0x8949e,0x894d6,0x894ea,0x8950e,0x894c2,0x894fc)):
                events.append((clocks, e.pc, e.address, e.value))
                releases += e.pc == 0x895bc
    else:
        raise ValueError(f"Original reset driver did not return to mailbox send: {m.pc:06x}")
    check(events[0][1:] == (0x893c4,0xc0015,13) and releases == 2, "Different reset traffic")
    pcs.update((0x89534,0x895bc))
    (OUT/"driver-pcs.txt").write_text("".join(f"{p:x}\n" for p in sorted(pcs)))
    with (OUT/"driver-bus.tsv").open("w") as log:
        log.write("nominal_clocks_from_slaveint\tpc\taddress\tvalue\n")
        for c,p,a,v in events:
            log.write(f"{c}\t{p:06x}\t{a:06x}\t{v:02x}\n")
    return factory_ram[0xe408:0xe474], prepared, events


def join_code(target, sources):
    tables = [p.read_bytes() for p in sources]
    check(all(t[:4] == b"L4P1" for t in tables), "Different translation format")
    count = sum(int.from_bytes(t[4:8], "big") for t in tables)
    target.write_bytes(b"L4P1"+count.to_bytes(4,"big")+b"".join(t[8:] for t in tables))


def input_bundle(work, driver, prepared):
    bundle = work/"hall"
    bundle.mkdir()
    for p in WORD.iterdir():
        if p.name not in ("host.state","host.pcode","z80-0.pcode","z80-1.pcode"):
            (bundle/p.name).symlink_to(p.resolve())
    image = bytearray((prepared/"host.state").read_bytes())
    start = len(image)-0x100000+0xe408
    image[start:start+len(driver)] = driver
    (bundle/"host.state").write_bytes(image)
    factory = Path((RES/"prepared-paths.txt").read_text().splitlines()[0])
    join_code(bundle/"host.pcode", [WORD/"host.pcode", factory/"host.pcode", OUT/"factory-host.pcode", OUT/"reset-driver.pcode"])
    for i in range(2):
        join_code(bundle/f"z80-{i}.pcode", [WORD/f"z80-{i}.pcode",factory/f"z80-{i}.pcode"])
    return bundle


def direct(bundle, library, case, fresh, strike, total):
    board = NativeController(bundle, build_proms(load_diagnostics()), library=library)
    output = bytearray()
    trace = []
    first = None
    fresh_status = None
    for frame in range(0, total, BLOCK):
        samples = [(0x10000, 0x8000) if i in (0, 4096) or (fresh and i == strike) else (0, 0)
                   for i in range(frame, frame+BLOCK)]
        try:
            pcm, _ = board.process(samples, [(0,0,31)] if frame == EDIT_FRAME else [])
            for sample in pcm:
                output.extend(struct.pack("<ii", *sample))
            if frame == strike:
                fresh_status = "ok"
        except RuntimeError as err:
            if first is None:
                state = board.snapshot(-1)
                ram = ct.string_at(state.ram, state.ram_size)
                first = dict(frame=frame, error=str(err), pc=hex(state.pc), zclk=state.tick,
                             shadow=ram[0xe450], latch=ram[0xc0015],
                             slave_pcs=[hex(board.snapshot(i).pc) for i in range(2)])
                if fresh and case == "guard":
                    for i in range(2):
                        z = board.snapshot(i)
                        (OUT/f"{case}-hsp{i}.ram").write_bytes(ct.string_at(z.ram,z.ram_size))
            if frame == strike:
                fresh_status = str(err)
        raw = board.trace()
        # A stopped board keeps the last call's trace. Record that failing block once.
        if first is None or frame == first["frame"]:
            for e in (Event*(len(raw)//ct.sizeof(Event))).from_buffer_copy(raw):
                if e.kind >= 14 or (e.kind == 1 and e.address in (0x4000,0x4001,0x4002,0x4003)) or e.kind in (9,10):
                    trace.append((e.tick, e.slave, e.kind, e.pc, e.address, e.value, e.size))
        if first and frame >= strike:
            break
    if fresh:
        with (OUT/(case+"-edges.tsv")).open("w") as f:
            f.write("grid96\tzclk\thsp\tkind\tpc\taddress\tvalue\n")
            for t,s,k,p,a,v,sub in trace:
                f.write(f"{t*25+(sub if k>=14 else 0)}\t{t}\t{s}\t{k}\t{p:06x}\t{a:06x}\t{v:x}\n")
    return bytes(output), trace, dict(first_error=first, fresh_block_status=fresh_status)


def fixture_text(events, grant):
    rows = [str(grant)]
    i = 0
    while i < len(events):
        c,p,a,v = events[i]
        width = 1
        if p in (0x894c2,0x894fc):
            c2,p2,a2,v2 = events[i+1]
            check((c2,p2,a2) == (c,p,a+1), "Misordered byte transfer")
            v, width = (v<<8)|v2, 2
            i += 1
        rows.append(f"{c} {p:x} {a:x} {v:x} {width}")
        i += 1
    return "\n".join(rows)+"\n"


def build_test(work):
    includes = ["-I", str(ROOT/"native"), "-I", str(ROOT/"tools"), "-I", str(work)]
    flags = ["clang++","-std=c++20","-O2","-Wall","-Wextra","-Werror","-DLEX480_HALL_RESET_PROBE",*includes]
    sources = [str(ROOT/"native"/n) for n in ("live_controller.cpp","hsp.cpp","pcode_cpu.cpp")]
    lib = work/"libclock.dylib"
    subprocess.run([*flags,"-dynamiclib",*sources,"-Wl,-install_name,"+str(lib),"-o",str(lib)],check=True)
    binary = work/"MacOS/hall-clock-au"
    binary.parent.mkdir()
    generate(STAGE/"larc-v410/maps",work/"larc-scales.inc",diagnostic_size=True)
    subprocess.run([*flags,str(ROOT/"tools/hall_ready_au.cpp"),str(lib),"-framework","AudioToolbox",
                    "-framework","CoreFoundation","-o",str(binary)],check=True)
    return binary, lib


def check_clock(trace, grant, strike):
    pctl = [e[5] for e in trace if e[2] == 14]
    check(pctl == [13,15,13,15,7,15,7,15], "Unexpected U30 reset sequence")
    check([sum(e[1:3] == (hsp,18) for e in trace) for hsp in (0,1)] == [512,512],
          "Incomplete original SRAM transfers")
    check(sum(e[2] == 17 for e in trace) == 32, "Incomplete BUSACK sequence")
    check([(e[1],e[3],e[4],e[5]) for e in trace if e[2] == 20] ==
          [(h,0x19,0x4001,1) for h in (0,0,1,1)], "Missing original IOEN write")
    for hsp in (0,1):
        wait = [e[0] for e in trace if e[1:3] == (hsp,21)]
        release = [e[0] for e in trace if e[1:3] == (hsp,22)]
        check(wait and release == [(t//80+1)*80 for t in wait], "WAITEN did not release at next PCCLR")
    start = next(e for e in trace if e[1:3] == (0,23))
    request = next(e for e in trace if e[1:3] == (0,16))
    ack = next(e for e in trace if e[1:3] == (0,17))
    pgsel = next(e for e in trace if e[1:5] == (0,1,0x0c,0x4000) and e[0] >= start[0])
    check(request[4] == ack[4] == 0x49b00 and request[0]*25+request[6] < ack[0]*25,
          "First bus ownership without decoded SRAM access")
    check(ack[0]-start[0] == grant and ack[3] == (0x0c if grant == 79 else 0x0f),
          "Observed BUSACK differs from requested case")
    if grant == 79:
        check(pgsel[0] > ack[0], "PGSEL should retire after early BUSACK")
    else:
        check(pgsel[0] == ack[0] and trace.index(pgsel) < trace.index(ack),
              "PGSEL should retire at the late grant before BUSACK")
    changes = [e for e in trace if e[2] in (9,10)]
    check([(e[2],e[5]) for e in changes] == [(9,31),(10,31)] and changes[0][0] == EDIT_FRAME*80,
          "Changed Size did not complete once on the same board")
    done = changes[-1][0]
    check(done < strike*80, "New strike arrived before Size completed")
    return dict(first_as_grid96=request[0]*25+request[6], first_ack_zclk=ack[0],
                first_pgsel_zclk=pgsel[0], parameter_done_zclk=done,
                parameter_done_frame=done//80, parameter_done_slot=done%80)


def compare_strike(audio, strike, total):
    positive = audio["strike"]
    control = audio["no-strike"]
    check(len(positive) == len(control) == total*8, "Incomplete render in strike comparison")
    # AU has one frame of latency. Exclude both the input frame and its direct output.
    start = strike+2
    check(positive[:(strike+1)*8] == control[:(strike+1)*8], "Premature stimulus difference")
    difference = [(l-cl,r-cr) for (l,r),(cl,cr) in
                  zip(struct.iter_unpack("<ii", positive[start*8:]), struct.iter_unpack("<ii", control[start*8:]))]
    changed = [i+start for i,v in enumerate(difference) if v != (0,0)]
    late = difference[strike+BLOCK-start:]
    check(changed and all(any(p[ch] for p in late) for ch in (0,1)),
          "No independent stereo response after new impulse")
    return dict(first_difference_after_direct_frame=changed[0], last_difference_frame=changed[-1],
                different_after_strike_frames=len(changed), valid_after_strike_frames=len(difference),
                tail_measurement_start=strike+BLOCK, tail_measurement_frames=len(late),
                tail_different_frames=sum(p != (0,0) for p in late),
                tail_difference_peak=[max(abs(p[ch]) for p in late) for ch in (0,1)],
                tail_difference_rms=[math.sqrt(sum(p[ch]**2 for p in late)/len(late)) for ch in (0,1)])


def save_wave(path, raw):
    payload = pcm24(struct.iter_unpack("<ii",raw))
    write_wave(path,payload)
    with wave.open(str(path),"rb") as f:
        check((f.getframerate(),f.getsampwidth(),f.getnchannels(),f.getnframes()) == (48000,3,2,len(raw)//8)
              and f.readframes(f.getnframes()) == payload, "WAV differs from the internal AU output")
    return dict(file=path.name, file_sha256=sha256(path.read_bytes()).hexdigest(),
                pcm24_sha256=sha256(payload).hexdigest())


def do_case(work, binary, lib, bundle, events, grant):
    label = f"grant-{grant}" if grant else "guard"
    strike,total = (16384,65536) if grant else (12288,16384)
    if grant:
        (bundle/"reset-clock.txt").write_text(fixture_text(events, grant))
    result = dict(size_change_frame=EDIT_FRAME, new_strike_frame=strike, requested_frames=total)
    audio = {}
    for fresh in ([True,False] if grant else [True]):
        suffix = "strike" if fresh else "no-strike"
        pcm, trace, direct_result = direct(bundle,lib,label,fresh,strike,total)
        path = work/(label+"-"+suffix+".pcm")
        au_log = OUT/(label+"-au-"+suffix+".tsv")
        with au_log.open("w") as log:
            subprocess.run([str(binary),"edit","strike" if fresh else "silent",str(path),str(strike),str(total)],
                           stdout=log,check=True)
        with au_log.open() as stream:
            au = list(csv.DictReader(stream,delimiter="\t"))
        audio[suffix] = path.read_bytes()
        check(audio[suffix] == bytes(8)+pcm, "Direct vs AU PCM mismatch including latency")
        failures = [r for r in au if r["status"]!="0"]
        err = direct_result["first_error"]
        check((not err and not failures) or (err and failures and err["frame"]==int(failures[0]["frame"]) and
              err["error"]==failures[0]["fault"]), "Direct vs AU first failure mismatch")
        hit = next(r for r in au if int(r["frame"]) == strike)
        check(hit["new_strikes_pulled"] == str(int(fresh)), "Unexpected post-edit stimulus")
        if grant:
            check(not err and not failures and len(au) == total//BLOCK, f"{label} failed in render: {err}")
            timing = check_clock(trace,grant,strike)
        if fresh:
            result.update(direct_result, au_first_status=int(failures[0]["status"]) if failures else 0,
                          au_strike_status=int(hit["status"]), direct_and_au_pcm_identical=True,
                          pcm_sha256=sha256(pcm).hexdigest(), au_frames=len(audio[suffix])//8,
                          au_successful_blocks=len(au)-len(failures))
            for kind,name in [(14,"pctl"),(17,"busack"),(20,"ioen"),(23,"cpu_start")]:
                result[name] = [dict(zclk=e[0],grid96=e[0]*25+e[6],hsp=e[1],pc=hex(e[3]),address=hex(e[4]),value=e[5])
                                for e in trace if e[2]==kind]
            result["dma_bytes"] = sum(e[2]==18 for e in trace)
            result["waiten_strobes"] = sum(e[2]==21 for e in trace)
            result["pcclr_releases"] = sum(e[2]==22 for e in trace)
            result["parameter_returns"] = sum(e[2]==10 for e in trace)
            if grant:
                result.update(timing)
            else:
                check(err and err["frame"] == 8704 and err["zclk"] == 705309 and err["pc"] == "0x893c4"
                      and (err["shadow"],err["latch"]) == (13,15) and not result["pctl"] and not result["ioen"]
                      and result["au_frames"] == 8704 and result["au_first_status"] == result["au_strike_status"] == -10863
                      and result["pcm_sha256"] == "343c704aa51647df2db4940fe02e6dd93836b14afdefd7ca95d56fc0b0f72c1e",
                      "Could not reproduce the original guard")
    if grant:
        result.update(compare_strike(audio,strike,total))
        result["au_pcm_sha256"] = {s:sha256(raw).hexdigest() for s,raw in audio.items()}
    return result, audio


def main():
    OUT.mkdir(exist_ok=True)
    driver, prepared, events = verify(READY, False, at_reset=original_driver)
    if not (OUT/"factory-host.pcode").is_file():
        run_guest(ROOT,OUT,script="TracePreset.java",extra=(1,0,"1.1","@hall-clock-code"),
                  success="Large Hall factory host code captured")
    run_guest(WORD, OUT, script="TraceHallClockCoverage.java", success="Hall reset driver translation complete")
    with tempfile.TemporaryDirectory(dir=OUT) as directory:
        work = Path(directory)
        bundle = input_bundle(work,driver,prepared)
        res = work/"Resources"
        res.mkdir()
        (res/"experimental-proms.bin").symlink_to(RES/"experimental-proms.bin")
        delay = (RES/"prepared-paths.txt").read_text().splitlines()[1]
        (res/"prepared-paths.txt").write_text(f"{bundle}\n{delay}\n")
        binary,lib = build_test(work)
        results, recorded = {}, {}
        report = dict(sample_rate=48000, block=BLOCK, grid_hz=96000000, zclk_hz=3840000,
                      host_clock_hz=8000000, driver_sha256=sha256(driver).hexdigest(),
                      clock_source="Nominal guest intervals and explicit bus hypotheses; no physical phase capture.",
                      cases=results)
        for grant in (0,79,92):
            result, audio = do_case(work,binary,lib,bundle,events,grant)
            results[str(grant)] = result
            print(grant,result["first_error"],result["dma_bytes"],len(result["ioen"]),flush=True)
            if grant:
                for which,raw in audio.items():
                    digest = result["au_pcm_sha256"][which]
                    if digest not in recorded:
                        suffix = "-new-strike" if which == "strike" else "-no-new-strike"
                        if grant == 92:
                            suffix += "-92T"
                        path = OUT/("Large-Hall-37-to-38m-AU-48k"+suffix+".wav")
                        recorded[digest] = save_wave(path,raw)
                    result.setdefault("wav",{})[which] = recorded[digest]
            else:
                run_guest(WORD,OUT,script="TraceHallClockCoverage.java",extra=("guard",),
                          success="Hall live Z80 translation complete")
                factory = Path((RES/"prepared-paths.txt").read_text().splitlines()[0])
                for i in range(2):
                    join_code(bundle/f"z80-{i}.pcode", [WORD/f"z80-{i}.pcode",factory/f"z80-{i}.pcode",
                        READY/f"hsp{i}-command04.pcode",OUT/f"guard-hsp{i}.pcode"])
        report["identical_au_pcm_between_grants"] = {
            s: results["79"]["au_pcm_sha256"][s] == results["92"]["au_pcm_sha256"][s] for s in ("strike","no-strike")}
        (OUT/"clock-report.json").write_text(json.dumps(report,indent=2)+"\n")


if __name__ == "__main__":
    main()
