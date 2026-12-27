"""Pack native SPIR-V for gpu_shader_bytes3d.hpp, one hex stream per manifest entry."""

from pathlib import Path
import sys
import zlib


def pack(source):
    data = source.read_bytes()
    if len(data) < 20 or len(data) % 4 or data[:4] != b'\x03\x02\x23\x07':
        raise ValueError(f"Invalid SPIR-V header in {source}")

    # Group instruction headers, first operands, second operands and tails.
    # Put like byte positions together so repeated opcodes and small IDs
    # compress well without interpreting or removing any instructions.
    columns = [bytearray() for _ in range(4)]
    start = 20
    while start < len(data):
        words = int.from_bytes(data[start + 2:start + 4], "little")
        end = start + 4 * words
        if not words or end > len(data):
            raise ValueError(f"Invalid SPIR-V instruction at byte {start} in {source}")
        for i in range(min(words, 4)):
            offset = start + 4 * i
            columns[i].extend(data[offset:end if i == 3 else offset + 4])
        start = end
    body = b"".join(columns)
    return zlib.compress(data[:20] + b"".join(body[i::4] for i in range(4)), 9)


if __name__ == "__main__":
    for path in Path(sys.argv[1]).read_text(encoding="utf-8").splitlines():
        if path:
            print(pack(Path(path)).hex())
