"""
jpeg_enc_model.py - bit-exact model of hdl/camera/jpeg_enc.sv, plus the
generator of its ROM tables (hdl/camera/jpeg_enc_tables.sv).

The hardware encodes a 320x320 RGB565 camera frame as a baseline JPEG scan,
YCbCr 4:2:2 (MCU = 16x8: Y0 Y1 Cb Cr), standard (Annex K) Huffman tables and
software-supplied quantisation tables.  Software writes the headers; the
hardware produces the entropy-coded data (byte-stuffed, padded with 1 bits).
Every integer step below is what the RTL does, so the RTL's output must match
encode_scan() byte for byte.

Usage:
  python jpeg_enc_model.py tables            write hdl/camera/jpeg_enc_tables.sv
  python jpeg_enc_model.py test <png> [q]    encode, decode with Pillow, print PSNR
  python jpeg_enc_model.py vectors <png> [q] write the testbench inputs/expected output
"""
import math
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, '..', '..'))

W = H = 320

# ---------------------------------------------------------------- tables
# Annex K quantisation tables (natural order)
STD_LUMA_Q = [
    16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55,
    14, 13, 16, 24, 40, 57, 69, 56, 14, 17, 22, 29, 51, 87, 80, 62,
    18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92,
    49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99]
STD_CHROMA_Q = [
    17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99,
    24, 26, 56, 99, 99, 99, 99, 99, 47, 66, 99, 99, 99, 99, 99, 99] + [99] * 32

ZIGZAG = [  # zigzag index k -> natural index (row * 8 + col)
    0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63]

# Annex K Huffman tables: (BITS, HUFFVAL)
DC_LUMA = ([0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0], list(range(12)))
DC_CHROMA = ([0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0], list(range(12)))
AC_LUMA = ([0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d], [
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61, 0x07,
    0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52, 0xd1, 0xf0,
    0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25, 0x26, 0x27, 0x28,
    0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48, 0x49,
    0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69,
    0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
    0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
    0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5,
    0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2,
    0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa])
AC_CHROMA = ([0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77], [
    0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61, 0x71,
    0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33, 0x52, 0xf0,
    0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18, 0x19, 0x1a, 0x26,
    0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45, 0x46, 0x47, 0x48,
    0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68,
    0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
    0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5,
    0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3,
    0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda,
    0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8,
    0xf9, 0xfa])


def huff_codes(table):
    """symbol -> (code, length), Annex C."""
    bits, vals = table
    codes, code, k = {}, 0, 0
    for length in range(1, 17):
        for _ in range(bits[length - 1]):
            codes[vals[k]] = (code, length)
            code += 1
            k += 1
        code <<= 1
    return codes


DCL, DCC, ACL, ACC = (huff_codes(t) for t in (DC_LUMA, DC_CHROMA, AC_LUMA, AC_CHROMA))

# DCT basis, 2^13 scale: C[u][x] = round(8192 * 0.5 * c(u) * cos((2x+1) u pi / 16))
DCT_C = [[round(8192 * 0.5 * (1 / math.sqrt(2) if u == 0 else 1.0) *
                math.cos((2 * x + 1) * u * math.pi / 16)) for x in range(8)] for u in range(8)]


