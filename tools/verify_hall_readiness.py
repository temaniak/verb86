"""Replay the Hall mailbox handshake using the captured factory Z80s and a scheduled 68008."""
import argparse
import csv
import ctypes as ct
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import tempfile

from src.experimental_prom import build_proms
from src.factory_smoke import load_diagnostics
from src.native_controller import NativeController
from tools.build_larc_scales import generate
from tools.verify_hall_irq_phase import ROOT, STAGE, check, run_guest
from tools.verify_hall_scheduler import BoardBoundary, Machine, build
from tools.verify_hall_size_restart import BLOCK, FRAMES, stimulus


def hsp_library(out):
    target = out/"hall_hsp.dylib"
    subprocess.run(["clang++", "-std=c++20", "-O2", "-dynamiclib", "-I", str(ROOT/"native"),
                    str(ROOT/"tools/hall_ready_hsp.cpp"), str(ROOT/"native/pcode_cpu.cpp"),
                    "-o", str(target)], check=True)
    lib = ct.CDLL(str(target))
    for name, result, args in (
        ("ready_open", ct.c_void_p, [ct.c_char_p, ct.c_char_p]),
        ("ready_close", None, [ct.c_void_p]),
        ("ready_memory", ct.c_void_p, [ct.c_void_p]),
        ("ready_int", ct.c_bool, [ct.c_void_p]),
        ("ready_step", ct.c_uint, [ct.c_void_p]),
        ("ready_error", ct.c_char_p, [ct.c_void_p]),
        ("ready_pc", ct.c_uint, [ct.c_void_p]),
        ("ready_write", None, [ct.c_void_p, ct.c_uint, ct.c_uint]),
    ):
        fn = getattr(lib, name)
        fn.restype, fn.argtypes = result, args
    return lib


def peer_code(out, names):
    # Keep both real byte patterns at self-modifying instructions and at the
    # standby overlay (1b00). PcodeCpu checks the live opcode before dispatch.
    code = out/"peer-code"
    code.mkdir(exist_ok=True)
    warm = STAGE/"hall-pctl-38-v410/probe/word-clock-input"
    for channel, command in names:
        name = f"hsp{channel}-command{command:02x}"
        state = code/(name+".state")
        if not state.exists():
            state.symlink_to(out/(name+".state"))
        tables = [(out/(name+".pcode")).read_bytes(), (warm/f"z80-{channel}.pcode").read_bytes()]
        check(all(t[:4] == b"L4P1" for t in tables), "Unexpected instruction table")
        count = sum(int.from_bytes(t[4:8], "big") for t in tables)
        (code/(name+".pcode")).write_bytes(b"L4P1"+count.to_bytes(4,"big")+b"".join(t[8:] for t in tables))
    return code


