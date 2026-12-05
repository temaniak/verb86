"""One local, instruction-ordered 68008 kernel/IRQ2 experiment for the warm 37 -> 38 m edit."""

import argparse
import csv
import ctypes as ct
import json
import os
from pathlib import Path
import struct
import subprocess

from tools.verify_hall_irq_phase import ROOT, STAGE, check
from tools.verify_hall_kernel_root import memory


class Event(ct.Structure):
    _fields_ = [(name, ct.c_uint) for name in ("pc", "address", "value", "write")]


class BoardBoundary(RuntimeError):
    pass


def build(out):
    source = Path(os.environ.get("MUSASHI_INCLUDE", Path.home()/"FizmoProject/third_party/mc68k/Musashi"))
    archive = Path(os.environ.get("MUSASHI_ARCHIVE", Path.home()/"FizmoProject/build/magwai/mc68k/lib68kEmu.a"))
    target = out/"hall_cpu.dylib"
    subprocess.run(["cc", "-O2", "-std=c11", "-dynamiclib", "-I"+str(source),
                    str(ROOT/"tools/hall_scheduler_cpu.c"), str(archive), "-o", str(target)], check=True)
    lib = ct.CDLL(str(target))
    lib.hall_bus.restype = ct.POINTER(Event)
    lib.hall_reg.restype = ct.c_uint
    return lib


def responses(warm):
    path = Path(json.loads(warm.read_text())["prepared"]).parent/"live-bus.csv"
    with path.open() as stream:
        rows = [r for r in csv.DictReader(stream) if 655360 <= int(r["zclk"]) <= 705309]
    commands = []
    for r in rows:
        if r["kind"] == "im1":
            commands.append(dict(slave=int(r["slave"]), command=int(r["bytes"],16),
                                 im1=int(r["zclk"])))
        elif r["kind"] == "strobe" and r["address"] == "4002":
            commands[-1]["strobe"] = int(r["zclk"])
        elif r["kind"] == "reti":
            check(r["bytes"] == "00" and int(r["slave"]) == commands[-1]["slave"], "Different mailbox reply")
            commands[-1]["reti"] = int(r["zclk"])
    check([(c["slave"], c["command"]) for c in commands] == [(0,31),(0,26),(1,31),(1,26)]
          and all("strobe" in c and "reti" in c for c in commands), "Different saved Size transaction")
    return commands


