"""Convert the FPGA's int8 MobileNet to an ESP-DL model (separate data point).

ESP-DL quantizes models itself (ESP-PPQ, power-of-two scales), so it cannot
run the FPGA's model.tflite as is.  This script:

1. rebuilds the network in float PyTorch from the int8 bundle (weights and
   biases dequantized exactly with their per-channel scales; SAME padding,
   ReLU6, mean, dense as in the manifest),
2. checks that float model against the FPGA reference on the 112 comparison
   images (scripts/compare_esp32_fpga.py),
3. quantizes it with ESP-PPQ for the ESP32-S3, calibrating on *other*
   augmentations of the 8 demo photos (random crops, flips, brightness; not
   the 112 test variants),
4. runs the quantized graph on the 112 images (what the board should give),
5. writes espdl/model.espdl and src/espdl_input_lut.h (raw RGB -> int8 input).

Needs torch, esp-ppq, numpy, Pillow, pyserial (imported by the comparison
script).  Run from the project folder:
  python scripts/espdl_convert.py
"""
import argparse
import json
import random
import sys
from pathlib import Path

import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F
from PIL import Image, ImageEnhance, ImageOps

HERE = Path(__file__).resolve().parent
PROJECT = HERE.parent
sys.path.insert(0, str(HERE))
import fpga_reference as ref  # noqa: E402
import compare_esp32_fpga as cmp  # noqa: E402

OUT_MODEL = PROJECT / 'espdl' / 'model.espdl'
OUT_LUT = PROJECT / 'src' / 'espdl_input_lut.h'


class Bundle:
    def __init__(self):
        self.commit = ref.pinned_commit()
        self.m = json.loads(ref.git_bytes(self.commit, f'{ref.BUNDLE}/manifest.json'))
        self.c = ref.git_bytes(self.commit, f'{ref.BUNDLE}/constants.bin')
        self.t = {t['index']: t for t in self.m['tensors']}

    def const(self, idx):
        t = self.t[idx]
        dt = {'int8': np.int8, 'int32': np.int32}[t['dtype']]
        a = np.frombuffer(self.c, dtype=dt, count=int(np.prod(t['shape'])), offset=t['constant_offset'])
        return a.reshape(t['shape']).astype(np.float64)

    def deq(self, idx, axis):
        """Dequantized constant: int * scale (per channel along `axis`)."""
        a, s = self.const(idx), np.array(self.t[idx]['scales'])
        shape = [1] * a.ndim
        if s.size > 1:
            shape[axis] = s.size
        return a * s.reshape(shape)


def same_pad(n_in, n_out, k, s):
    total = max((n_out - 1) * s + k - n_in, 0)
    return total // 2, total - total // 2


class FloatMobileNet(nn.Module):
    """NCHW float network equivalent to the int8 model (before rounding)."""

    def __init__(self, b: Bundle, relu6=True):
        super().__init__()
        self.layers = nn.ModuleList()
        self.kinds = []
        for op in b.m['operators']:
            kind = op['kind']
            if kind == 'QUANTIZE':
                continue
            if kind in ('CONV_2D', 'DEPTHWISE_CONV_2D'):
                x_t, w_i, b_i = op['inputs']
                y_t = op['outputs'][0]
                n_in = b.t[x_t]['shape'][1]
                n_out = b.t[y_t]['shape'][1]
                if kind == 'CONV_2D':
                    w = b.deq(w_i, 0).transpose(0, 3, 1, 2)        # OHWI -> OIHW
                    groups = 1
                else:
                    w = b.deq(w_i, 3)[0].transpose(2, 0, 1)[:, None]  # 1HWC -> C1HW
                    groups = w.shape[0]
                k, s = w.shape[2], op['StrideH']
                top, bottom = same_pad(n_in, n_out, k, s) if op['padding'] == 'SAME' else (0, 0)
                conv = nn.Conv2d(w.shape[1] * groups, w.shape[0], k, s,
                                 padding=top if top == bottom else 0, groups=groups)
                conv.weight.data = torch.tensor(w, dtype=torch.float32)
                conv.bias.data = torch.tensor(b.deq(b_i, 0), dtype=torch.float32)
                seq = [] if top == bottom else [nn.ZeroPad2d((top, bottom, top, bottom))]
                seq.append(conv)
                if op['fused_activation'] == 'RELU6':
                    seq.append(nn.ReLU6() if relu6 else nn.ReLU())
                self.layers.append(nn.Sequential(*seq))
            elif kind == 'MEAN':
                self.layers.append(nn.Sequential(nn.AdaptiveAvgPool2d(1), nn.Flatten()))
            elif kind == 'FULLY_CONNECTED':
                x_t, w_i, b_i = op['inputs']
                w = b.deq(w_i, 0)
                fc = nn.Linear(w.shape[1], w.shape[0])
                fc.weight.data = torch.tensor(w, dtype=torch.float32)
                fc.bias.data = torch.tensor(b.deq(b_i, 0), dtype=torch.float32)
                self.layers.append(fc)
            else:
                raise ValueError(kind)
            self.kinds.append(kind)

    def forward(self, x):
        for layer in self.layers:
            x = layer(x)
        return x