class ReadinessMachine(Machine):
    def __init__(self, host, prepared, peerlib, directory):
        super().__init__(host, prepared)
        self.z80, self.directory = peerlib, directory
        self.peers = {}
        self.in_flight = None
        self.commands = []
        self.last_strobe_clock = None

    def load_peer(self, channel, command, digest):
        if channel in self.peers:
            self.z80.ready_close(self.peers.pop(channel))
        name = f"hsp{channel}-command{command:02x}".encode()
        peer = self.z80.ready_open(bytes(self.directory), name)
        check(peer, "Missing factory HSP checkpoint")
        self.peers[channel] = peer
        ram = ct.string_at(self.z80.ready_memory(peer), 0x10000)
        check(hashlib.sha256(ram).hexdigest() == digest and ram[0x1d00] == command,
              "Captured HSP does not match the pre-send factory trace")
        base = self.u(0xe41a + 4*channel)
        self.ram[base:base+0x2000] = ram[:0x2000]

    def close(self):
        for peer in self.peers.values():
            self.z80.ready_close(peer)
        self.peers.clear()

    def subroutine(self, entry, args, *, prepared_upload=False):
        ret, sp = self.pc, self.reg(15)
        self.call(entry, args)
        if prepared_upload:
            self.until({0x891c2}, 500)
            self.log("already_uploaded_board", resume="0892aa")
            self.jump(0x892aa)  # Keep the loader's actual C frame and task critical section.
        self.until({ret}, 10000)
        check(self.task() == self.main and self.reg(15) == sp - len(args)*4 and self.reg(0) == 0,
              f"Firmware call {entry:06x} did not return success on the same task")
        self.lib.hall_reg_set(15, sp)  # the C caller removes its arguments

    def finish_hsp(self):
        channel, command = self.in_flight
        peer = self.peers[channel]
        mem = self.z80.ready_memory(peer)
        base = self.u(0xe41a+4*channel)
        reply = dict(channel=channel, command=command, host_status_during_reply=self.u(0xe44a+channel, 1))
        for _ in range(50000):
            pc = self.z80.ready_pc(peer)
            reti = ct.string_at(mem+pc, 2) == b"\xed\x4d"
            previous = self.u(base+0x1d00, 1)
            strobe = self.z80.ready_step(peer)
            fault = self.z80.ready_error(peer)
            if fault:
                raise BoardBoundary(f"HSP{channel} PC {pc:04x}: {fault.decode()}")
            mailbox = ct.c_ubyte.from_address(mem+0x1d00).value
            if mailbox != previous:
                self.ram[base+0x1d00] = mailbox
                self.log("z80_mailbox_write", channel=channel, z80_pc=hex(pc), value=mailbox)
                reply["mailbox_clear_pc"] = hex(pc)
            if strobe == 0x4003:
                raise BoardBoundary(f"HSP{channel} WAITEN at {pc:04x} requires a sample boundary")
            if strobe == 0x4002:
                self.log("slaveint", channel=channel, z80_pc=hex(pc), mailbox=mailbox)
                check("slaveint_pc" not in reply, "Unexpected second SLAVEINT")
                reply["slaveint_pc"] = hex(pc)
                self.last_strobe_clock = self.lib.hall_nominal_clocks()
                self.lib.hall_irq2()  # U8 is driven exclusively by this observed Z80 bus write.
            if reti:
                check("slaveint_pc" in reply and mailbox == 0, "RETI without a mailbox completion")
                reply["reti_pc"] = hex(pc)
                ram = ct.string_at(mem, 0x10000)
                reply["ram_sha256"] = hashlib.sha256(ram).hexdigest()
                self.ram[base:base+0x2000] = ram[:0x2000]
                self.commands.append(reply)
                self.in_flight = None
                return
        raise BoardBoundary("Z80 handler exceeded instruction bound")

    def step(self):
        pc = self.pc
        statuses = tuple(self.ram[0xe44a:0xe44c])
        pins = self.u(0xc0015, 1)
        super().step()
        for channel, (before, after) in enumerate(zip(statuses, self.ram[0xe44a:0xe44c])):
            if before != after:
                self.log("status_store", writer=hex(pc), channel=channel, before=before, after=after)
        if pc == 0x892cc:
            self.log("mailbox_pointer_store", channel=self.reg(2), pointer=hex(self.reg(3)))
        if pc == 0x890ac:
            self.log("driver_publish", target=hex(self.u(self.reg(15)+4)), token=self.u(self.reg(15)+8))
        for i in range(self.lib.hall_events()):
            e = self.lib.hall_bus()[i]
            if not e.write:
                continue
            for channel, peer in self.peers.items():
                base = self.u(0xe41a+4*channel)
                if base <= e.address < base+0x2000:
                    self.z80.ready_write(peer, e.address-base, e.value)
            if e.address == 0xc0015 and e.pc == 0x899be:
                channel = self.reg(2) & 0xffff
                mask = self.u(0xa8824+channel, 1)
                reset = self.u(0xa882a+channel, 1)
                check(pins ^ e.value == mask and not e.value & mask and e.value & reset,
                      "No isolated active INT/ transition with released RESET/")
                check(self.in_flight is None and self.z80.ready_int(self.peers[channel]),
                      "INT/ did not reach an interruptible Z80")
                cmd = self.u(self.u(0xe432+4*channel), 1)
                self.in_flight = channel, cmd
                self.log("int_to_im1", channel=channel, pins=[pins, e.value], command=cmd)
                if channel == 0:
                    self.finish_hsp()  # Early causal cut: IPL is still 7, host status is 2.
        if pc == 0x899f2 and self.in_flight is not None:
            # Late causal cut on the sibling HSP. Neither placement assigns a
            # board clock or selects when the original kernel may run task 2.
            self.finish_hsp()


