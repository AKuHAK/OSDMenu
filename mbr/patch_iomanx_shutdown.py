#!/usr/bin/env python3
"""
patch_iomanx_shutdown.py — replace iomanX.irx export #2 (shutdown) with
`jr $ra; li $v0, 1` so RebootByEE does not run deinit() on every driver on a
2 KB IOP reset stack.
"""

import struct
import sys


def vaddr_to_offset(elf: bytes, vaddr: int) -> int:
    e_shoff = struct.unpack_from("<I", elf, 32)[0]
    e_shentsize, e_shnum = struct.unpack_from("<HH", elf, 46)
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        sh_type, sh_flags, sh_addr, sh_offset, sh_size = struct.unpack_from("<IIIII", elf, off + 4)
        if sh_type == 1 and (sh_flags & 2) and sh_addr <= vaddr < sh_addr + sh_size:
            return sh_offset + (vaddr - sh_addr)
    raise RuntimeError(f"vaddr 0x{vaddr:08x} not found in any ALLOC PROGBITS section")


def main() -> None:
    if len(sys.argv) != 3:
        raise SystemExit("Usage: patch_iomanx_shutdown.py <in_iomanX.irx> <out.irx>")

    src, dst = sys.argv[1], sys.argv[2]
    data = bytearray(open(src, "rb").read())

    marker = b"\x00\x00\xc0\x41"  # 0x41c00000 little-endian export table magic
    pos = 0
    exp_off = -1
    while True:
        idx = data.find(marker, pos)
        if idx < 0:
            break
        if data[idx + 12 : idx + 20] == b"iomanx\0\0":
            exp_off = idx
            break
        pos = idx + 4

    if exp_off < 0:
        raise RuntimeError("Could not find iomanx export table")

    # Export table layout: +0 magic, +4 zero, +8 ver, +12 name[8], +20 func[0], +24 func[1], +28 func[2] (shutdown)
    shutdown_va = struct.unpack_from("<I", data, exp_off + 28)[0]
    shutdown_off = vaddr_to_offset(data, shutdown_va)
    w0, w1 = struct.unpack_from("<II", data, shutdown_off)
    print(f"Found iomanx export @ 0x{exp_off:x}, shutdown VA=0x{shutdown_va:x} (off=0x{shutdown_off:x})")
    print(f"Old insns: 0x{w0:08x} 0x{w1:08x}")

    # jr $ra; addiu $v0, $zero, 1
    new_w0, new_w1 = 0x03E00008, 0x24020001
    struct.pack_into("<II", data, shutdown_off, new_w0, new_w1)
    print(f"New insns: 0x{new_w0:08x} 0x{new_w1:08x}")

    open(dst, "wb").write(data)
    print(f"Wrote {dst} ({len(data)} bytes)")


if __name__ == "__main__":
    main()
