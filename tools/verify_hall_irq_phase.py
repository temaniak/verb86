"""Compare interrupt and first-grant placements on the saved Hall 37 -> 38 m stop."""

import argparse
import csv
import json
import os
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
STAGE = ROOT / "analysis/local/controller-aot-v410"


def rows(path):
    with path.open() as stream:
        return list(csv.DictReader(stream))


def check(condition, message):
    if not condition:
        raise ValueError(message)


def run_guest(probe, out, *, script="TraceHallIrqPhase.java", extra=(),
              success="Hall IRQ phase bus evidence complete"):
    installs = Path.home() / ".local/share/rea-tools"
    headless = os.environ.get("GHIDRA_HEADLESS", str(installs / "ghidra_12.1.4_PUBLIC/support/analyzeHeadless"))
    jdk = os.environ.get("JAVA_HOME", str(installs / "jdk-21.0.12.1+1/Contents/Home"))
    console = out / "replay-console.log"
    with tempfile.TemporaryDirectory() as prefs, console.open("w") as stream:
        env = dict(os.environ, JAVA_HOME=jdk, PATH=jdk+"/bin:"+os.environ["PATH"],
                   JAVA_TOOL_OPTIONS=os.environ.get("JAVA_TOOL_OPTIONS", "")+" -Duser.home="+prefs)
        subprocess.run([headless, str(ROOT/"ghidra"), "Lexicon480L", "-process", "host-68008-v410.bin",
                        "-readOnly", "-noanalysis", "-scriptPath", str(ROOT/"tools"), "-postScript",
                        script, str(probe), str(out), *map(str, extra), "-log", str(out/"replay-ghidra.log")],
                       env=env, stdout=stream, stderr=subprocess.STDOUT, check=True)
    check(success in console.read_text(), f"Guest replay failed. See {console}")


def bus_floor(trace, segment, fragments):
    selected = [r for r in trace if r["segment"] == segment]
    check(selected, f"Missing {segment}")
    code = sum(int(r["width"]) for r in selected if r["operation"] == "instruction")
    data = [r for r in selected if r["operation"] != "instruction"]
    rom = sum(int(r["width"]) for r in data if 0x60000 <= int(r["address"], 16) < 0xc0000)
    other = sum(int(r["width"]) for r in data) - rom
    # 8-bit 68008, no instruction cache. Allow an entire two-word prefetch at
    # EACH independently entered fragment. The repeated timer loop is 10 bytes.
    # U10 delays each ROM byte handshake by two 8 MHz clocks (service p. 4-16).
    # Other transfers are charged only one clock per byte. No internal time.
    fetches = max(0, code - 4*fragments)
    return dict(instruction_bytes=code, counted_fetch_bytes=fetches, rom_data_bytes=rom,
                other_data_bytes=other, minimum_8mhz_clocks=2*(fetches+rom)+other)