def run_au(out, prepared, ram):
    source = STAGE/"hall-pctl-38-v410/probe/word-clock-input"
    resources = STAGE/"larc-all-v410/candidate/Lexicon480LProbe.component/Contents/Resources"
    with tempfile.TemporaryDirectory(dir=out) as temp:
        work = Path(temp)
        bundle = work/"hall"
        bundle.mkdir()
        for file in source.iterdir():
            if file.name != "host.state":
                (bundle/file.name).symlink_to(file.resolve())
        # This audio runtime resumes a staged application, while the independent
        # scheduler probe boots the kernel and never runs the application main.
        # Transfer the driver's entire mailbox/control block from the actual
        # factory return. Other tasks' RAM and the settled CPUs belong to the AU.
        original = (prepared/"host.state").read_bytes()
        check(original[-0x100000+0x20000:-0x100000+0x40000] == ram[0x20000:0x40000],
              "Prepared ROM differs")
        handoff = bytearray(original)
        first, end = 0xe408, 0xe474
        mem = len(handoff)-0x100000
        handoff[mem+first:mem+end] = ram[first:end]
        (bundle/"host.state").write_bytes(handoff)
        res = work/"Resources"
        res.mkdir()
        (res/"experimental-proms.bin").symlink_to(resources/"experimental-proms.bin")
        delay = (resources/"prepared-paths.txt").read_text().splitlines()[1]
        (res/"prepared-paths.txt").write_text(f"{bundle}\n{delay}\n")
        generate(STAGE/"larc-v410/maps", work/"larc-scales.inc", diagnostic_size=True)
        binary = work/"MacOS/hall-size-au"
        binary.parent.mkdir()
        subprocess.run(["clang++", "-std=c++20", "-O2", "-I", str(ROOT/"native"), "-I", str(work),
                        str(ROOT/"tools/hall_ready_au.cpp"), str(ROOT/"native/live_controller.cpp"),
                        str(ROOT/"native/hsp.cpp"), str(ROOT/"native/pcode_cpu.cpp"), "-framework",
                        "AudioToolbox", "-framework", "CoreFoundation", "-o", str(binary)], check=True)
        def render(setting, stimulus):
            name = f"au-{setting}-{stimulus}"
            pcm = work/(name+".pcm")
            trace = out/(name+".tsv")
            with trace.open("w") as log:
                subprocess.run([str(binary), setting, stimulus, str(pcm)], stdout=log, check=True)
            with trace.open() as stream:
                return list(csv.DictReader(stream, delimiter="\t")), pcm.read_bytes()
        # Also render the archived input in the identical AU and build. This
        # isolates the driver RAM handoff from the audio entry/compile options.
        config = res/"prepared-paths.txt"
        config.write_text(f"{source}\n{delay}\n")
        reference, reference_pcm = render("reference", "strike")
        config.write_text(f"{bundle}\n{delay}\n")
        baseline, stock_pcm = render("factory", "strike")
        edited, edit_pcm = render("edit", "strike")
        check(len(baseline) == 64 and all(r["status"] == "0" for r in baseline), "Factory AU control failed")
        check(len(stock_pcm) == 16384*8 and stock_pcm[:8] == bytes(8), "Unexpected AU latency or format")
        stock_digest = hashlib.sha256(stock_pcm[8:]).hexdigest()
        check(all(r["status"] == "0" for r in reference), "Reference AU control failed")
        reference_digest = hashlib.sha256(reference_pcm[8:]).hexdigest()
        board = NativeController(source, build_proms(load_diagnostics()),
                                 library=STAGE/"hall-size-v410/native-build/liblex480_controller.dylib")
        known = bytearray()
        for frame in range(0, FRAMES, BLOCK):
            samples, _ = board.process([stimulus(i) for i in range(frame, frame+BLOCK)])
            for sample in samples:
                known.extend(struct.pack("<ii", *sample))
        check(reference_pcm[8:] == known, "AU reference differs from the original word-clock controller")
        check(stock_pcm == reference_pcm, "Mailbox state handoff altered factory audio")
        check(stock_pcm[:8192*8] == edit_pcm[:8192*8] and len(edit_pcm) >= 8192*8,
              "Pre-edit AU control differs")
        by_frame = {int(r["frame"]): r for r in edited}
        post = by_frame[12288]
        check(post["new_strikes_pulled"] == "1", "Fresh input not pulled in the edited AU")
        failures = [r for r in edited if r["status"] != "0"]
        edit_digest = hashlib.sha256(edit_pcm[8:]).hexdigest()
        reset_ref = json.loads((STAGE/"hall-kernel-root-v410/kernel-root-report.json").read_text())
        if failures and failures[0]["host_pc"] == "893c4":
            check(edit_digest == reset_ref["signed_18bit_in_stereo_s32le_sha256"],
                  "PCM differs before the archived PCTL stop")
        result = dict(route="direct v2 factory and render selector, private Size build", sample_rate=48000,
                      frames_per_block=256, edit_frame=8192, fresh_impulse_frame=12288,
                      fresh_impulse_pulled=True, pcm_format="stereo signed 18-bit in s32le, one AU latency frame",
                      factory_pcm_frames=len(stock_pcm)//8, factory_pcm_sha256_excluding_latency=stock_digest,
                      reference_pcm_sha256_excluding_latency=reference_digest,
                      factory_identical_to_reference_au=stock_pcm == reference_pcm,
                      native_reference_identical=True,
                      driver_ram_handoff=["0xe408","0xe474 (exclusive)"],
                      driver_ram_sha256=hashlib.sha256(ram[first:end]).hexdigest(),
                      successful_edit_frames=len(edit_pcm)//8, first_failed_block=failures[0] if failures else None,
                      fresh_impulse_render_status=int(post["status"]),
                      edited_pcm_sha256_excluding_latency=edit_digest,
                      pre_edit_last_block_peaks=[int(by_frame[7936][k]) for k in ("peak_l","peak_r")],
                      new_wet_verified=False)
        if not failures:
            silent, no_hit = render("edit", "silent")
            check(all(r["status"] == "0" for r in silent), "No-hit control render failed")
            tail = (12288+256)*8
            result["new_wet_verified"] = edit_pcm[:12288*8] == no_hit[:12288*8] and edit_pcm[tail:] != no_hit[tail:]
        return result