class Machine:
    def __init__(self, lib, prepared):
        self.lib = lib
        self.ram = bytearray(memory(prepared))
        for i, base in enumerate((0x48000, 0x4c000)):
            data = (prepared/f"z80-{i}.state").read_bytes()[-0x10000:]
            self.ram[base:base+0x2000] = data[:0x2000]
        self.buffer = (ct.c_uint8*len(self.ram)).from_buffer(self.ram)
        check(lib.hall_start(self.buffer), "CPU allocation failed")
        self.n = 0
        self.trace = []
        self.phase = "boot"
        self.main = None
        self.worker = None
        self.pending = []
        self.pctl = []
        self.woken = []
        self.pc = self.reg(16)

    def reg(self, n):
        return self.lib.hall_reg(n)

    def u(self, a, n=4):
        return int.from_bytes(self.ram[a:a+n], "big")

    def put(self, a, value, n=4):
        self.ram[a:a+n] = value.to_bytes(n, "big")

    def task(self):
        return self.u(0x446)

    def log(self, event, **fields):
        self.trace.append(dict(step=self.n, phase=self.phase, pc=f"{self.pc:06x}",
                               task=f"{self.task():04x}", event=event, **fields))

    def jump(self, pc):
        self.lib.hall_reg_set(16, pc)
        self.pc = pc

    def call(self, pc, args=()):
        sp = self.reg(15) - 4*(1+len(args))
        for i, word in enumerate((self.pc, *args)):
            self.put(sp+4*i, word)
        self.lib.hall_reg_set(15, sp)
        self.jump(pc)

    def step(self):
        pc = self.pc
        if pc in (0x66f5a,0x6701a,0x6702c,0x79e82,0x88fae,0x88fc6,0x893c4,0x894a6,0x894c2):
            self.log("instruction", d0=hex(self.reg(0)), sr=hex(self.reg(17)))
        if pc == 0x88fae:
            self.worker = self.task()
        if pc in (0x60880,0x6081e):
            self.log("wait" if pc == 0x60880 else "post", semaphore=hex(self.reg(8)),
                     token=hex(self.reg(1)), task_id=self.u(self.task()+0xd,1))
        if pc == 0x98498:
            self.log("wait_call", return_pc=hex(self.u(self.reg(15))),
                     semaphore=hex(self.u(self.reg(15)+4)), timeout=self.u(self.reg(15)+8))
        if pc == 0x89002:
            slave = self.reg(1)&0xffff
            self.log("driver_scan", slave=slave, status=self.u(0xe44a+slave,1))
        if pc == 0x6084e:
            tcb = self.reg(13)
            self.log("wake", target=hex(tcb), target_id=self.u(tcb+0xd,1),
                     semaphore=hex(self.reg(8)), saved_semaphore=hex(self.u(tcb+0x28)))
            self.woken.append((self.reg(8),tcb))
        if pc == 0x673ce:
            self.log("irq2_posts_completion", semaphore=hex(self.reg(8)), token=self.reg(1))
        if pc == 0x89018:
            self.log("worker_mailbox_test", address=hex(self.reg(8)), byte=self.u(self.reg(8),1),
                     slave=self.reg(1)&0xffff)
        acks = self.lib.hall_acks()
        self.pc = self.lib.hall_step()
        self.n += 1
        if self.lib.hall_acks() != acks:
            self.log("iack2", vector=66, vector_entry=hex(self.u(0x108)), sr=hex(self.reg(17)))
        if self.lib.hall_bad():
            raise BoardBoundary(f"unmodeled board access at PC {self.lib.hall_bad_pc():06x}, address {self.lib.hall_bad_address():06x}")
        if pc == 0x60f96:
            self.log("firmware_kernel_sr_store", writer="060f96", address="051c", value=hex(self.u(0x51c,2)))
        for i in range(self.lib.hall_events()):
            e = self.lib.hall_bus()[i]
            if e.write and e.address == 0xc0015:
                self.log("pctl_write", writer=f"{e.pc:06x}", value=hex(e.value))
                self.pctl.append((e.pc,e.value))
            if e.write and e.address in (0x49d00,0x4dd00) and e.value in (31,26):
                self.log("mailbox_command", address=hex(e.address), value=hex(e.value))
                self.pending.append((int(e.address == 0x4dd00),e.value))

    def until(self, addresses, limit):
        for _ in range(limit):
            if self.pc in addresses:
                return
            self.step()
        raise BoardBoundary(f"instruction bound at {self.pc:06x}")

    def boot(self):
        self.until({0x66eb8}, 5)
        self.log("prepared_board_after_self_test", resume="066f40")
        self.jump(0x66f40)
        self.until({0x79e82}, 50000)
        self.main = self.task()
        check(self.u(0x51c,2) == 0x2700 and self.u(self.main+0xd,1) == 1, "Boot did not dispatch task 1")
        self.log("scheduler_started", entry="079e82", sr=hex(self.reg(17)))

    def register_warm_driver(self):
        # Enter the documented driver registration on an actual scheduled task.
        # The saved Hall already contains the initialized audio board. Keep it
        # in place rather than probing expansion slots or downloading objects.
        self.phase = "warm_registration"
        ret = self.pc
        self.call(0x88f0a)
        self.step()  # LINK A6,-4, needed by the original C ABI status result
        check(self.pc == 0x88f0e, "Different driver registration prologue")
        self.log("prepared_board_registration", resume="088f74")
        self.jump(0x88f74)
        self.until({ret}, 10000)
        check(self.task() == self.main, "Registration returned on another task")

    def begin_size(self, prepared):
        board = (prepared/"board.state").read_bytes()
        magic, _, size = struct.unpack_from(">III", board)
        record = bytearray(board[12:])
        check(magic == 0x4c344231 and len(record)==size and int.from_bytes(record[16:18],"big")==30,
              "Prepared Hall is not at factory Size")
        record[16:18] = (31).to_bytes(2,"big")
        self.ram[0x8000:0x8000+len(record)] = record
        self.phase = "size_37_38"
        self.log("parameter", entry="07a778", raw=31)
        self.call(0x7a778, (0,0x8000))

    def waiting(self, tcb):
        if tcb is None or not self.u(tcb+0xf,1)&2:
            return None
        return self.u(tcb+0x28)

    def idle(self):
        # 603f8 follows the kernel's interrupt-unmask instruction. This boundary
        # is stable for the paired observation and does not specify a ZCLK tick.
        return (self.pc == 0x603f8 and self.reg(17)&0x700 == 0 and
                self.waiting(self.main) == 0xe454 and self.waiting(self.worker) == 0x400)

    def blocked_state(self):
        return dict(main_wait=hex(self.waiting(self.main) or 0), driver_wait=hex(self.waiting(self.worker) or 0),
                    hsp_status=[self.u(0xe44a+i,1) for i in range(2)],
                    mailbox_pointers=[hex(self.u(0xe432+4*i)) for i in range(2)],
                    hsp_ready_events=[self.u(0xe454+4*i) for i in range(2)],
                    mailbox_commands=list(self.pending), pctl_writes=list(self.pctl))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--stage", type=Path, default=STAGE)
    args = parser.parse_args()
    stage = args.stage.resolve()
    out = stage/"hall-scheduler-v410"
    out.mkdir(parents=True, exist_ok=True)
    prepared = Path(json.loads((stage/"hall-kernel-root-v410/patched-preparation/report.json").read_text())["prepared"])
    commands = responses(stage/"hall-size-v410/warm-38m/report.json")
    m = Machine(build(out),prepared)
    m.boot()
    m.register_warm_driver()
    m.begin_size(prepared)
    m.until({0x603f8},10000)
    check(m.idle() and not m.pending and not m.pctl, "Different first Size wait or ownership state")
    without_irq = m.blocked_state()
    m.log("idle_without_irq")
    m.step()
    m.until({0x603f8},16)
    check(m.idle() and m.blocked_state()==without_irq and m.lib.hall_acks()==0, "Control did not stay idle")
    # There is no outstanding HSP command at this point. This is a separate
    # pin stimulus on the same live CPU, explicitly not a Size-generated reply.
    # Do not change any semaphore, status byte, HSP mailbox, or task pointer.
    m.phase = "isolated_irq2"
    m.log("external_slaveint_control", reference_z80_strobe=commands[-1]["strobe"], irq=2)
    m.lib.hall_irq2()
    m.step()
    for _ in range(4000):
        if m.idle() and m.woken:
            break
        m.step()
    check(m.idle() and m.lib.hall_acks()==1 and m.woken==[(0x400,m.worker)],
          "IRQ2 did not wake the registered completion task exactly once")
    check(any(e["event"]=="iack2" and e["vector_entry"]=="0x673ae" for e in m.trace) and
          any(e["event"]=="irq2_posts_completion" and e["semaphore"]=="0x400" and e["token"]==1
              for e in m.trace), "Missing vector or original IRQ2 semaphore post")
    after_irq=m.blocked_state()
    check(after_irq==without_irq, "The IRQ control changed slave readiness or reached PCTL")
    check(any(e["pc"]=="088fc6" and e["task"]==f"{m.worker:04x}" for e in m.trace),
          "The completion task did not resume from its semaphore wait")
    stop = "the Size caller waits for HSP0 semaphore e454 before the first command or PCTL write"
    archive = json.loads((stage/"hall-pctl-38-v410/probe/stop.json").read_text())
    check([(e["slave"],e["status"]) for e in m.trace if e["event"]=="driver_scan"] ==
          [(0,2),(1,2),(2,0),(3,0),(4,0),(5,0)], "Different HSP readiness scan")
    report = dict(prepared_snapshot=str(prepared), bootstrap_sr=hex(m.u(0x51c,2)),
                  main_tcb=hex(m.main), worker_tcb=hex(m.worker),
                  before_irq=without_irq, after_irq=after_irq, irq2_acks=m.lib.hall_acks(),
                  wakeups=[dict(semaphore=hex(sem),tcb=hex(tcb),task_id=m.u(tcb+0xd,1))
                           for sem,tcb in m.woken],
                  archived_hsp_commands=commands, archived_audio_hz=archive["sample_rate"],
                  archived_block_frames=archive["block"], archived_pctl_pc=archive["frozen_pc"],
                  archived_pctl_cursor=archive["host_cursor"], actual_pctl_reset_observed=False,
                  original_irq_timing_observed=False, new_wet_verified=False,
                  scope="Architectural MC68000 execution of 68008 code; no time derived from the core. "
                        "Prepared-board entry after diagnostics, real driver registration in task 1; "
                        "Size called from task 1. No peripheral timers delivered during the immediate wait. "
                        "A separate external IRQ2 pulse at idle tests the consumer; no Size reply is invented.",
                  stop=stop, events=m.trace)
    target = out/"scheduler-report.json"
    target.write_text(json.dumps(report,indent=2)+"\n")
    print(target)
    print(stop)


if __name__ == "__main__":
    main()
