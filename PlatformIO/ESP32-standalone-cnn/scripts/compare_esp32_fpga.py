"""Classify the same images on the ESP32 (TFLM + ESP-NN) and with the FPGA's
arithmetic, and compare classes, scores and timing.

Images: the 8 photos the FPGA demo uses (PlatformIO/ESP32_bridge/images/
images.bin, 320x320 RGB565 as the uploader sends them) plus variants of each
(mirror, crops, brightness, rotation), all re-encoded to RGB565.  Each image
goes to the ESP32 over the USB-Serial-JTAG test link (src/test_link.h), which
runs the same downscale + classify code as a web upload and returns the int8
scores, its timing and the CRC-32 of its 128x128 CNN input.  The FPGA's scores
come from scripts/fpga_reference.py, a bit-exact model of cnn_core.sv
(checked against the FPGA's golden fixtures before anything else runs).

Needs numpy, Pillow and pyserial.
  python scripts/compare_esp32_fpga.py COM14 [--report results/compare.md]
"""
import argparse
import json
import statistics
import sys
import time
import zlib
from pathlib import Path

import numpy as np
from PIL import Image, ImageEnhance, ImageOps
import serial

sys.path.insert(0, str(Path(__file__).resolve().parent))
import fpga_reference as ref  # noqa: E402

HERE = Path(__file__).resolve().parent.parent
IMAGES = HERE.parent / 'ESP32_bridge' / 'images'
CLASSES = ['bird', 'cat', 'dog', 'horse']
FPGA_CYCLES = 1678363            # cnn_core.sv, 128x128 (sw/apps/test_mbwb_cnn_freertos.c)
FPGA_HZ = 150e6                  # CNN clock (clk_out4 behind wb_cnn_cdc)


def demo_images():
    header = (IMAGES / 'esp_images.h').read_text()
    names = [l.strip().strip('",') for l in header.split('esp_img_names')[1].split('};')[0].splitlines()[1:] if '"' in l]
    labels = [int(v) for v in header.split('esp_img_labels')[1].split('{')[1].split('}')[0].replace(',', ' ').split()]
    data = (IMAGES / 'images.bin').read_bytes()
    out = []
    for i, (name, label) in enumerate(zip(names, labels)):
        rgb = ref.rgb565_be_to_rgb(data[i * 204800:(i + 1) * 204800])
        out.append((name, label, rgb))
    return out


def to_rgb565_be(rgb):
    a = np.asarray(rgb, dtype=np.uint16)
    p = ((a[..., 0] >> 3) << 11) | ((a[..., 1] >> 2) << 5) | (a[..., 2] >> 3)
    return p.astype('>u2').tobytes()


def variants(rgb):
    """Mirror, crops, brightness and rotation of a 320x320 image, as 320x320 RGB."""
    im = Image.fromarray(rgb)
    out = [('original', im), ('mirror', ImageOps.mirror(im))]
    for name, box in [('crop-center', (24, 24, 296, 296)), ('crop-tl', (0, 0, 272, 272)),
                      ('crop-tr', (48, 0, 320, 272)), ('crop-bl', (0, 48, 272, 320)),
                      ('crop-br', (48, 48, 320, 320))]:
        out.append((name, im.crop(box).resize((320, 320), Image.LANCZOS)))
    for f in (0.8, 1.2):
        out.append((f'bright-{f}', ImageEnhance.Brightness(im).enhance(f)))
    for deg in (-8, 8):
        out.append((f'rotate{deg:+d}', im.rotate(deg, Image.BICUBIC).crop((20, 20, 300, 300))
                    .resize((320, 320), Image.LANCZOS)))
    out.append(('mirror-crop', ImageOps.mirror(im).crop((24, 24, 296, 296)).resize((320, 320), Image.LANCZOS)))
    out.append(('contrast-0.8', ImageEnhance.Contrast(im).enhance(0.8)))
    return [(n, np.asarray(v.convert('RGB'), dtype=np.uint8)) for n, v in out]


