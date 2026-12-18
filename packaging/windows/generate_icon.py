#!/usr/bin/env python3
import struct
import sys
from pathlib import Path


def write_icon(output, image_paths):
    images = []
    for path in image_paths:
        data = Path(path).read_bytes()
        if data[:8] != b"\x89PNG\r\n\x1a\n":
            raise ValueError(f"Not a PNG: {path}")
        width, height = struct.unpack_from(">II", data, 16)
        if not 1 <= width <= 256 or not 1 <= height <= 256:
            raise ValueError(f"Unsupported icon size: {path}")
        images.append((width, height, data))

    offset = 6 + 16 * len(images)
    with Path(output).open("wb") as icon:
        icon.write(struct.pack("<HHH", 0, 1, len(images)))
        for width, height, data in images:
            icon.write(struct.pack("<BBBBHHII", width % 256, height % 256,
                                   0, 0, 1, 32, len(data), offset))
            offset += len(data)
        for _, _, data in images:
            icon.write(data)


if __name__ == "__main__":
    write_icon(sys.argv[1], sys.argv[2:])
