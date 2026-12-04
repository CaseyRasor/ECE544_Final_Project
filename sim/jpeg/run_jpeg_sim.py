"""Simulate core_jpeg (xsim) on test JPEGs and compare every pixel with jpeg_ref.py.

usage: python run_jpeg_sim.py [--dht 0|1] [--stall PCT] [--no-build] [jpeg ...]
       python run_jpeg_sim.py --raster [--nstrips 1|2] [--inrate CLOCKS] ...
       (default: every images/*.jpg; with --dht 0 only the *_std images,
        whose Huffman tables are the standard ones the fixed tables hold)
Without --raster: tb_jpeg_core, decoded RGB888 pixels (work dir xsim_work/).
With --raster: tb_jpeg_rx (jpeg_rx: decoder + jpeg_raster behind a byte
interface), the raster RGB565 byte stream, input paced at one byte per
--inrate clocks (work dir xsim_work_raster/).
"""
import argparse
import subprocess
import sys
from pathlib import Path

import numpy as np

import jpeg_ref

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
VIVADO_BIN = Path(r"C:\AMDDesignTools\2026.1\Vivado\bin")


def tool(work, name, *args):
    # one command string: cmd.exe would split an unquoted "NAME=value" at the "="
    cmd = " ".join(f'"{a}"' for a in [VIVADO_BIN / f"{name}.bat", *args])
    res = subprocess.run(f'cmd /s /c "{cmd}"', cwd=work, capture_output=True, text=True)
    if res.returncode != 0:
        print(res.stdout[-4000:], res.stderr[-2000:])
        sys.exit(f"{name} failed")
    return res.stdout


def check_pixels(work, jpegs):
    """tb_jpeg_core: RGB888 pixels against the model."""
    out = (work / "jpeg_out.txt").read_text().split("\n")
    pos, ok = 0, True
    for p in jpegs:
        _, k, w, h, cycles = out[pos].split()
        w, h = int(w), int(h)
        hw = np.array([int(x, 16) if "x" not in x else -1 for x in out[pos + 1:pos + 1 + w * h]],
                      dtype=np.int64)
        pos += 1 + w * h
        hw = np.stack([(hw >> 16) & 255, (hw >> 8) & 255, hw & 255], axis=-1).reshape(h, w, 3)
        ref = jpeg_ref.decode(p.read_bytes()).astype(np.int64)
        bad = np.argwhere((hw != ref).any(axis=-1))
        ms = int(cycles) / 100e3
        if len(bad):
            ok = False
            y, x = bad[0]
            print(f"MISMATCH {p.name}: {len(bad)} pixels, first ({x},{y}) hw {hw[y, x]} ref {ref[y, x]}")
        else:
            print(f"match    {p.name}: {w}x{h}, {p.stat().st_size} bytes, {cycles} cycles "
                  f"({ms:.2f} ms at 100 MHz)")
    return ok


def check_raster(work, jpegs):
    """tb_jpeg_rx: RGB565 bytes (high byte first, raster order) against the model."""
    out = (work / "raster_out.txt").read_text().split("\n")
    pos, ok = 0, True
    for p in jpegs:
        _, k, nbytes, cycles, stalls = out[pos].split()
        nlines = -(-int(nbytes) // 32)
        hw = bytes.fromhex("".join(out[pos + 1:pos + 1 + nlines]))
        pos += 1 + nlines
        ref = jpeg_ref.decode(p.read_bytes()).astype(np.uint16)
        r, g, b = ref[..., 0], ref[..., 1], ref[..., 2]
        expect = (((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)).astype(">u2").tobytes()
        ms = int(cycles) / 100e3
        if hw != expect:
            ok = False
            n = min(len(hw), len(expect))
            first = next((i for i in range(n) if hw[i] != expect[i]), n)
            print(f"MISMATCH {p.name}: {len(hw)} bytes (expected {len(expect)}), "
                  f"first difference at byte {first}")
        else:
            print(f"match    {p.name}: {p.stat().st_size} bytes, last byte out after {cycles} cycles "
                  f"({ms:.2f} ms at 100 MHz), decoder stalled {stalls} cycles")
    return ok


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dht", type=int, default=1)
    ap.add_argument("--stall", type=int, default=25)
    ap.add_argument("--plusarg", action="append", default=[], help="extra NAME=VALUE for the testbench")
    ap.add_argument("--no-build", action="store_true")
    ap.add_argument("--raster", action="store_true")
    ap.add_argument("--nstrips", type=int, default=2)
    ap.add_argument("--inrate", type=int, default=10, help="clocks per input byte (--raster)")
    ap.add_argument("jpegs", nargs="*", type=Path)
    args = ap.parse_args()
    jpegs = args.jpegs or sorted((HERE / "images").glob("*_std.jpg" if args.dht == 0 else "*.jpg"))
    top = "tb_jpeg_rx" if args.raster else "tb_jpeg_core"
    work = HERE / ("xsim_work_raster" if args.raster else "xsim_work")
    work.mkdir(exist_ok=True)
    snap = f"{top}_dht{args.dht}" + (f"_n{args.nstrips}" if args.raster else "")

    if not args.no_build:
        rtl = sorted((ROOT / "hdl" / "jpeg" / "core_jpeg").glob("*.v"))
        tool(work, "xvlog", *rtl)
        tool(work, "xvlog", "-sv", ROOT / "hdl" / "jpeg" / "jpeg_raster.sv", ROOT / "hdl" / "jpeg" / "jpeg_rx.sv",
             HERE / f"{top}.sv")
        generics = ["-generic_top", f"SUPPORT_WRITABLE_DHT={args.dht}"]
        if args.raster:
            generics += ["-generic_top", f"NSTRIPS={args.nstrips}"]
        tool(work, "xelab", *generics, top, "-s", snap)

    # 32-bit words, first byte in [7:0], final word padded with 00 bytes
    lines = [str(len(jpegs))]
    for p in jpegs:
        data = p.read_bytes()
        padded = data + bytes(-len(data) % 4)
        words = [int.from_bytes(padded[i:i + 4], "little") for i in range(0, len(padded), 4)]
        lines.append(f"{len(data)} {len(words)}")
        lines += [f"{w:08x}" for w in words]
    (work / "jpeg_in.txt").write_text("\n".join(lines) + "\n")

    log = tool(work, "xsim", snap, "-runall", "-testplusarg", f"stall={args.stall}",
               "-testplusarg", f"inrate={args.inrate}",
               *[x for a in args.plusarg for x in ("-testplusarg", a)])
    print("\n".join(l for l in log.splitlines()
                    if l.startswith(("image", "ERROR", "HANG", "PASS", "FAIL"))))
    ok = "PASS" in log and "FAIL" not in log
    ok &= (check_raster if args.raster else check_pixels)(work, jpegs)
    print("ALL PIXELS MATCH" if ok else "FAILED")
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
