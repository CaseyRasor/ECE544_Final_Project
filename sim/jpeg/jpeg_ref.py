"""Bit-exact Python model of the core_jpeg baseline decoder (hdl/jpeg/core_jpeg).

Follows the RTL, not libjpeg:
  - dequantized coefficients wrap to signed 16 bits (jpeg_dqt.v),
  - integer IDCT with x4096 cosines, row pass >> 11, column pass >> 15,
    and (t * 181) / 256 truncated toward zero (jpeg_idct_x/y.v),
  - 4:2:0 chroma upsampling by pixel replication (jpeg_output_cx_ram.v),
  - YCbCr -> RGB with x4096 constants and arithmetic >> 12 (jpeg_output.v),
  - clamping as the RTL does it: negative -> 0, above 255 -> 255.

Supports what the core supports: baseline, 8-bit, monochrome, 4:4:4, 4:2:0,
no restart markers.

usage: python jpeg_ref.py image.jpg [out.ppm]   (prints a comparison with Pillow)
"""
import sys
from pathlib import Path

import numpy as np

ZIGZAG = [
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63]

C1, C2, C3, C4, C5, C6, C7 = 4017, 3784, 3406, 2896, 2276, 1567, 799


class JpegError(Exception):
    pass


def _tdiv256(x):
    """C / Verilog signed division by 256 (truncates toward zero)."""
    return np.where(x < 0, -((-x) // 256), x // 256)


def _idct_1d(d, shift):
    """One IDCT pass over the last axis of d (int64, ..., 8)."""
    s0 = (d[..., 0] + d[..., 4]) * C4
    s1 = (d[..., 0] - d[..., 4]) * C4
    s3 = d[..., 2] * C2 + d[..., 6] * C6
    s2 = d[..., 2] * C6 - d[..., 6] * C2
    s7 = d[..., 1] * C1 + d[..., 7] * C7
    s4 = d[..., 1] * C7 - d[..., 7] * C1
    s6 = d[..., 5] * C5 + d[..., 3] * C3
    s5 = d[..., 5] * C3 - d[..., 3] * C5
    t0, t3 = s0 + s3, s0 - s3
    t1, t2 = s1 + s2, s1 - s2
    t4, t5 = s4 + s5, s4 - s5
    t7, t6 = s7 + s6, s7 - s6
    s6 = _tdiv256((t5 + t6) * 181)
    s5 = _tdiv256((t6 - t5) * 181)
    out = [t0 + t7, t1 + s6, t2 + s5, t3 + t4, t3 - t4, t2 - s5, t1 - s6, t0 - t7]
    return np.stack(out, axis=-1) >> shift


def idct(blocks):
    """blocks: int64 (N, 8, 8) dequantized, row-major -> (N, 8, 8) samples (level-shifted)."""
    rows = _idct_1d(blocks, 11)
    cols = _idct_1d(np.swapaxes(rows, -1, -2), 15)
    return np.swapaxes(cols, -1, -2)


class _Bits:
    def __init__(self, data):
        self.data, self.pos, self.acc, self.n = data, 0, 0, 0

    def bit(self):
        if self.n == 0:
            if self.pos >= len(self.data):
                raise JpegError("entropy data ended early")
            b = self.data[self.pos]
            self.pos += 1
            if b == 0xFF:
                nxt = self.data[self.pos] if self.pos < len(self.data) else 0xD9
                if nxt == 0x00:
                    self.pos += 1
                else:
                    raise JpegError(f"marker FF{nxt:02X} inside entropy data")
            self.acc, self.n = b, 8
        self.n -= 1
        return (self.acc >> self.n) & 1

    def bits(self, count):
        v = 0
        for _ in range(count):
            v = (v << 1) | self.bit()
        return v


def _huff_table(counts, symbols):
    """Canonical Huffman: dict (length, code) -> symbol."""
    table, code, k = {}, 0, 0
    for length in range(1, 17):
        for _ in range(counts[length - 1]):
            table[(length, code)] = symbols[k]
            code += 1
            k += 1
        code <<= 1
    return table


def _decode_symbol(bits, table):
    code = 0
    for length in range(1, 17):
        code = (code << 1) | bits.bit()
        sym = table.get((length, code))
        if sym is not None:
            return sym
    raise JpegError("bad Huffman code")


def _extend(v, size):
    return v - (1 << size) + 1 if size and v < (1 << (size - 1)) else v


def decode(data):
    """Decode a baseline JPEG (bytes) -> uint8 array (height, width, 3)."""
    qt, ht = {}, {}
    comps, width, height, i = None, 0, 0, 2
    if data[:2] != b"\xff\xd8":
        raise JpegError("no SOI")
    while True:
        while data[i] != 0xFF:
            i += 1
        while data[i] == 0xFF:
            i += 1
        marker = data[i]
        i += 1
        if marker == 0xD9:
            raise JpegError("EOI before SOS")
        seglen = (data[i] << 8) | data[i + 1]
        seg = data[i + 2:i + seglen]
        i += seglen
        if marker == 0xDB:                       # DQT (8-bit tables only)
            j = 0
            while j < len(seg):
                if seg[j] >> 4:
                    raise JpegError("16-bit DQT")
                qt[seg[j] & 3] = list(seg[j + 1:j + 65])
                j += 65
        elif marker == 0xC4:                     # DHT
            j = 0
            while j < len(seg):
                tc_th = seg[j]
                counts = list(seg[j + 1:j + 17])
                n = sum(counts)
                ht[tc_th >> 4, tc_th & 15] = _huff_table(counts, list(seg[j + 17:j + 17 + n]))
                j += 17 + n
        elif marker == 0xC0:                     # SOF0
            if seg[0] != 8:
                raise JpegError("not 8-bit")
            height, width = (seg[1] << 8) | seg[2], (seg[3] << 8) | seg[4]
            comps = [(seg[6 + 3 * k], seg[7 + 3 * k] >> 4, seg[7 + 3 * k] & 15, seg[8 + 3 * k])
                     for k in range(seg[5])]
        elif marker in (0xC1, 0xC2, 0xC3) or 0xC5 <= marker <= 0xCF and marker != 0xC8:
            raise JpegError(f"unsupported SOF{marker - 0xC0}")
        elif marker == 0xDD:
            if (seg[0] << 8) | seg[1]:
                raise JpegError("restart markers not supported")
        elif marker == 0xDA:                     # SOS: entropy data follows
            sel = {seg[1 + 2 * k]: (seg[2 + 2 * k] >> 4, seg[2 + 2 * k] & 15) for k in range(seg[0])}
            break
    if comps is None:
        raise JpegError("no SOF0")
    if len(comps) == 1:
        mode, layout = "mono", [0]
    elif [(h, v) for _, h, v, _ in comps] == [(1, 1)] * 3:
        mode, layout = "444", [0, 1, 2]
    elif [(h, v) for _, h, v, _ in comps] == [(2, 2), (1, 1), (1, 1)]:
        mode, layout = "420", [0, 0, 0, 0, 1, 2]
    else:
        raise JpegError("unsupported sampling")
    mcu = 16 if mode == "420" else 8
    mcus_x, mcus_y = -(-width // mcu), -(-height // mcu)

    bits = _Bits(data[i:])
    pred = [0] * len(comps)
    nblk = mcus_x * mcus_y * len(layout)
    coef = np.zeros((nblk, 64), dtype=np.int64)
    comp_of = np.zeros(nblk, dtype=np.int64)
    b = 0
    for _ in range(mcus_x * mcus_y):
        for c in layout:
            cid, _, _, tq = comps[c]
            td, ta = sel[cid]
            dc_t, ac_t = ht[0, td], ht[1, ta]
            q = qt[tq]
            s = _decode_symbol(bits, dc_t)
            pred[c] += _extend(bits.bits(s), s)
            raw = [0] * 64
            raw[0] = pred[c]
            k = 1
            while k < 64:
                rs = _decode_symbol(bits, ac_t)
                r, s = rs >> 4, rs & 15
                if s == 0:
                    if r == 15:
                        k += 16
                        continue
                    break
                k += r
                raw[k] = _extend(bits.bits(s), s)
                k += 1
            for zz in range(64):
                if raw[zz]:
                    v = (raw[zz] * q[zz]) & 0xFFFF       # 16-bit dequant register
                    coef[b, ZIGZAG[zz]] = v - 0x10000 if v & 0x8000 else v
            comp_of[b] = c
            b += 1

    samples = idct(coef.reshape(-1, 8, 8))
    planes = []
    for c in range(len(comps)):
        blk = samples[comp_of == c]
        if mode == "420" and c == 0:
            # MCU order Y0 Y1 / Y2 Y3
            blk = blk.reshape(mcus_y, mcus_x, 2, 2, 8, 8).transpose(0, 2, 4, 1, 3, 5)
            plane = blk.reshape(mcus_y * 16, mcus_x * 16)
        else:
            plane = blk.reshape(mcus_y, mcus_x, 8, 8).transpose(0, 2, 1, 3).reshape(mcus_y * 8, mcus_x * 8)
            if mode == "420":
                plane = plane.repeat(2, axis=0).repeat(2, axis=1)
        planes.append(plane[:height, :width])

    y = planes[0]
    if mode == "mono":
        rgb = [128 + y] * 3
    else:
        cb, cr = planes[1], planes[2]
        rgb = [128 + y + ((cr * 5743) >> 12),
               128 + y - ((cb * 1410) >> 12) - ((cr * 2925) >> 12),
               128 + y + ((cb * 7258) >> 12)]
    return np.stack([np.clip(p, 0, 255) for p in rgb], axis=-1).astype(np.uint8)


def write_ppm(path, rgb):
    h, w, _ = rgb.shape
    Path(path).write_bytes(f"P6\n{w} {h}\n255\n".encode() + rgb.tobytes())


def main():
    from PIL import Image
    src = Path(sys.argv[1])
    rgb = decode(src.read_bytes())
    if len(sys.argv) > 2:
        write_ppm(sys.argv[2], rgb)
    pil = np.asarray(Image.open(src).convert("RGB"), dtype=np.int64)
    diff = np.abs(rgb.astype(np.int64) - pil)
    mse = float((diff ** 2).mean())
    psnr = 10 * np.log10(255 ** 2 / mse) if mse else float("inf")
    print(f"{src.name}: {rgb.shape[1]}x{rgb.shape[0]}  vs Pillow: max diff {diff.max()}, "
          f"mean {diff.mean():.2f}, PSNR {psnr:.1f} dB")


if __name__ == "__main__":
    main()
