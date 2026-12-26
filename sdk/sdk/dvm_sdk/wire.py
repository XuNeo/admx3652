"""DVM's HDLC-like envelope, FCS16, and FIFO-ordered DATA records."""

import struct
from dataclasses import dataclass

from .control import Event

TYPE_DATA = 0x00
TYPE_COMMAND = 0x40
TYPE_RESPONSE = 0x80
TYPE_EVENT = 0xC0
TYPE_MASK = 0xC0
VOLTAGE = 0x01
GAP_BEFORE = 0x02
FLAG = 0x7E
ESCAPE = 0x7D
MAX_RECORDS = 64

_HEADER = struct.Struct('<BBH')
_RECORD = struct.Struct('<BI')
_VOLTAGE_RECORD = struct.Struct('<Bi')
_MAX_BODY = _HEADER.size + MAX_RECORDS * _RECORD.size
_MAX_ENCODED = 2 * (_MAX_BODY + 2)
_SHELL_CLOSED = bytes((TYPE_EVENT | Event.SHELL_CLOSED,))


def _fcs_table() -> tuple[int, ...]:
    table = []
    for byte in range(256):
        for _ in range(8):
            byte = (byte >> 1) ^ (0x8408 if byte & 1 else 0)
        table.append(byte)
    return tuple(table)


_FCS_TABLE = _fcs_table()


def crc16_ibm_sdlc(body: bytes) -> int:
    fcs = 0xffff
    for byte in body:
        fcs = (fcs >> 8) ^ _FCS_TABLE[(fcs ^ byte) & 0xff]
    return fcs ^ 0xffff


def encode_frame(body: bytes) -> bytes:
    if body != _SHELL_CLOSED and not 2 <= len(body) <= _MAX_BODY:
        raise ValueError('invalid DVM body length')
    wire = bytearray()
    for byte in body + crc16_ibm_sdlc(body).to_bytes(2, 'little'):
        if byte in (FLAG, ESCAPE):
            wire.extend((ESCAPE, byte ^ 0x20))
        else:
            wire.append(byte)
    wire.append(FLAG)
    return bytes(wire)


def _decode_frame(wire: bytearray) -> bytes:
    raw = bytearray()
    escaped = False
    for byte in wire:
        if escaped:
            byte ^= 0x20
            if byte not in (FLAG, ESCAPE):
                raise ValueError('invalid escape')
            escaped = False
        elif byte == ESCAPE:
            escaped = True
            continue
        raw.append(byte)
    if escaped or not 3 <= len(raw) <= _MAX_BODY + 2:
        raise ValueError('invalid decoded frame')
    body = bytes(raw[:-2])
    if len(body) == 1 and body != _SHELL_CLOSED:
        raise ValueError('invalid decoded frame')
    if crc16_ibm_sdlc(body) != int.from_bytes(raw[-2:], 'little'):
        raise ValueError('bad FCS')
    return body


class FrameDecoder:
    def __init__(self) -> None:
        self.errors = 0
        self._candidate = bytearray()
        self._discarding = False

    def feed(self, chunk: bytes) -> list[bytes]:
        bodies = []
        for byte in chunk:
            if byte == FLAG:
                if self._candidate:
                    try:
                        bodies.append(_decode_frame(self._candidate))
                    except ValueError:
                        self.errors += 1
                    self._candidate.clear()
                self._discarding = False
            elif not self._discarding:
                if len(self._candidate) == _MAX_ENCODED:
                    self.errors += 1
                    self._candidate.clear()
                    self._discarding = True
                else:
                    self._candidate.append(byte)
        return bodies


@dataclass(frozen=True, slots=True)
class DataFrame:
    config_generation: int
    first_sequence: int
    gap_before: bool
    records: tuple[tuple[int, int], ...]
    voltage: bool = False

    @property
    def sample_count(self) -> int:
        return len(self.records)


def parse_data(body: bytes) -> DataFrame:
    size = len(body) - _HEADER.size
    if not _RECORD.size <= size <= MAX_RECORDS * _RECORD.size or size % _RECORD.size:
        raise ValueError('invalid DATA length')
    flags, generation, sequence = _HEADER.unpack_from(body)
    if flags & ~(VOLTAGE | GAP_BEFORE):
        raise ValueError('invalid DATA flags')
    voltage = bool(flags & VOLTAGE)
    record = _VOLTAGE_RECORD if voltage else _RECORD
    records = tuple(record.iter_unpack(body[_HEADER.size:]))
    if any(channel > 11 or (not voltage and code > 0xffffff) for channel, code in records):
        raise ValueError('invalid DATA record')
    return DataFrame(generation, sequence, bool(flags & GAP_BEFORE), records, voltage)
