"""Differential checks of the local HSP engine against the unchanged build 7."""
import ctypes as ct
from contextlib import ExitStack
import hashlib
import json
import struct

from src.native_hsp import DecodeError, RenderError, ROWS, USAGE, load_library
from tools.verify_delay_plan_realtime import BASE, FINAL, TRACE_RECORD, WORK


class Hsp:
    def __init__(self, path, stack):
        self.lib = load_library(path)
        self.board = self.lib.lex480_hsp_create()
        if not self.board:
            raise MemoryError("Missing HSP board")
        stack.callback(self.lib.lex480_hsp_destroy, self.board)
        self.lib.lex480_hsp_carry_prom_state.argtypes = [ct.c_void_p]
        self.lib.lex480_hsp_carry_prom_state.restype = None
        self.lib.lex480_hsp_plan_repeats.argtypes = [ct.c_void_p]
        self.lib.lex480_hsp_plan_repeats.restype = ct.c_bool

    def configure(self, images, rows, candidates, extend):
        self.lib.lex480_hsp_set_proms(self.board, *images[2:4], rows, candidates, extend)

    def prepare(self, images):
        error = DecodeError()
        ok = self.lib.lex480_hsp_prepare(self.board, *images, ct.byref(error))
        return ok, bytes(error), self.lib.lex480_hsp_plan_repeats(self.board)

    def render(self, frame):
        inp = (ct.c_uint32*2)((1973*frame+21)&0x3ffff,(3923*frame+75)&0x3ffff)
        out = (ct.c_int32*2)()
        error = RenderError()
        ok = self.lib.lex480_hsp_render(self.board,inp,out,1,ct.byref(error))
        return ok, bytes(error), bytes(out)

    def usage(self):
        rows, used = ROWS(), USAGE()
        self.lib.lex480_hsp_prom_usage(self.board,rows,used)
        return bytes(rows),bytes(used)


def equal(a, b, where):
    if a != b:
        raise ValueError(f"Different HSP result at {where}")
    return a


def check(trace, out):
    prom = (FINAL.parents[1]/"Resources/experimental-proms.bin").read_bytes()
    rows = ROWS.from_buffer_copy(prom)
    candidates = ROWS.from_buffer_copy(prom,ct.sizeof(ROWS))
    calls = {f:(repeat,pages) for f,repeat,*pages in TRACE_RECORD.iter_unpack(trace.read_bytes())}
    original = calls[0][1]
    with ExitStack() as stack:
        old,new = [Hsp(file,stack) for file in (BASE,FINAL)]
        for h in (old,new):
            h.configure(original,rows,candidates,True)
            h.lib.lex480_hsp_carry_prom_state(h.board)
        pcm_hash = hashlib.sha256()
        for frame in range(4096):
            if frame in calls:
                repeat,pages = calls[frame]
                ok,_,actual = equal(old.prepare(pages),new.prepare(pages),frame)
                if not ok or actual!=repeat: raise ValueError(f"Different captured seed at {frame}")
                equal(old.usage(),new.usage(),frame)
            ok,_,pcm = equal(old.render(frame),new.render(frame),frame)
            if not ok: raise ValueError(f"Failed captured frame {frame}")
            pcm_hash.update(pcm)
        complete_rows, _ = old.usage()

    # Keep successful and failing cases independent. Exercise a group boundary,
    # either outer-page seam, the held coefficient and the other HSP separately.
    cases = []
    for chip in range(2):
        for slot in (0,7,8,15,16,55,56,63,64,78,79):
            for lane,bit in ((0,1),(1,8),(2,31),(3,4),(4,64),(5,8)):
                cases.append((2+chip,slot,lane,bit))
        cases.extend([(chip,78,5,8),(chip,79,2,63),(chip,79,5,8),
                      (4+chip,0,0,31),(4+chip,0,5,8)])
    passed = rejected = 0
    for n,(index,slot,lane,bit) in enumerate(cases):
        changed = list(original)
        page = bytearray(changed[index])
        page[lane*80+slot] ^= bit
        changed[index] = bytes(page)
        with ExitStack() as stack:
            old,new = [Hsp(file,stack) for file in (BASE,FINAL)]
            for h in (old,new):
                h.configure(original,ROWS.from_buffer_copy(complete_rows),candidates,False)
                if n%2: h.lib.lex480_hsp_carry_prom_state(h.board)
            if not equal(old.prepare(original),new.prepare(original),"prime")[0]:
                raise ValueError("Invalid group-boundary test setup")
            equal(old.render(3),new.render(3),"prime audio")
            ok,_,_ = equal(old.prepare(changed),new.prepare(changed),cases[n])
            if ok:
                passed += 1
                equal(old.render(4),new.render(4),cases[n])
            else:
                rejected += 1
            if not equal(old.prepare(original),new.prepare(original),"restore")[0]:
                raise ValueError("Failed to restore the original plan")
            equal(old.render(5),new.render(5),"restored audio")
            equal(old.usage(),new.usage(),cases[n])

    # Same six WCS pages after PROM replacement must reproduce the real read error.
    with ExitStack() as stack:
        old,new = [Hsp(file,stack) for file in (BASE,FINAL)]
        for h in (old,new): h.configure(original,rows,candidates,True)
        if not equal(old.prepare(original),new.prepare(original),"warm plan")[0]:
            raise ValueError("Invalid original plan")
        _, warm_used = new.usage()
        missing = next(i for i,v in enumerate(warm_used[:512]) if v)
        invalid = ROWS.from_buffer_copy(complete_rows)
        invalid[missing] = 65535
        for h in (old,new): h.configure(original,invalid,candidates,False)
        ok,error,_ = equal(old.prepare(original),new.prepare(original),"replaced PROM")
        if ok: raise ValueError("Stale plan accepted a missing control PROM row")
        for h in (old,new): h.configure(original,rows,candidates,True)
        if not equal(old.prepare(original),new.prepare(original),"restored PROM")[0]:
            raise ValueError("Valid PROM replacement failed")
    report = dict(captured_prepares=len(calls),rendered_frames=4096,pcm_sha256=pcm_hash.hexdigest(),
                  all_prom_rows_and_used_masks_match=True,boundary_cases=len(cases),valid=passed,
                  original_errors_reproduced=rejected,removed_prom_row=missing,
                  invalidation_error=dict(zip((n for n,_ in DecodeError._fields_),struct.unpack("<6I",error))))
    out.write_text(json.dumps(report,indent=2)+"\n")
    return report


if __name__ == "__main__":
    print(check(WORK/"input-trace/edited.trace",WORK/"cache-differential.json"))
