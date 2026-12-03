"""Bit-exact NumPy model of the FPGA CNN core (Verilog-MobileNet rtl/cnn_core.sv).

Computes the int8 scores the FPGA returns for a 128x128 RGB input, from the
same files the bitstream's ROMs are built from: the model bundle's
constants.bin (weights), rtl/generated/biases.mem, qparams.mem, pixels.mem and
cnn_profile.vh.  Everything is read from the Verilog-MobileNet commit that the
parent repository pins (git ls-tree HEAD Verilog-MobileNet), so the reference
cannot drift from what the FPGA is built from, whatever the submodule's
working tree has checked out.

Arithmetic, as in the RTL requantizer:
  CONV_2D, FULLY_CONNECTED  acc = sum((x - iz) * w) + bias,
                            y = (acc * M + 2^(30+s)) >> (31+s)   (single rounding)
  DEPTHWISE_CONV_2D         h = (acc * M + 2^30) >> 31, then a rounding divide
                            by 2^s (TFLite's double rounding)
  MEAN (4x4)                (sum(x + 128) + 9) >> 4, minus 128
  then + output zero point and clamp.
The FPGA RTL is verified bit-exact against TFLite's builtin kernels
(compile_hardware.py's fixtures); the self-test here checks this model
against the 5 fixture scores in sw/apps/cnn_test_images.h.

  python scripts/fpga_reference.py            self-test
"""
import io
import json
import re
import subprocess
import sys
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent.parent              # PlatformIO/ESP32-standalone-cnn
ROOT = HERE.parent.parent                                  # final_project
SUBMODULE = ROOT / 'Verilog-MobileNet'
BUNDLE = 'models/mobilenet025-animals128-seed7/integer'


def pinned_commit():
    out = subprocess.run(['git', '-C', str(ROOT), 'ls-tree', 'HEAD', 'Verilog-MobileNet'],
                         capture_output=True, text=True, check=True).stdout.split()
    return out[2]


def git_bytes(commit, path):
    return subprocess.run(['git', '-C', str(SUBMODULE), 'show', f'{commit}:{path}'],
                          capture_output=True, check=True).stdout


def s8(v):
    return v - 256 if v > 127 else v


class FpgaCnn:
    def __init__(self, commit=None):
        self.commit = commit or pinned_commit()
        g = lambda p: git_bytes(self.commit, p)
        self.manifest = json.loads(g(f'{BUNDLE}/manifest.json'))
        self.constants = g(f'{BUNDLE}/constants.bin')
        self.model = g(f'{BUNDLE}/model.tflite')
        self.trace_npz = g(f'{BUNDLE}/trace.npz')
        profile = json.loads(g('rtl/generated/profile.json'))
        if profile['model_sha256'] != self.manifest['model_sha256']:
            raise SystemExit('rtl/generated was built from a different model than the bundle')
        self.pixels = np.array([s8(int(v, 16)) for v in g('rtl/generated/pixels.mem').split()],
                               dtype=np.int64)
        self.biases = np.array([int(v, 16) for v in g('rtl/generated/biases.mem').split()],
                               dtype=np.int64)
        self.biases = np.where(self.biases >= 1 << 31, self.biases - (1 << 32), self.biases)
        qp = [int(v, 16) for v in g('rtl/generated/qparams.mem').split()]
        self.qmul = np.array([((q & 0xFFFFFFFF) ^ 0x80000000) - 0x80000000 for q in qp], dtype=np.int64)
        self.qshift = np.array([s8(q >> 32) for q in qp], dtype=np.int64)
        self.layers = {}
        for m in re.finditer(r'(\d+): begin (.*?) end', g('rtl/generated/cnn_profile.vh').decode()):
            self.layers[int(m.group(1))] = {k: int(v) for k, v in
                                            re.findall(r'(\w+) <= (-?\d+);', m.group(2))}

    def tensor(self, idx):
        t = self.manifest['tensors'][idx]
        dt = {'int8': np.int8, 'int32': np.int32}[t['dtype']]
        a = np.frombuffer(self.constants, dtype=dt, count=int(np.prod(t['shape'])),
                          offset=t['constant_offset'])
        return a.reshape(t['shape']).astype(np.int64)

    def requant(self, acc, L, depthwise):
        ch = np.arange(acc.shape[-1])
        M = self.qmul[L['qbase'] + ch]
        s = -self.qshift[L['qbase'] + ch]             # right shift (RTL sc = -shift)
        prod = acc * M
        if depthwise:
            high = (prod + (1 << 30)) >> 31
            mask = (np.int64(1) << s) - 1
            y = (high >> s) + ((high & mask) > ((mask >> 1) + (high < 0))).astype(np.int64)
        else:
            y = (prod + (np.int64(1) << (30 + s))) >> (31 + s)
        return np.clip(y + L['oz'], L['clo'], L['chi'])

    def run(self, raw, keep=False):
        """raw: uint8 [128,128,3] RGB.  Returns int8 scores[4] (and every layer if keep)."""
        x = self.pixels[np.asarray(raw, dtype=np.int64)]       # layer 0: LUT + QUANTIZE
        trace = {58: x}
        ops = self.manifest['operators']
        for n in range(1, 30):
            L, op = self.layers[n], ops[n]
            kind = L['kind']
            if kind in (1, 2):
                w = self.tensor(op['inputs'][1])
                bias = self.biases[L['qbase'] + np.arange(L['oc'])]
                xi = x - L['iz']
                kh, kw, st = L['kh'], L['kw'], L['stride']
                oh, ow = L['oh'], L['ow']
                # pad top/left by pady/padx; the bottom/right overhang reads zeros
                pad = np.zeros((L['ih'] + kh + 1, L['iw'] + kw + 1, xi.shape[2]), dtype=np.int64)
                pad[L['pady']:L['pady'] + L['ih'], L['padx']:L['padx'] + L['iw']] = xi
                acc = np.zeros((oh, ow, L['oc']), dtype=np.int64)
                for ky in range(kh):
                    for kx in range(kw):
                        win = pad[ky:ky + st * oh:st, kx:kx + st * ow:st]
                        if kind == 1:
                            acc += win @ w[:, ky, kx, :].T
                        else:
                            acc += win * w[0, ky, kx, :]
                x = self.requant(acc + bias, L, depthwise=(kind == 2))
            elif kind == 3:
                s = (x + 128).reshape(-1, x.shape[-1]).sum(0)
                x = ((s + 9) >> 4) - 128
            else:
                w = self.tensor(op['inputs'][1])
                bias = self.biases[L['qbase'] + np.arange(L['oc'])]
                acc = (x - L['iz']) @ w.T + bias
                x = self.requant(acc, L, depthwise=False)
            trace[op['outputs'][0]] = x
        scores = x.astype(np.int8)
        return (scores, trace) if keep else scores