def analyze(probe, warm, out):
    stopped = json.loads((probe/"stop.json").read_text())
    check((stopped["sample_rate"], stopped["block"], stopped["previous_latch"], stopped["pending_write"],
           stopped["frozen_pc"]) == (48000, 256, 15, 13, "0x893c4"), "Unexpected saved stop")
    old = json.loads(warm.read_text())
    # The companion trace uses the older PCTL shadow. Match only common
    # pre-store events; all host write values below come from the corrected stop.
    events = rows(Path(old["prepared"]).parent/"live-bus.csv")
    reti = stopped["last_reti"]
    irq = max(int(r["zclk"]) for r in events if r["kind"] == "duart_irq" and int(r["zclk"]) < reti)
    slave = max(int(r["zclk"]) for r in events if r["kind"] == "strobe" and r["slave"] == "1"
                and r["pc"] == "0071" and r["address"] == "4002" and int(r["zclk"]) < reti)
    check(any(r["kind"] == "reti" and r["slave"] == "1" and int(r["zclk"]) == reti for r in events),
          "The companion trace and frozen stop disagree on RETI")
    check(any(int(r["zclk"]) == irq and r["kind"] == "host_ram" and r["pc"] == "673a4"
              and r["bytes"] == "00000000" for r in events), "Timer peak branch differs")
    check((irq, slave, reti) == (705148, 705291, 705309), "Different IRQ window")

    vectors = {int(r["number"]): [int(r["frozen"], 16), int(r["boot_result"], 16)]
               for r in rows(out/"vectors.csv")}
    check(vectors == {32: [0, 0x60118], 33: [0, 0x60118], 66: [0, 0x673ae],
                      68: [0, 0x671b4], 69: [0, 0x671b4]}, "Different firmware vector state")
    trace = rows(out/"irq-bus.csv")
    bounds = {s: bus_floor(trace, s, n) for s, n in
              [("irq2", 2), ("timer_entry", 2), ("timer_dispatch", 1), ("timer_body", 1)]}
    check(any(r["segment"] == "irq2" and r["pc"] == "0601dc" and r["address"] == "000100"
              and r["operation"] == "read" for r in trace), "RTOS root was not reached")
    check([r["address"] for r in trace if r["segment"] == "timer_body" and r["operation"] == "write"]
          == ["000000"], "Different outputs from the saved timer body")

    # After IACK, the level-2 vector read is compulsory. Omit the IRQ frame
    # itself; its exact order relative to IACK is unnecessary for this bound.
    irq2_floor = (4 + bounds["irq2"]["minimum_8mhz_clocks"]) * 12/25
    timer_floor = sum(bounds[s]["minimum_8mhz_clocks"] for s in
                      ("timer_entry", "timer_dispatch", "timer_body")) * 12/25
    # The captured SLAVEINT store is timestamped at retirement. Even allowing
    # it to assert anywhere in the entire 13 T LD (nn),A is conservative.
    earliest_slave = slave-13
    placements = {
        "irq2_immediately_admissible": round(earliest_slave + irq2_floor, 2),
        "previous_timer_serviced_first_without_level_2_nesting": round(irq + timer_floor + irq2_floor, 2),
    }
    check(all(t > reti for t in placements.values()), "RETI/reset coincidence was not excluded")

    host = [r for r in rows(probe/"host-bus.csv") if r["domain"] == "continuation"
            and r["operation"] in ("store", "object_rom_read", "slave_write_attempt")]
    check([(r["pc"], r["address"], r["value"]) for r in host] ==
          [("0893c4","0c0015","d"), ("08949e","04000e","10"), ("0894a6","0c0015","f"),
           ("0894c2","08a82a",""), ("0894c2","049b00","")], "Different first slave request")
    rom_reads = json.loads((probe/"bus-verification.json").read_text())["minimum_rom_byte_reads"]
    release_floor = rom_reads * 2 * 12/25
    staged = rows(warm.parent.parent/"reset-38m.csv")
    page = next(r for r in staged if r["domain"] == "z80" and r["slave"] == "0" and r["address"] == "4000")
    end = int(page["local_z80_t"])
    check((page["pc"], page["bytes"], end) == ("000c","00",92), "Different original PGSEL write")
    # Vary just the external request time; grant boundaries and strobes are
    # outputs of the Z80 replay. Both ends of one host-clock phase are tested.
    grants = rows(out/"grant-cases.csv")
    cases = {}
    for label, clocks, stop, t, expected in [("early",160,"000c",end-13,[]),
                                            ("late",188,"000f",end,[("000c","4000","00")])]:
        inputs = [12*clocks, 12*(clocks+1)]
        for request in inputs:
            r = [e for e in grants if int(e["request_96mhz"]) == request]
            writes = [(e["pc"], e["address"], e["value"]) for e in r if e["operation"] == "strobe"]
            check(r and r[-1]["operation"] == "conditional_grant" and r[-1]["address"] == "049b00"
                  and r[-1]["pc"] == stop and int(r[-1]["grant_z80_t"]) == t and writes == expected,
                  f"Unexpected grant for request at {request}/96 MHz")
        window = [q/25 for q in inputs]
        check(window[0] > release_floor, "Placement below the host's lower bound")
        cases[label] = dict(request_window_t_from_first_opcode=window, grant_t=t, next_pc=stop,
                            pgsel_writes_before_grant=len(expected))

    return dict(sample_rate=48000, block=256, modeled_zclk_hz=3840000, host_clock_hz=8000000,
                anchors={n: dict(zclk=t, frame=t//80, slot=t%80) for n, t in
                         [("timer_irq",irq), ("slave_strobe_retired",slave), ("slave_reti",reti)]},
                vector_pairs_frozen_and_original_init=vectors, bus_lower_bounds=bounds,
                irq2_to_partial_kernel_path_min_t=irq2_floor, timer_only_min_t=timer_floor,
                earliest_partial_kernel_arrival_by_assumption=placements, cursor_at_pctl=stopped["host_cursor"],
                release_to_first_sram_request_min_t=release_floor, conditional_first_grants=cases,
                assumptions=["The IRQ2 bound applies to a loader continuation caused by the final SLAVEINT.",
                             "The timer-only branch has DUART1 status 08, DUART2 status 00 and no nesting until completion.",
                             "Request windows are test inputs relative to the first Z80 opcode. Host delays from the pin-level reset are unknown."],
                physical_edges={k: None for k in ("wco_to_iack2", "sp0wr_reset", "sp0wr_release",
                                                   "slave_as_049b00", "busack0")},
                required_observation="Common WCO/ZCLK, IACK2, SP0WR/data D1, slaveAS for 049b00, BUSACK0 and PGSEL0; include IRQ5/IACK5 and 8MCLK/DTACK to reproduce host latency.",
                size_wet_after_restart_verified=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stage", type=Path, default=STAGE)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    stage = args.stage.resolve()
    probe = stage/"hall-pctl-38-v410/probe"
    out = args.output.resolve() if args.output else stage/"hall-phase-diff-v410"
    out.mkdir(parents=True, exist_ok=True)
    run_guest(probe, out)
    report = analyze(probe, stage/"hall-size-v410/warm-38m/report.json", out)
    path = out/"phase-report.json"
    path.write_text(json.dumps(report, indent=2)+"\n")
    print(path)


if __name__ == "__main__":
    main()
