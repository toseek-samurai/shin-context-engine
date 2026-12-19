"""Native CI fixtures for a valid inventory with an incompatible Mach-O floor."""
import struct


def future_macos(image):
    modified = bytearray(image)
    assert struct.unpack_from('<I', image, 0)[0] == 0xfeedfacf
    offset = 32
    for _ in range(struct.unpack_from('<I', image, 16)[0]):
        command, size = struct.unpack_from('<II', image, offset)
        if command == 0x32:  # LC_BUILD_VERSION
            struct.pack_into('<I', modified, offset + 12, 99 << 16)
            return bytes(modified)
        offset += size
    raise AssertionError('native fixture has no build version')