def area_128(rgb):
    """320x320x3 uint8 -> 128x128x3, the FPGA's esp_downscale area filter."""
    w = np.array([2, 2, 1, 0, 0, 0, 0, 1, 2, 2], dtype=np.int64).reshape(2, 5)
    a = np.asarray(rgb, dtype=np.int64).reshape(64, 5, 320, 3)
    rows = np.einsum('pk,gkxc->gpxc', w, a).reshape(128, 320, 3)
    b = rows.reshape(128, 64, 5, 3)
    out = np.einsum('pk,ygkc->ygpc', w, b).reshape(128, 128, 3)
    return ((out + 12) // 25).astype(np.uint8)


def rgb565_be_to_rgb(buf):
    """320x320 RGB565, high byte first -> 8-bit RGB, (v<<3)|(v>>2) expansion."""
    p = np.frombuffer(buf, dtype='>u2').astype(np.int64).reshape(320, 320)
    r, g, b = p >> 11, (p >> 5) & 63, p & 31
    return np.stack([(r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)], -1).astype(np.uint8)


def fixtures():
    text = (ROOT / 'sw/apps/cnn_test_images.h').read_text()
    crc = re.search(r'CNN_TEST_MODEL_CRC32 (0x[0-9a-fA-F]+)', text).group(1)
    scores_txt = text[text.index('cnn_test_scores'):text.index('cnn_test_images[')]
    scores = [list(map(int, s.split(','))) for s in re.findall(r'\{(-?\d+,-?\d+,-?\d+,-?\d+)\}', scores_txt)]
    body = text[text.index('cnn_test_images['):]
    images = [np.array(list(map(int, re.findall(r'\d+', blk))), dtype=np.uint8).reshape(128, 128, 3)
              for blk in re.findall(r'\{([\d,\s]+)\}', body)]
    return images, scores, crc


def selftest():
    cnn = FpgaCnn()
    print(f'Verilog-MobileNet {cnn.commit[:7]}, model SHA-256 {cnn.manifest["model_sha256"][:16]}...')
    z = np.load(io.BytesIO(cnn.trace_npz))
    _, trace = cnn.run(z['raw_rgb'][0], keep=True)
    bad = 0
    for idx in sorted(trace):
        key = f'tensor_{idx}'
        if key not in z:
            continue
        ref = z[key].reshape(trace[idx].shape).astype(np.int64)
        diff = int(np.abs(ref - trace[idx]).max())
        bad += diff != 0
        if diff:
            print(f'  {key}: max |diff| {diff}')
    # trace.npz is informational: it was recorded with a different TFLite kernel
    # set than the fixtures (its final scores differ from fixture 0's by 1).
    # The FPGA is verified against the fixtures (BUILTIN_WITHOUT_DEFAULT_DELEGATES).
    print(f'bundle trace.npz (other TFLite kernels, informational): '
          f'{"all layers exact" if not bad else f"{bad} layers differ"}')
    images, scores, _ = fixtures()
    ok = 0
    for i, (img, ref) in enumerate(zip(images, scores)):
        got = cnn.run(img).tolist()
        ok += got == ref
        print(f'  fixture {i}: {got}  reference {ref}  {"exact" if got == ref else "DIFF"}')
    print(f'fixtures (the FPGA golden reference): {ok}/{len(images)} exact')
    return ok == len(images)


if __name__ == '__main__':
    sys.exit(0 if selftest() else 1)