def float_input(b: Bundle, raw_hwc):
    """Raw 128x128 RGB -> the float value of the int8 tensor after QUANTIZE."""
    lut = np.array(b.m['input_pixel_lut'], dtype=np.float64)
    q = b.t[b.m['input_tensor']]
    x = (lut[raw_hwc] - q['zero_points'][0]) * q['scales'][0]
    return torch.tensor(x.transpose(2, 0, 1)[None], dtype=torch.float32)


def test_images():
    """The 112 comparison images as 128x128 raw RGB (same path as the board)."""
    out = []
    for name, label, rgb in cmp.demo_images():
        for vname, v in cmp.variants(rgb):
            raw = ref.area_128(ref.rgb565_be_to_rgb(cmp.to_rgb565_be(v)))
            out.append((name, vname, label, raw))
        out.append((name, 'rgb888', label, ref.area_128(rgb)))
    return out


def calibration_images(n=256, seed=1234):
    """Random augmentations of the demo photos, unlike the 112 test variants."""
    rng = random.Random(seed)
    photos = [Image.fromarray(rgb) for _, _, rgb in cmp.demo_images()]
    out = []
    for i in range(n):
        im = photos[i % len(photos)]
        size = rng.randint(200, 320)
        x0, y0 = rng.randint(0, 320 - size), rng.randint(0, 320 - size)
        im = im.crop((x0, y0, x0 + size, y0 + size)).resize((320, 320), Image.BILINEAR)
        if rng.random() < 0.5:
            im = ImageOps.mirror(im)
        im = ImageEnhance.Brightness(im).enhance(rng.uniform(0.7, 1.3))
        im = ImageEnhance.Color(im).enhance(rng.uniform(0.7, 1.3))
        rgb = np.asarray(im.convert('RGB'), dtype=np.uint8)
        out.append(ref.area_128(ref.rgb565_be_to_rgb(cmp.to_rgb565_be(rgb))))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--relu', action='store_true', help='ReLU instead of ReLU6 (needed for --equalize)')
    ap.add_argument('--equalize', action='store_true', help='cross-layer equalization')
    ap.add_argument('--bias-correct', action='store_true')
    ap.add_argument('--lsq', action='store_true', help='LSQ fine-tuning of the quantization scales')
    ap.add_argument('--quant-type', default='w8a8', help='w8a8 or w8a16')
    ap.add_argument('--no-write', action='store_true', help='do not write the model and LUT')
    args = ap.parse_args()
    b = Bundle()
    model = FloatMobileNet(b, relu6=not args.relu).eval()
    fpga = ref.FpgaCnn()
    out_q = b.t[b.m['output_tensor']]
    tests = test_images()

    # 1. Float model vs the FPGA (int8) on the test images.
    agree = 0
    for _, _, label, raw in tests:
        with torch.no_grad():
            f = model(float_input(b, raw))[0].numpy()
        q = fpga.run(raw)
        agree += int(np.argmax(f) == np.argmax(q))
    print(f'float rebuild vs FPGA int8: same class on {agree}/{len(tests)} test images')

    # 2. ESP-PPQ for the ESP32-S3.
    from esp_ppq.api import QuantizationSettingFactory, espdl_quantize_torch
    setting = QuantizationSettingFactory.espdl_setting()
    if args.equalize:
        setting.equalization = True
        setting.equalization_setting.iterations = 10
        setting.equalization_setting.value_threshold = 0.4
        setting.equalization_setting.opt_level = 2
    if args.bias_correct:
        setting.bias_correct = True
    if args.lsq:
        setting.lsq_optimization = True
        setting.lsq_optimization_setting.steps = 500
        setting.lsq_optimization_setting.collecting_device = 'cpu'
    from esp_ppq.executor import TorchExecutor
    calib = [float_input(b, raw)[0] for raw in calibration_images()]
    loader = torch.utils.data.DataLoader(calib, batch_size=1, shuffle=False)
    OUT_MODEL.parent.mkdir(parents=True, exist_ok=True)
    graph = espdl_quantize_torch(model=model, espdl_export_file=str(OUT_MODEL), calib_dataloader=loader,
                                 calib_steps=len(calib), input_shape=[1, 3, 128, 128], target='esp32s3',
                                 quant_type=args.quant_type, setting=setting, device='cpu', error_report=True, export_test_values=False,
                                 verbose=0)
    executor = TorchExecutor(graph=graph, device='cpu')

    # Input quantization: ESP-DL int8 with a power-of-two scale.
    in_var = graph.inputs[next(iter(graph.inputs))]
    in_cfg = in_var.dest_ops[0].input_quant_config[0]
    in_scale = float(in_cfg.scale)
    exponent = int(round(np.log2(in_scale)))
    print(f'ESP-DL input: int8, scale 2^{exponent} ({in_scale})')

    # 3. Quantized graph on the test images: classes vs labels and vs FPGA.
    rows, correct_q, correct_f, agree_q = [], 0, 0, 0
    for name, vname, label, raw in tests:
        y = executor.forward(inputs=float_input(b, raw))[0][0].numpy()
        q = fpga.run(raw)
        cq, cf = int(np.argmax(y)), int(np.argmax(q))
        correct_q += cq == label
        correct_f += cf == label
        agree_q += cq == cf
        rows.append((name, vname, label, cq, cf))
    print(f'options: {vars(args)}')
    print(f'ESP-PPQ model (simulated): correct {correct_q}/{len(tests)}, FPGA correct {correct_f}/{len(tests)}, '
          f'same class as FPGA {agree_q}/{len(tests)}')
    if args.no_write:
        return
    (OUT_MODEL.parent / 'simulated_classes.json').write_text(json.dumps(rows), encoding='utf-8')

    # 4. Raw pixel -> ESP-DL int8 input, through the model's own input LUT.
    lut = np.array(b.m['input_pixel_lut'], dtype=np.float64)
    q_in = b.t[b.m['input_tensor']]
    x = (lut - q_in['zero_points'][0]) * q_in['scales'][0]
    v = np.clip(np.floor(x / in_scale + 0.5), -128, 127).astype(int)
    body = ',\n'.join('  ' + ', '.join(f'{int(t):4d}' for t in v[i:i + 16]) for i in range(0, 256, 16))
    OUT_LUT.write_text(
        '// Generated by scripts/espdl_convert.py: raw 8-bit pixel -> ESP-DL int8\n'
        f'// input (scale 2^{exponent}), through the FPGA model\'s input LUT.\n'
        '#pragma once\n#include <cstdint>\n\n'
        f'constexpr int kEspdlInputExponent = {exponent};\n'
        f'static const int8_t espdl_input_lut[256] = {{\n{body}\n}};\n', encoding='utf-8', newline='\n')
    print(f'wrote {OUT_MODEL} ({OUT_MODEL.stat().st_size} bytes) and {OUT_LUT}')


if __name__ == '__main__':
    main()