def verify(out, capture, *, at_reset=None):
    out.mkdir(parents=True, exist_ok=True)
    if capture or not (out/"factory.tsv").is_file():
        run_guest(ROOT, out, script="TracePreset.java", extra=(1, 0, "1.1", "@hall-ready"),
                  success="Hall factory readiness capture complete")
    prepared = Path(json.loads((STAGE/"hall-kernel-root-v410/patched-preparation/report.json")
                               .read_text())["prepared"])
    wcs = {}
    for file in sorted(out.glob("hsp*.wcs")):
        check(file.read_bytes() == (prepared.parent/file.name).read_bytes(), "Different factory WCS")
        wcs[file.name] = hashlib.sha256(file.read_bytes()).hexdigest()
    check(len(wcs) == 6, "Missing Hall reference pages")
    rows = [line.split("\t") for line in (out/"factory.tsv").read_text().splitlines()]
    loads = [(int(r[1]), *(int(x, 16) for x in r[2:5])) for r in rows if r[0] == "loader"]
    before = {(int(r[1]), int(r[2],16)): r for r in rows if r[0] == "send"}
    after = {(int(r[1]), int(r[2],16)): r for r in rows if r[0] == "return"}
    check(all(r[3:5] == ["2", "000000"] for r in (*before.values(), *after.values())), "Changed staged sender")
    host = build(out)
    control = Machine(host, prepared)
    control.boot()
    control.register_warm_driver()
    control.begin_size(prepared)
    control.until({0x603f8}, 10000)
    check(control.idle() and not control.pending and not control.pctl and host.hall_acks() == 0,
          "Different first wait on the unchanged sounding Hall checkpoint")
    blocked = control.blocked_state()
    m = ReadinessMachine(host, prepared, hsp_library(out), peer_code(out, before))
    try:
        m.boot()
        m.register_warm_driver()
        m.phase = "loader_tail"
        for args in loads:
            m.subroutine(0x89154, args, prepared_upload=True)
        for channel, cmd in before:
            m.phase = f"factory_hsp{channel}_{cmd:02x}"
            m.load_peer(channel, cmd, before[channel,cmd][-1])
            m.subroutine(0x89650, (channel,))
            check(m.u(0xe44a+channel, 1) == 2 and m.u(0xe454+4*channel) == 0,
                  "An old semaphore token survived the native acquisition")
            m.subroutine(0x89930, (channel,))
            check(m.commands[-1]["ram_sha256"] == after[channel,cmd][-1], "Different factory Z80 reply RAM")
            check(m.u(0xe44a+channel,1) == 1 and m.u(0xe454+4*channel) == 1, "Driver did not publish ready")
        for reply in m.commands:
            check(reply["host_status_during_reply"] == (2 if reply["channel"] == 0 else 3),
                  "Factory replies failed to bracket the 68008 status write")
        corrected = m.blocked_state()
        factory_ram = bytes(m.ram)
        m.begin_size(prepared)
        stop = None
        try:
            m.until({0x893c4, 0x603f8}, 35000)
            stop = f"host {m.pc:06x} before instruction"
        except BoardBoundary as exc:
            stop = str(exc)
        warm = [e for e in m.trace if e["phase"] == "size_37_38"]
        expected = [(0, 0x1f), (0, 0x1a), (1, 0x1f), (1, 0x1a)]
        if m.pc == 0x893c4:
            check([(e["channel"], e["command"]) for e in warm if e["event"] == "int_to_im1"] == expected
                  and [(e["target"], e["token"]) for e in warm if e["event"] == "driver_publish"]
                  == [("0xe454",1),("0xe454",1),("0xe458",1),("0xe458",1)],
                  "Reset reached without the four native send/completion transactions")
            m.log("reset_store_boundary", port=hex(m.reg(8)), value=hex(m.reg(1)&255))
        if at_reset is not None:
            check(m.pc == 0x893c4, "Clock probe requires the serviced 37 to 38 m reset")
            return at_reset(m, factory_ram, prepared)
        report = dict(archived_control=blocked, corrected_factory=corrected, wcs_sha256=wcs,
                      commands=m.commands, warm_stop=stop, warm_state=m.blocked_state(),
                      irq2_ack_count=host.hall_acks(), events=m.trace,
                      ordering="Z80 accepts the selected active INT/ edge. HSP0 runs its handler while IPL=7 "
                               "and status=2; HSP1 after the status=3 store. These are causal bounds only. "
                               "No WCO phase is assigned. Both CPUs use actual mailbox data and SLAVEINT writes.")
        report["audio_unit"] = run_au(out, prepared, factory_ram)
        # The next board experiment needs only the validated driver block.
        driver_ram = factory_ram[0xe408:0xe474]
        check(hashlib.sha256(driver_ram).hexdigest() == report["audio_unit"]["driver_ram_sha256"],
              "Driver handoff differs from the audio verification")
        (out/"driver-ram.bin").write_bytes(driver_ram)
        (out/"readiness.json").write_text(json.dumps(report, indent=2)+"\n")
        return factory_ram, prepared, report
    finally:
        m.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--capture", action="store_true", help="Regenerate the original factory checkpoints")
    args = parser.parse_args()
    _, _, result = verify(STAGE/"hall-ready-v410", args.capture)
    print(result["warm_stop"])
