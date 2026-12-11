#!/usr/bin/env python3
"""
Build the QSPI flash application image for sw/apps/flash_bootloader.c.

Reads the application's ELF (e.g. final_application/build/final_application.elf), takes its
PT_LOAD program segments (the vectors at 0x0 and the DDR2 image at
0x8800_0000) and writes one little-endian binary:

  0x00  magic    "BOOT"
  0x04  version  1
  0x08  entry    ELF entry point
  0x0C  nseg     number of segments
  0x10  size     total image size, header included
  0x14  hdr_crc  CRC-32 of bytes 0x00-0x13 + the segment table
  0x18  nseg x { addr, file_size, mem_size, offset, crc }  (20 bytes each)
  ...   segment data, each 4-byte aligned

The bootloader copies file_size bytes to addr, zeroes up to mem_size and
checks crc (zlib CRC-32 of the file_size bytes).  The output is written to
flash at 0x0080_0000 by scripts/make_flash_mcs.tcl.

Usage:
  python scripts/make_flash_app_image.py final_application/build/final_application.elf flash/app_image.bin
"""

import struct
import sys
import zlib
from pathlib import Path

MAGIC = 0x544F4F42          # "BOOT" little endian
VERSION = 1
HDR_BYTES = 24
SEG_BYTES = 20
MAX_SEGS = 8                # must match flash_bootloader.c
VEC_END = 0x50              # vectors region the bootloader accepts
DDR_BASE, DDR_SIZE = 0x88000000, 0x08000000
MAX_IMAGE = 0x00800000      # flash 0x80_0000 .. 0xFF_FFFF
PT_LOAD = 1


def read_load_segments(elf: bytes):
    """Return (entry point, [(load address, file bytes, memory size)]).

    Parses just enough of a 32-bit little-endian ELF: the file header and the
    program header table.  Loadable (PT_LOAD) segments with memory are kept;
    memory size beyond the file bytes is .bss, which the bootloader zeroes.
    """
    if elf[:4] != b"\x7fELF":
        sys.exit("error: not an ELF file")
    if elf[4] != 1:
        sys.exit("error: expected a 32-bit ELF")
    if elf[5] != 1:
        sys.exit("error: expected a little-endian ELF (MicroBlaze on 7-series AXI)")
    # ELF header fields from offset 16 (after the e_ident bytes).
    (e_type, e_machine, _ver, e_entry, e_phoff, _shoff, _flags, _ehsize,
     e_phentsize, e_phnum) = struct.unpack_from("<HHIIIIIHHH", elf, 16)
    if e_machine != 189:    # EM_MICROBLAZE
        print(f"warning: ELF machine {e_machine} is not MicroBlaze (189)")

    segs = []
    for i in range(e_phnum):
        p_type, p_offset, _vaddr, p_paddr, p_filesz, p_memsz, _flags, _align = \
            struct.unpack_from("<IIIIIIII", elf, e_phoff + i * e_phentsize)
        if p_type != PT_LOAD or p_memsz == 0:
            continue
        data = elf[p_offset:p_offset + p_filesz]
        segs.append((p_paddr, data, p_memsz))
    return e_entry, segs


def check_segment(addr, size):
    """Exit unless the segment lies in the vector area or in DDR2, the only
    places flash_bootloader.c will write."""
    in_vec = addr + size <= VEC_END
    in_ddr = DDR_BASE <= addr and addr + size <= DDR_BASE + DDR_SIZE
    if not (in_vec or in_ddr):
        sys.exit(f"error: segment 0x{addr:08x}+0x{size:x} is outside the vectors "
                 f"(0x0-0x{VEC_END - 1:x}) and DDR2; the bootloader would reject it. "
                 "Is this the DDR2 application ELF?")


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    elf_path, out_path = Path(sys.argv[1]), Path(sys.argv[2])
    entry, segs = read_load_segments(elf_path.read_bytes())
    if not segs:
        sys.exit("error: no loadable segments")
    if len(segs) > MAX_SEGS:
        sys.exit(f"error: {len(segs)} segments, the bootloader takes at most {MAX_SEGS}")

    # Lay out header, segment table, then each segment's data (4-byte
    # aligned) and record where each one went.
    offset = HDR_BYTES + SEG_BYTES * len(segs)
    table, blobs = b"", b""
    for addr, data, memsz in segs:
        check_segment(addr, memsz)
        pad = (-offset) % 4
        blobs += b"\0" * pad
        offset += pad
        table += struct.pack("<IIIII", addr, len(data), memsz, offset, zlib.crc32(data))
        blobs += data
        offset += len(data)

    size = offset
    if size > MAX_IMAGE:
        sys.exit(f"error: image is {size} bytes, more than the {MAX_IMAGE} bytes reserved in flash")
    # The header CRC covers the first 20 header bytes and the segment table.
    head = struct.pack("<IIIII", MAGIC, VERSION, entry, len(segs), size)
    hdr_crc = zlib.crc32(head + table)
    image = head + struct.pack("<I", hdr_crc) + table + blobs
    assert len(image) == size

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(image)

    print(f"{elf_path} -> {out_path}: {size} bytes, entry 0x{entry:08x}")
    for addr, data, memsz in segs:
        print(f"  0x{addr:08x}  {len(data):7d} bytes  (+{memsz - len(data)} zeroed)")


if __name__ == "__main__":
    main()