class Esp32:
    def __init__(self, port):
        self.s = serial.Serial()
        self.s.port, self.s.baudrate, self.s.timeout = port, 115200, 0.2
        self.s.dtr = False          # opening the port must not reset the chip
        self.s.rts = False
        self.s.open()
        time.sleep(0.3)
        self.s.reset_input_buffer()

    def command(self, cmd, depth=0, label=0, payload=b'', timeout=10.0):
        self.s.write(b'CNNT' + bytes([cmd, depth, label, 0]) + payload)
        end, line = time.time() + timeout, b''
        while time.time() < end:
            line += self.s.read(4096)
            while b'\n' in line:
                one, line = line.split(b'\n', 1)
                if one.startswith(b'CNNRES '):
                    return json.loads(one[7:].decode())
        raise TimeoutError('no reply from the ESP32 test link')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('port')
    ap.add_argument('--report', help='write a Markdown report here')
    args = ap.parse_args()

    cnn = ref.FpgaCnn()
    images, scores, _ = ref.fixtures()
    fix_ok = sum(cnn.run(i).tolist() == s for i, s in zip(images, scores))
    print(f'FPGA reference model: Verilog-MobileNet {cnn.commit[:7]}, {fix_ok}/5 golden fixtures exact')
    if fix_ok != 5:
        sys.exit('the FPGA reference does not reproduce the golden fixtures')

    esp = Esp32(args.port)
    info = esp.command(0)
    print(f'ESP32: {info["kernels"]}, {info["placement"]}, {info["cpuMhz"]} MHz, '
          f'{info["input"]}x{info["input"]} input')

    rows = []
    for name, label, rgb in demo_images():
        for vname, v in variants(rgb):
            payload = to_rgb565_be(v)
            # The FPGA's view: the same RGB565 bytes, expanded and area-filtered.
            x = ref.area_128(ref.rgb565_be_to_rgb(payload))
            f_scores = cnn.run(x).tolist()
            r = esp.command(1, 16, label, payload)
            rows.append(dict(image=name, variant=vname, label=label, depth=16,
                             fpga=f_scores, fpga_cls=int(np.argmax(f_scores)),
                             esp=r['scores'], esp_cls=r['class'],
                             crc_ok=r['inputCrc'] == f'{zlib.crc32(x.tobytes()):08x}',
                             cnn_ms=r['cnnMs'], down_ms=r['downscaleMs'], lut_ms=r['lutMs'],
                             cycles=r['cnnCycles']))
            d = max(abs(a - b) for a, b in zip(f_scores, r['scores']))
            print(f'  {name:12s} {vname:13s} FPGA {CLASSES[rows[-1]["fpga_cls"]]:5s} {f_scores}  '
                  f'ESP32 {CLASSES[r["class"]]:5s} {r["scores"]}  |diff| {d}  '
                  f'{"" if rows[-1]["crc_ok"] else "INPUT CRC MISMATCH "}{r["cnnMs"]:.2f} ms')
        # RGB888 upload of the original too (the uploader's 24-bit mode).
        payload = rgb.tobytes()
        x = ref.area_128(rgb)
        f_scores = cnn.run(x).tolist()
        r = esp.command(1, 24, label, payload)
        rows.append(dict(image=name, variant='rgb888', label=label, depth=24,
                         fpga=f_scores, fpga_cls=int(np.argmax(f_scores)),
                         esp=r['scores'], esp_cls=r['class'],
                         crc_ok=r['inputCrc'] == f'{zlib.crc32(x.tobytes()):08x}',
                         cnn_ms=r['cnnMs'], down_ms=r['downscaleMs'], lut_ms=r['lutMs'],
                         cycles=r['cnnCycles']))

    n = len(rows)
    agree = sum(r['fpga_cls'] == r['esp_cls'] for r in rows)
    exact = sum(r['fpga'] == r['esp'] for r in rows)
    crc = sum(r['crc_ok'] for r in rows)
    diffs = [max(abs(a - b) for a, b in zip(r['fpga'], r['esp'])) for r in rows]
    acc_f = sum(r['fpga_cls'] == r['label'] for r in rows)
    acc_e = sum(r['esp_cls'] == r['label'] for r in rows)
    cnn_ms = [r['cnn_ms'] for r in rows]
    down = [r['down_ms'] for r in rows if r['depth'] == 16]
    lut = [r['lut_ms'] for r in rows]
    fpga_ms = FPGA_CYCLES / FPGA_HZ * 1e3
    hist = {k: diffs.count(k) for k in sorted(set(diffs))}
    lines = [
        f'# ESP32-S3 vs FPGA: the same 128x128 MobileNet',
        '',
        f'Model: Verilog-MobileNet {cnn.commit[:7]}, `mobilenet025-animals128-seed7`, '
        f'SHA-256 {cnn.manifest["model_sha256"][:16]}..., {cnn.manifest["macs_per_image"]:,} MACs per image.',
        f'ESP32: {info["kernels"]}, {info["placement"]}, {info["cpuMhz"]} MHz. '
        f'FPGA: 8-lane `cnn_core`, {FPGA_HZ / 1e6:.0f} MHz.',
        '',
        f'{n} images: the 8 demo photos, {len(variants(rgb)) - 1} variants of each (RGB565), '
        f'and each original as RGB888.',
        '',
        '| | ESP32-S3 | FPGA |',
        '|---|---|---|',
        f'| Correct class (of {n}) | {acc_e} | {acc_f} |',
        f'| CNN time per image | {statistics.mean(cnn_ms):.2f} ms (min {min(cnn_ms):.2f}, max {max(cnn_ms):.2f}) | '
        f'{fpga_ms:.2f} ms ({FPGA_CYCLES:,} cycles) |',
        f'| Speed-up | 1x | {statistics.mean(cnn_ms) / fpga_ms:.1f}x |',
        '',
        f'- Same class on both: **{agree}/{n}**',
        f'- Identical int8 scores: {exact}/{n}; largest score difference {max(diffs)} '
        f'(count by max |diff|: {", ".join(f"{k}: {v}" for k, v in hist.items())})',
        f'- ESP32 CNN input identical to the FPGA downscaler\'s (CRC-32): {crc}/{n}',
        f'- ESP32 downscale {statistics.mean(down):.2f} ms (RGB565), input LUT {statistics.mean(lut):.2f} ms',
        '',
        'Scores can differ by a few counts because TFLM/ESP-NN requantize CONV_2D and',
        'FULLY_CONNECTED with double rounding, where the FPGA (like TFLite\'s builtin kernels) rounds once.',
        '',
    ]
    if 'ESP-DL' in info['kernels']:
        # A re-quantized model (scripts/espdl_convert.py): its scores have
        # their own power-of-two scale, so only classes compare.
        lines[lines.index('- Same class on both: **' + f'{agree}/{n}' + '**') + 1] = (
            '- ESP-DL runs its own ESP-PPQ quantization of the network (power-of-two scales), '
            "so its scores are on a different scale from the FPGA's; only classes compare")
        lines[-3:-1] = ['ESP-DL model: scripts/espdl_convert.py (float rebuild of the FPGA weights,',
                        'ReLU, cross-layer equalization, bias correction, ESP-PPQ int8 for the ESP32-S3).']
    lines += [
        '| Image | Variant | Label | FPGA | FPGA scores | ESP32 | ESP32 scores | ESP32 ms |',
        '|---|---|---|---|---|---|---|---|',
    ]
    for r in rows:
        lines.append(f'| {r["image"]} | {r["variant"]} | {CLASSES[r["label"]]} | {CLASSES[r["fpga_cls"]]} | '
                     f'{r["fpga"]} | {CLASSES[r["esp_cls"]]} | {r["esp"]} | {r["cnn_ms"]:.2f} |')
    text = '\n'.join(lines) + '\n'
    print('\n'.join(lines[:22]))
    if args.report:
        Path(args.report).parent.mkdir(parents=True, exist_ok=True)
        Path(args.report).write_text(text, encoding='utf-8', newline='\n')
        print(f'report written to {args.report}')


if __name__ == '__main__':
    main()
