"""Independent lexical fixture decoder and legacy fixture transcode, never product code."""
import json
import struct
import sys
from pathlib import Path

def term_postings(path):
    """Independent fixture decoder for the current block dictionary."""
    data = path.read_bytes()
    assert data[:8] == b"SHINLEX2"
    count = struct.unpack_from("<I", data, 8)[0]
    blocks = (count + 15) // 16
    offsets = struct.unpack_from(f"<{blocks + 1}Q", data, 32)
    assert offsets[0] == 32 + 8 * (blocks + 1) and offsets[-1] == len(data)
    position = offsets[0]

    def integer():
        nonlocal position
        value, shift = 0, 0
        while True:
            byte = data[position]
            position += 1
            value |= (byte & 127) << shift
            if byte < 128:
                return value
            shift += 7

    key = b""
    for index in range(count):
        shared, length = data[position:position + 2]
        if index % 16 == 0:
            assert position == offsets[index // 16] and shared == 0
        assert shared <= len(key) and 0 < length <= 128 - shared
        position += 2
        old = key
        key = key[:shared] + data[position:position + length]
        assert old < key
        row = {"term": key.decode()}
        position += length
        size = integer()
        end = position + size
        mask = data[position]
        assert mask < 32
        position += 1
        for bit, kind in enumerate(("sections", "facts", "decisions", "contracts", "runbooks")):
            values, previous = [], -1
            if mask & (1 << bit):
                for _ in range(integer()):
                    previous += integer()
                    values.append(previous)
                assert values
            row[kind] = values
        assert position == end
        yield row
    assert position == len(data)


def fnv(data):
    value = 1469598103934665603  # Existing Shin wire offset; preserve compatibility.
    for byte in data:
        value = ((value ^ byte) * 1099511628211) & ((1 << 64) - 1)
    return f"fnv1a64:{value:016x}"
