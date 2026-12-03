"""Compare the firmware's per-layer trace with the bundle's reference trace.

The firmware prints, when its self-test scores differ from the reference,
lines such as
    trace tensor_59 n=8192 sum=-12345 first=127,43,-52,-128
for reference image 0.  Pass a file holding the serial log; this prints each
tensor's reference sum and first values next to the firmware's, and marks the
first layer that differs.

    python scripts/compare_trace.py serial_log.txt
"""
import json
import re
import sys
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[3]
BUNDLE = ROOT / 'Verilog-MobileNet' / 'models' / 'mobilenet025-cifar4' / 'integer'


def main():
    trace = np.load(BUNDLE / 'trace.npz')
    ops = {}
    for op in json.loads((BUNDLE / 'manifest.json').read_text())['operators']:
        for out in op['outputs']:
            ops[out] = op['kind']
    log = Path(sys.argv[1]).read_text(errors='replace')
    first_bad = None
    for m in re.finditer(r'trace tensor_(\d+) n=(\d+) sum=(-?\d+) first=(-?\d+),(-?\d+),(-?\d+),(-?\d+)', log):
        idx, n, s = int(m[1]), int(m[2]), int(m[3])
        fw_first = [int(m[k]) for k in range(4, 8)]
        key = f'tensor_{idx}'
        if key not in trace:
            continue
        ref = trace[key].astype(np.int64).reshape(-1)
        ok = ref.size == n and int(ref.sum()) == s and ref[:4].tolist() == fw_first
        if not ok and first_bad is None:
            first_bad = idx
        print(f'{key:10s} {ops.get(idx, "?"):18s} n={n:6d} ref sum {int(ref.sum()):8d} '
              f'fw sum {s:8d}  ref first {ref[:4].tolist()} fw first {fw_first}  '
              f'{"ok" if ok else "DIFFERS"}')
    print(f'first differing tensor: {first_bad}' if first_bad else 'all traced tensors match')


if __name__ == '__main__':
    main()
