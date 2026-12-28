#!/usr/bin/env python3
"""Names of shader library entries by number (the `nN` the GPU profile prints).

    switch/shader_names.py build-switch/shaders/dao_shaders.lib 409 357 ...

The library (switch/shaders/dao_pack.cpp, read by switch/boot/render_deko.cpp) numbers its
shaders from 1 in file order and keeps each one's name.
"""
import struct
import sys


def main():
    data = open(sys.argv[1], "rb").read()
    wanted = {int(n) for n in sys.argv[2:]}
    pos = 8
    count = struct.unpack_from("<I", data, pos)[0]
    pos += 4
    for number in range(1, count + 1):
        key = struct.unpack_from("<Q", data, pos)[0]
        pos += 16  # key, container hash
        vertex = data[pos] == 0
        pos += 8  # stage, discards, padding, outputs
        elements = struct.unpack_from("<I", data, pos)[0]
        pos += 4 + elements * 4
        samplers = struct.unpack_from("<I", data, pos)[0]
        pos += 4 + samplers * 4
        blocks = []
        for _ in range(4):  # microcode, SPIR-V, GLSL, name
            size = struct.unpack_from("<I", data, pos)[0]
            pos += 4
            blocks.append(data[pos:pos + size])
            pos += size
        if not wanted or number in wanted:
            print(f"n{number} {'VS' if vertex else 'PS'} {key:016x} {blocks[3].decode(errors='replace')}")


if __name__ == "__main__":
    main()
