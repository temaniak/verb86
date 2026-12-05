"""Instruction-level Z80 subset for the V4.10 HSP loader, not a full CPU."""
from pathlib import Path
import hashlib

class CPU:
    def __init__(self, firmware):
        self.mem = bytearray(65536)
        self.mem[:len(firmware)] = firmware
        self.a = self.bc = self.de = self.hl = 0
        self.pc, self.sp = 0x0180, 0x1cf0
        self.z = self.s = False
        self.mem[self.sp:self.sp+2] = b'\xff\xff'

    def fetch(self):
        x = self.mem[self.pc]
        self.pc = (self.pc + 1) & 0xffff
        return x

    def word(self):
        return self.fetch() | self.fetch() << 8

    def set_zs(self, x):
        self.z, self.s = x == 0, bool(x & 128)

    def store_word(self, addr, x):
        self.mem[addr] = x & 255
        self.mem[(addr+1)&65535] = x >> 8

    def step(self):
        at = self.pc
        op = self.fetch()
        if op == 0x3a:
            self.a = self.mem[self.word()]
        elif op == 0x32:
            self.mem[self.word()] = self.a
        elif op == 0xb7:
            self.set_zs(self.a)
        elif op in (0x01, 0x11, 0x21):
            setattr(self, {1:'bc',17:'de',33:'hl'}[op], self.word())
        elif op in (0xca, 0xc3, 0xc4):
            addr = self.word()
            if op == 0xc3 or self.z == (op == 0xca):
                if op == 0xc4:
                    self.sp = (self.sp-2) & 65535
                    self.store_word(self.sp, self.pc)
                self.pc = addr
        elif op == 0xed and self.fetch() == 0xb0:
            while True:
                self.mem[self.de] = self.mem[self.hl]
                self.hl, self.de, self.bc = ((self.hl+1)&65535, (self.de+1)&65535, (self.bc-1)&65535)
                if self.bc == 0:
                    break
        elif op == 0x4e:
            self.bc = (self.bc & 0xff00) | self.mem[self.hl]
        elif op == 0x46:
            self.bc = (self.bc & 255) | self.mem[self.hl] << 8
        elif op == 0xeb:
            self.de, self.hl = self.hl, self.de
        elif op == 0x0b:
            self.bc = (self.bc-1) & 65535
        elif op in (0x70, 0x71):
            self.mem[self.hl] = self.bc >> 8 if op == 0x70 else self.bc & 255
        elif op == 0x22:
            self.store_word(self.word(), self.hl)
        elif op == 0xc9:
            self.pc = self.mem[self.sp] | self.mem[(self.sp+1)&65535] << 8
            self.sp = (self.sp+2) & 65535
        else:
            raise RuntimeError(f'Unsupported instruction {op:02x} at {at:04x}')

def main():
    root = Path(__file__).resolve().parents[1]
    slave = (root / 'roms/hsp-z80-v410.bin').read_bytes()
    host = (root / 'roms/host-68008-v410.bin').read_bytes()
    for address, expected in {
        0xb17b0:'665bff9e2493e9b7a28c99c5013d7af65ee2b6f2fd3b361cb0300fffe9e2acb8',
        0xb1992:'fcf30bfc61eed965c85687c6b6e80730deb04d62ae872f2a5f9e1c69f3d6ca42',
    }.items():
        cpu = CPU(slave)
        source = address - 0x20000
        # The harness models already-staged host data; normal host boot is out of scope.
        cpu.mem[0x1d02:0x1ee2] = host[source:source+480]
        for step in range(1, 200):
            cpu.step()
            if cpu.pc == 0xffff:
                break
        else:
            raise RuntimeError("loader did not return")
        actual = hashlib.sha256(b''.join(cpu.mem[p:p+80] for p in (0x4700,0x6700,0x4680,0x6680,0x4580,0x6580))).hexdigest()
        if actual != expected:
            raise RuntimeError(f'{address:#x}: unexpected WCS hash {actual}')
        print(f'PASS ROM block {address:#x}: 480 WCS bytes match after {step} interpreter steps')

if __name__ == '__main__':
    main()
