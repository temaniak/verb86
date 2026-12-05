"""Replay original Z80 WCS writes at the HSP fetch boundary."""

from collections import Counter, defaultdict
import csv
from dataclasses import dataclass

from .experimental_aru import AruUnit, compile_aru, signed_code
from .experimental_prom import candidate_seed, extend_program_rows
from .hsp import HspBoard, WORDS_PER_SAMPLE, decode_wcs

LANES = (0x4300, 0x6300, 0x4280, 0x6280, 0x4180, 0x6180)
PAGE_STRIDE = 0x400


def wcs_location(address):
    for page in range(2):
        for lane, base in enumerate(LANES):
            slot = address - base - page * PAGE_STRIDE
            if 0 <= slot < WORDS_PER_SAMPLE:
                return page, lane * WORDS_PER_SAMPLE + slot
    raise ValueError(f"Address {address:04x} is outside the 80 fetched words of WCS")


def write_frame(tick, index):
    slot = index % WORDS_PER_SAMPLE
    return (max(0, tick - slot) + WORDS_PER_SAMPLE - 1) // WORDS_PER_SAMPLE


@dataclass
class WcsTimeline:
    initial: tuple
    transitions: dict
    events: dict

    @property
    def programs(self):
        return tuple(dict.fromkeys(program for pair in (self.initial, *self.transitions.values())
                                   for program in pair))


def read_timeline(path, initial, end, frame_count, *, active=(0, 0), write_delay=0):
    """Use A's Z80 write stamp and the first B/C/D fetch of each WCS slot.

    Native writes to a given slot between fetches collapse to the last byte.
    This replay keeps the selected pages fixed for the duration of a capture.
    """
    raw = [bytearray(page) for page in initial]
    seen = [0, 0]
    counts = [Counter(), Counter()]
    pending = defaultdict(dict)
    peak_deliveries = [Counter(), Counter()]
    fetched_addresses = [set(), set()]
    timer_count = host_ram_writes = 0
    with path.open(newline="") as source:
        for row in csv.DictReader(source):
            slave, tick = int(row["slave"]), int(row["zclk"])
            kind, address, data = row["kind"], int(row["address"], 16), bytes.fromhex(row["bytes"])
            if kind == "duart_irq":
                timer_count += 1
                continue
            if kind == "host_ram":
                host_ram_writes += 1
                continue
            if not 0 <= slave < 2 or tick < seen[slave]:
                raise ValueError(f"Unordered or invalid slave event in {path.name}: {row}")
            seen[slave] = tick
            counts[slave][kind] += 1
            if kind == "peak_dma":
                peak_deliveries[slave][data.hex()] += 1
            if kind == "strobe" and address != 0x4003:
                raise ValueError(f"WCS replay requires a fixed page and I/O latch, saw {address:04x}")
            if kind != "wcs":
                continue
            if len(data) != 1:
                raise ValueError(f"Expected a single physical WCS write in {path.name}: {row}")
            page, index = wcs_location(address)
            if page != active[slave]:
                continue
            raw[slave][index] = data[0]
            fetched_addresses[slave].add(f"{address:04x}")
            frame = write_frame(tick + write_delay, index)
            if frame < frame_count:
                pending[frame][slave, index] = data[0]

    if tuple(map(bytes, raw)) != tuple(end):
        raise ValueError(f"Native end-of-trace WCS differs from replay of {path.name}")
    raw = [bytearray(page) for page in initial]
    transitions = {}
    for frame, writes in sorted(pending.items()):
        if any(raw[slave][index] != value for (slave, index), value in writes.items()):
            for (slave, index), value in writes.items():
                raw[slave][index] = value
            transitions[frame] = tuple(map(decode_wcs, raw))
    events = {"slave_events": counts, "peak_values": peak_deliveries, "timer_irqs": timer_count,
              "host_ram_writes": host_ram_writes,
              "wcs_addresses": [sorted(addresses) for addresses in fetched_addresses],
              "transition_count": len(transitions), "transition_frames": list(transitions)}
    return WcsTimeline(tuple(map(decode_wcs, initial)), transitions, events)


class HspStream:
    """Keep DSP state across successive WCS fetch windows."""

    page_data = staticmethod(decode_wcs)

    def __init__(self, initial, tables, *, extend=False):
        self.previous = initial
        self.tables = tables
        self.seeds = tuple(map(candidate_seed, initial))
        self.context = None
        self.board = None
        self.extend = extend
        self.used = (set(), set())

    def frame(self, current, following, inputs):
        if self.context != (self.previous, current, following):
            if self.extend:
                extend_program_rows(self.tables, (*current, *following))
            compiled = tuple(compile_aru(page, self.tables, previous=prev, following=next_page, **seed)
                             for prev, page, next_page, seed in zip(self.previous, current, following, self.seeds))
            for page in compiled:
                for addresses, reached in zip(self.used, page.prom_rows):
                    addresses.update(reached)
            if self.board is None:
                self.board = HspBoard(current, aru_units=tuple(map(AruUnit, compiled)))
            else:
                for aru, page in zip(self.board.aru_units, compiled):
                    aru.instructions = page.instructions
            self.board.set_programs(current, following=following)
            self.context = (self.previous, current, following)
        self.previous = current
        return tuple(map(signed_code, self.board.frame(inputs)))

    def frames(self, current, following, inputs):
        return [self.frame(current, following, pair) for pair in inputs]


def render_timeline(timeline, tables, impulse, frames):
    current = timeline.initial
    stream = HspStream(current, tables)
    result = []
    for frame in range(frames):
        current = timeline.transitions.get(frame, current)
        following = timeline.transitions.get(frame + 1, current)
        result.append(stream.frame(current, following, impulse if frame == 0 else (0, 0)))
    return tuple(result), stream.used