def quality_tables(q):
    """libjpeg's quality scaling; returns (luma, chroma) in natural order."""
    q = max(1, min(100, q))
    scale = 5000 // q if q < 50 else 200 - 2 * q
    f = lambda t: [max(1, min(255, (v * scale + 50) // 100)) for v in t]
    return f(STD_LUMA_Q), f(STD_CHROMA_Q)


def reciprocal(qv):
    """What software writes to JPG_QTAB: round(65536 / Q), at most 65535."""
    return min(65535, (65536 + qv // 2) // qv)


# ---------------------------------------------------------------- arithmetic
def asr(v, n):  # arithmetic shift right with rounding (add half first), as the RTL
    return (v + (1 << (n - 1))) >> n


def rgb565_to_888(p):
    r5, g6, b5 = (p >> 11) & 31, (p >> 5) & 63, p & 31
    return (r5 << 3) | (r5 >> 2), (g6 << 2) | (g6 >> 4), (b5 << 3) | (b5 >> 2)


def ycc_pair(p0, p1):
    """Two RGB565 pixels -> (Y0, Y1, Cb, Cr), 8 bits each (the RTL's integer maths)."""
    r0, g0, b0 = rgb565_to_888(p0)
    r1, g1, b1 = rgb565_to_888(p1)
    y0 = (77 * r0 + 150 * g0 + 29 * b0 + 128) >> 8
    y1 = (77 * r1 + 150 * g1 + 29 * b1 + 128) >> 8
    rs, gs, bs = r0 + r1, g0 + g1, b0 + b1
    cb = ((-43 * rs - 85 * gs + 128 * bs + 256) >> 9) + 128
    cr = ((128 * rs - 107 * gs - 21 * bs + 256) >> 9) + 128
    clamp = lambda v: 0 if v < 0 else 255 if v > 255 else v
    return y0, y1, clamp(cb), clamp(cr)


def dct2(block):
    """8x8 samples (0..255, row-major) -> 64 coefficients (natural order), RTL integer maths."""
    f = [v - 128 for v in block]
    r = [0] * 64                       # pass 1, rows: R[y][u], 2 fraction bits
    for y in range(8):
        for u in range(8):
            s = sum(DCT_C[u][x] * f[y * 8 + x] for x in range(8))
            r[y * 8 + u] = asr(s, 11)
    out = [0] * 64                     # pass 2, columns: F[v][u]
    for u in range(8):
        for v in range(8):
            s = sum(DCT_C[v][y] * r[y * 8 + u] for y in range(8))
            out[v * 8 + u] = asr(s, 15)
    return out


def quantise(coef, rcp, ac):
    a = abs(coef)
    q = (a * rcp + 32768) >> 16
    if ac and q > 1023:
        q = 1023
    return -q if coef < 0 else q


def category(v):
    a = abs(v)
    return a.bit_length()


def vbits(v, n):
    return (v if v >= 0 else v - 1) & ((1 << n) - 1)


class BitWriter:
    def __init__(self):
        self.out = bytearray()
        self.acc = 0
        self.n = 0

    def put(self, code, length):
        if length == 0:
            return
        self.acc = (self.acc << length) | (code & ((1 << length) - 1))
        self.n += length
        while self.n >= 8:
            self.n -= 8
            b = (self.acc >> self.n) & 0xFF
            self.out.append(b)
            if b == 0xFF:
                self.out.append(0x00)
        self.acc &= (1 << self.n) - 1

    def flush(self):
        if self.n:
            self.put((1 << (8 - self.n)) - 1, 8 - self.n)


def encode_scan(pixels, q_luma, q_chroma):
    """pixels: 320*320 RGB565 values, row-major. q_*: natural-order Q tables.
    Returns the entropy-coded bytes (no markers)."""
    rl = [reciprocal(q_luma[ZIGZAG[k]]) for k in range(64)]
    rc = [reciprocal(q_chroma[ZIGZAG[k]]) for k in range(64)]
    # strip buffer contents: per row, per pixel pair (Y0, Y1, Cb, Cr)
    ycc = [[ycc_pair(pixels[y * W + 2 * i], pixels[y * W + 2 * i + 1]) for i in range(W // 2)]
           for y in range(H)]
    bw = BitWriter()
    pred = [0, 0, 0]
    for strip in range(H // 8):
        for mcu in range(W // 16):
            for blk in range(4):
                samples = []
                for y in range(8):
                    row = ycc[strip * 8 + y]
                    for x in range(8):
                        if blk < 2:
                            c = blk * 8 + x
                            samples.append(row[mcu * 8 + c // 2][c % 2])
                        else:
                            samples.append(row[mcu * 8 + x][blk])
                coef = dct2(samples)
                comp = 0 if blk < 2 else blk - 1
                rcp = rl if comp == 0 else rc
                zz = [quantise(coef[ZIGZAG[k]], rcp[k], k > 0) for k in range(64)]
                dct, act = (DCL, ACL) if comp == 0 else (DCC, ACC)
                diff = zz[0] - pred[comp]
                pred[comp] = zz[0]
                s = category(diff)
                code, ln = dct[s]
                bw.put((code << s) | vbits(diff, s), ln + s)
                run = 0
                for k in range(1, 64):
                    v = zz[k]
                    if v == 0:
                        run += 1
                        continue
                    while run > 15:
                        code, ln = act[0xF0]
                        bw.put(code, ln)
                        run -= 16
                    s = category(v)
                    code, ln = act[(run << 4) | s]
                    bw.put((code << s) | vbits(v, s), ln + s)
                    run = 0
                if run:
                    code, ln = act[0x00]
                    bw.put(code, ln)
    bw.flush()
    return bytes(bw.out)


def jpeg_header(q_luma, q_chroma, w=W, h=H):
    """SOI .. SOS for the hardware's scan (what MBWB_CAM_jpegSetup() writes)."""
    out = bytearray(b'\xFF\xD8')
    for tid, t in ((0, q_luma), (1, q_chroma)):
        out += bytes([0xFF, 0xDB, 0x00, 0x43, tid]) + bytes(t[ZIGZAG[k]] for k in range(64))
    out += bytes([0xFF, 0xC0, 0x00, 17, 8, h >> 8, h & 255, w >> 8, w & 255, 3,
                  1, 0x21, 0, 2, 0x11, 1, 3, 0x11, 1])
    for cls_id, (bits, vals) in ((0x00, DC_LUMA), (0x10, AC_LUMA), (0x01, DC_CHROMA), (0x11, AC_CHROMA)):
        ln = 2 + 1 + 16 + len(vals)
        out += bytes([0xFF, 0xC4, ln >> 8, ln & 255, cls_id]) + bytes(bits) + bytes(vals)
    out += bytes([0xFF, 0xDA, 0x00, 12, 3, 1, 0x00, 2, 0x11, 3, 0x11, 0, 63, 0])
    return bytes(out)


def img_pixels(im):
    get = getattr(im, 'get_flattened_data', None) or im.getdata
    return list(get())


def load_png(path):
    from PIL import Image
    im = Image.open(path).convert('RGB').resize((W, H))
    px = []
    for r, g, b in img_pixels(im):
        px.append(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3))
    return px, im


def psnr(a, b):
    import numpy as np
    a = np.asarray(a, dtype=float)
    b = np.asarray(b, dtype=float)
    mse = ((a - b) ** 2).mean()
    return 99.0 if mse == 0 else 10 * math.log10(255 * 255 / mse)


# ---------------------------------------------------------------- ROM generator
def write_tables(path):
    lines = [
        '// jpeg_enc_tables.sv - GENERATED by sim/jpeg_enc/jpeg_enc_model.py tables; do not edit.',
        '// ROMs for jpeg_enc.sv: DCT basis, zigzag order and the Annex K Huffman tables.',
        '// SPDX-License-Identifier: MIT',
        '',
        '`default_nettype none',
        '',
        'package jpeg_enc_tables;',
        '',
        '    // DCT basis C[u][x] = round(8192 * 0.5 * c(u) * cos((2x+1) u pi / 16)), index u*8+x',
        '    function automatic logic signed [13:0] dct_c(input logic [5:0] i);',
        '        case (i)',
    ]
    for u in range(8):
        for x in range(8):
            v = DCT_C[u][x]
            lines.append(f"            6'd{u * 8 + x}: dct_c = {'-' if v < 0 else ''}14'sd{abs(v)};")
    lines += ['            default: dct_c = 14\'sd0;', '        endcase', '    endfunction', '',
              '    // zigzag index k -> natural index (row * 8 + col)',
              '    function automatic logic [5:0] zigzag(input logic [5:0] k);', '        case (k)']
    for k in range(64):
        lines.append(f"            6'd{k}: zigzag = 6'd{ZIGZAG[k]};")
    lines += ['            default: zigzag = 6\'d0;', '        endcase', '    endfunction', '',
              '    // DC tables: {length[4:0], code[10:0]} for category s (0..11); [4] chroma',
              '    function automatic logic [15:0] dc_code(input logic [4:0] i);', '        case (i)']
    for chroma, t in ((0, DCL), (1, DCC)):
        for s in range(12):
            code, ln = t[s]
            lines.append(f"            5'd{chroma * 16 + s}: dc_code = {{5'd{ln}, 11'd{code}}};")
    lines += ['            default: dc_code = 16\'d0;', '        endcase', '    endfunction', '',
              'endpackage', '',
              '// AC tables in one ROM (a RAMB18): address {chroma, run[3:0], size[3:0]},',
              '// data {length[4:0], code[15:0]}; one clock of latency.',
              'module jpeg_enc_ac_rom (',
              '    input  wire logic        i_clk,',
              '    input  wire logic        i_en,',
              '    input  wire logic [8:0]  i_addr,',
              '    output logic      [20:0] o_data',
              ');',
              '    (* rom_style = "block" *) logic [20:0] rom [0:511];',
              '    initial begin',
              '        for (int i = 0; i < 512; i++) rom[i] = 21\'d0;']
    for chroma, t in ((0, ACL), (1, ACC)):
        for sym, (code, ln) in sorted(t.items()):
            lines.append(f"        rom[{chroma * 256 + sym}] = {{5'd{ln}, 16'd{code}}};")
    lines += ['    end',
              '    always_ff @(posedge i_clk) if (i_en) o_data <= rom[i_addr];',
              'endmodule: jpeg_enc_ac_rom', '']
    with open(path, 'w', newline='\n') as f:
        f.write('\n'.join(lines))
    print('wrote', path)


def main():
    cmd = sys.argv[1] if len(sys.argv) > 1 else 'test'
    if cmd == 'check':
        # check <pixels.hex> <scan.hex> [q]: a simulation's scan against this model
        quality = int(sys.argv[4]) if len(sys.argv) > 4 else 50
        ql, qc = quality_tables(quality)
        px = [int(l, 16) for l in open(sys.argv[2]) if l.strip()]
        got = bytes(int(l, 16) for l in open(sys.argv[3]) if l.strip())
        if len(px) != W * H:
            print(f'*** JPEG CHECK FAILED: {len(px)} pixels ***'); sys.exit(1)
        want = encode_scan(px, ql, qc)
        if got != want:
            i = next((k for k in range(min(len(got), len(want))) if got[k] != want[k]), min(len(got), len(want)))
            print(f'*** JPEG CHECK FAILED: {len(got)} bytes, model {len(want)}, first difference at {i} ***')
            sys.exit(1)
        print(f'*** JPEG CHECK PASSED: {len(got)} scan bytes match the model ***')
        return
    if cmd == 'decode':
        # decode <png> [q]: the testbench's out_scan.hex as a JPEG, PSNR vs the png
        import io
        from PIL import Image
        quality = int(sys.argv[3]) if len(sys.argv) > 3 else 70
        ql, qc = quality_tables(quality)
        px, _ = load_png(sys.argv[2])
        scan = bytes(int(l, 16) for l in open(os.path.join(HERE, 'out_scan.hex')) if l.strip())
        data = jpeg_header(ql, qc) + scan + bytes([0xFF, 0xD9])
        open(os.path.join(HERE, 'out_frame.jpg'), 'wb').write(data)
        dec = Image.open(io.BytesIO(data)).convert('RGB')
        ref = [rgb565_to_888(p) for p in px]
        print(f'hardware scan: {len(data)} byte JPEG, PSNR {psnr(img_pixels(dec), ref):.2f} dB')
        return
    if cmd == 'tables':
        write_tables(os.path.join(ROOT, 'hdl', 'camera', 'jpeg_enc_tables.sv'))
        return
    png = sys.argv[2]
    quality = int(sys.argv[3]) if len(sys.argv) > 3 else 70
    ql, qc = quality_tables(quality)
    px, im = load_png(png)
    scan = encode_scan(px, ql, qc)
    data = jpeg_header(ql, qc) + scan + b'\xFF\xD9'
    if cmd == 'test':
        import io
        from PIL import Image
        dec = Image.open(io.BytesIO(data)).convert('RGB')
        ref = [rgb565_to_888(p) for p in px]
        print(f'{os.path.basename(png)} q{quality}: {len(data)} bytes, PSNR {psnr(img_pixels(dec), ref):.2f} dB')
        dec.save(os.path.join(HERE, 'model_out.png'))
    elif cmd == 'vectors':
        with open(os.path.join(HERE, 'enc_pixels.hex'), 'w') as f:
            f.writelines(f'{p:04x}\n' for p in px)
        rl = [reciprocal(ql[ZIGZAG[k]]) for k in range(64)]
        rc = [reciprocal(qc[ZIGZAG[k]]) for k in range(64)]
        with open(os.path.join(HERE, 'enc_qtab.hex'), 'w') as f:
            f.writelines(f'{v:04x}\n' for v in rl + rc)
        with open(os.path.join(HERE, 'enc_expected.hex'), 'w') as f:
            f.writelines(f'{b:02x}\n' for b in scan)
        with open(os.path.join(HERE, 'enc_header.bin'), 'wb') as f:
            f.write(jpeg_header(ql, qc))
        print(f'vectors: {len(px)} pixels, {len(scan)} scan bytes')


if __name__ == '__main__':
    main()
