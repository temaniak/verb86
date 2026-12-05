"""Pass WCS bytes and the shared PROM candidates to the arm64 HSP."""

import ctypes as ct
from pathlib import Path
from time import perf_counter
from weakref import finalize

from .experimental_aru import UnresolvedArithmetic
from .experimental_prom import PROM_SIZE, coefficient_row, control_row
from .hsp import WCS_BYTES


LIBRARY = Path(__file__).resolve().parents[1] / "analysis/local/native-v410/liblex480_hsp.dylib"
MAX_FRAMES = 512
ABSENT_ROW = 0xffff
ROWS = ct.c_uint16 * (2 * PROM_SIZE)
USAGE = ct.c_uint8 * (2 * PROM_SIZE)


class RenderError(ct.Structure):
    _fields_ = [(name, ct.c_uint32) for name in ("frame", "slot", "slave", "reason")]

class DecodeError(ct.Structure):
    _fields_ = [(name, ct.c_uint32) for name in ("slot", "slave", "phase", "address", "undefined_mask", "reason")]


def load_library(path):
    lib = ct.CDLL(str(path))
    for name, result, arguments in (
        ("create", ct.c_void_p, ()),
        ("destroy", None, (ct.c_void_p,)),
        ("set_proms", None, (ct.c_void_p, ct.c_char_p, ct.c_char_p, ROWS, ROWS, ct.c_bool)),
        ("prom_usage", None, (ct.c_void_p, ROWS, USAGE)),
        ("prepare", ct.c_bool, (ct.c_void_p, *(ct.c_char_p,) * 6, ct.POINTER(DecodeError))),
        ("render", ct.c_bool, (ct.c_void_p, ct.POINTER(ct.c_uint32), ct.POINTER(ct.c_int32),
                              ct.c_uint32, ct.POINTER(RenderError))),
    ):
        function = getattr(lib, "lex480_hsp_" + name)
        function.restype, function.argtypes = result, arguments
    return lib


def row_code(table, row):
    if row is None:
        return ABSENT_ROW
    return row.value | (table.connected & ~row.defined) << 8


class NativeProms:
    """Keep row provenance alongside the packed PROM images."""

    def __init__(self, tables):
        self.tables = tables.control, tables.coefficient
        self.candidates = (
            tuple(control_row(address, allow_short=True) for address in range(PROM_SIZE)),
            tuple(coefficient_row(address, allow_single_multiply=True) for address in range(PROM_SIZE)),
        )

    def images(self):
        rows = ROWS(*(row_code(table, table.rows.get(address))
                      for table in self.tables for address in range(PROM_SIZE)))
        candidates = ROWS(*(row_code(table, row) for table, options in zip(self.tables, self.candidates)
                            for row in options))
        return rows, candidates

    def provenance(self, read_usage):
        rows, used = ROWS(), USAGE()
        read_usage(rows, used)
        addresses = (set(), set())
        for part, table in enumerate(self.tables):
            for address in range(PROM_SIZE):
                index = part * PROM_SIZE + address
                if rows[index] != ABSENT_ROW and address not in table.rows:
                    table.rows[address] = self.candidates[part][address]
                if used[index]:
                    addresses[part].add(address)
        return addresses


class NativeHspStream:
    page_data = bytes

    def __init__(self, initial, tables, *, extend=False, library=LIBRARY):
        if len(initial) != 2 or any(len(page) != WCS_BYTES for page in initial):
            raise ValueError("One HSP board needs two 480-byte WCS pages")
        self.previous = initial
        self.context = None
        self.proms = NativeProms(tables)
        self.lib = load_library(library)
        self.state = self.lib.lex480_hsp_create()
        if not self.state:
            raise MemoryError("Cannot allocate the native HSP board")
        finalize(self, self.lib.lex480_hsp_destroy, self.state)
        self.lib.lex480_hsp_set_proms(self.state, *initial, *self.proms.images(), extend)
        self.input = (ct.c_uint32 * (2 * MAX_FRAMES))()
        self.output = (ct.c_int32 * (2 * MAX_FRAMES))()
        self.error = RenderError()
        self.decode_error = DecodeError()
        self.position = 0
        self.plan_seconds = 0.0
        self.native_seconds = 0.0

    @property
    def used(self):
        return self.proms.provenance(lambda rows, used: self.lib.lex480_hsp_prom_usage(self.state, rows, used))

    def raise_decode_error(self):
        error = self.decode_error
        reasons = {1: "WCS has no coefficient-load cycle",
                   4: "PROM state or SC/ does not repeat at the WCS frame boundary",
                   5: "multiply sequencing beyond the two-word model",
                   6: "unsupported BCON or SC/ pattern", 7: "unsupported coefficient F or CI0/ pattern",
                   8: "input cycle without a WET driver", 9: "WET bus contention"}
        if error.reason in (2, 3):
            part = self.proms.tables[error.reason - 2].part
            reason = f"{part} row {error.address:03x}, undefined output mask {error.undefined_mask:02x}"
        else:
            reason = reasons[error.reason]
        phase = "BCDA"[error.phase]
        raise UnresolvedArithmetic(f"Frame {self.position}, HSP{error.slave} WCS {error.slot:02d}/{phase}: {reason}")

    def frame(self, current, following, inputs):
        return self.frames(current, following, (inputs,))[0]

    def frames(self, current, following, inputs):
        # A stable window may start with a different previous page. Only its first frame
        # then sees that page's final fetch. A non-stable window can contain one frame.
        if len(inputs) > 1 and current != following:
            raise ValueError("A changing fetch window has exactly one frame")
        if len(inputs) > MAX_FRAMES:
            raise ValueError(f"Native HSP accepts up to {MAX_FRAMES} frames per batch")
        if len(inputs) > 1 and self.previous != current:
            return self.frames(current, following, inputs[:1]) + self.frames(current, following, inputs[1:])
        if not inputs:
            return []

        context = self.previous, current, following
        if self.context != context:
            started = perf_counter()
            if any(len(page) != WCS_BYTES for pair in context for page in pair):
                raise ValueError("Each HSP fetch window requires 480 WCS bytes")
            if not self.lib.lex480_hsp_prepare(self.state, *self.previous, *current, *following,
                                               ct.byref(self.decode_error)):
                self.raise_decode_error()
            self.plan_seconds += perf_counter() - started
            self.context = context
        self.previous = current
        for index, (left, right) in enumerate(inputs):
            self.input[2 * index] = left
            self.input[2 * index + 1] = right
        started = perf_counter()
        success = self.lib.lex480_hsp_render(self.state, self.input, self.output, len(inputs), ct.byref(self.error))
        self.native_seconds += perf_counter() - started
        if not success:
            error = self.error
            reason = {1: "last multiply word has no latched first word", 2: "two DAB drivers",
                      3: "undriven DAB", 4: "unknown WET read selector", 5: "unknown WET write selector",
                      6: "input outside 18 bits"}
            frame = self.position + error.frame
            raise UnresolvedArithmetic(f"Frame {frame}, HSP{error.slave} WCS {error.slot:02d}: {reason[error.reason]}")
        self.position += len(inputs)
        return list(zip(self.output[:2 * len(inputs):2], self.output[1:2 * len(inputs):2]))
