"""Check sw/apps/sw_cnn.c on the PC: bit-exact with the hardware CNN?

Compiles sw_cnn.c + sw_cnn_model.c with a host gcc (Vivado's bundled MinGW
by default, or $CC) and runs it on
  * the 5 fixture images in sw/apps/cnn_test_images.h, against the scores the
    FPGA's CNN returns for them (the board test's goldens), and
  * random and flat 128x128 images, against the bit-exact NumPy model
    (PlatformIO/ESP32-standalone-cnn/scripts/fpga_reference.py).

  python scripts/check_sw_cnn.py [N random images, default 20]
"""
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parent.parent
APPS = ROOT / 'sw' / 'apps'
sys.path.insert(0, str(ROOT / 'PlatformIO' / 'ESP32-standalone-cnn' / 'scripts'))
from fpga_reference import FpgaCnn, fixtures  # noqa: E402

VIVADO_GCC = Path('C:/AMDDesignTools/2026.1/Vivado/tps/mingw/10.0.0/win64.o/nt/bin/gcc.exe')

HARNESS = r'''
#include <stdio.h>
#include "sw_cnn.h"
static uint8_t img[SWCNN_INPUT_BYTES];
int main(int argc, char **argv) {
    (void)argc;
    FILE *in = fopen(argv[1], "rb"), *out = fopen(argv[2], "wb");
    if (!in || !out) return 1;
    while (fread(img, 1, sizeof img, in) == sizeof img) {
        int8_t s[SWCNN_CLASSES];
        sw_cnn_run(img, s, 0, 0);
        fwrite(s, 1, sizeof s, out);
    }
    fclose(in); fclose(out);
    return 0;
}
'''


def main():
    n_random = int(sys.argv[1]) if len(sys.argv) > 1 else 20
    cc = os.environ.get('CC') or (str(VIVADO_GCC) if VIVADO_GCC.exists() else shutil.which('gcc'))
    if not cc:
        sys.exit('no host gcc: set CC')
    cnn = FpgaCnn()
    fix_imgs, fix_scores, _ = fixtures()
    rng = np.random.default_rng(544)
    rand = [rng.integers(0, 256, (128, 128, 3), dtype=np.uint8) for _ in range(n_random)]
    rand += [np.zeros((128, 128, 3), np.uint8), np.full((128, 128, 3), 255, np.uint8)]
    images = fix_imgs + rand

    with tempfile.TemporaryDirectory() as tmp:
        tmp = Path(tmp)
        (tmp / 'harness.c').write_text(HARNESS)
        exe = tmp / 'sw_cnn_pc.exe'
        env = dict(os.environ, PATH=str(Path(cc).parent) + os.pathsep + os.environ['PATH'])
        subprocess.run([cc, '-std=c99', '-O2', '-Wall', '-Wextra', '-I', str(APPS),
                        str(APPS / 'sw_cnn.c'), str(APPS / 'sw_cnn_model.c'), str(tmp / 'harness.c'),
                        '-o', str(exe)], check=True, env=env)
        (tmp / 'in.bin').write_bytes(b''.join(np.ascontiguousarray(i).tobytes() for i in images))
        subprocess.run([str(exe), str(tmp / 'in.bin'), str(tmp / 'out.bin')], check=True, env=env)
        got = np.frombuffer((tmp / 'out.bin').read_bytes(), dtype=np.int8).reshape(-1, 4)

    bad = 0
    for i, ref in enumerate(fix_scores):
        ok = got[i].tolist() == ref
        bad += not ok
        print(f'  fixture {i}: C {got[i].tolist()}  FPGA {ref}  {"exact" if ok else "DIFF"}')
    for j, img in enumerate(rand):
        ref = cnn.run(img).tolist()
        ok = got[len(fix_imgs) + j].tolist() == ref
        bad += not ok
        if not ok:
            print(f'  random {j}: C {got[len(fix_imgs) + j].tolist()}  reference {ref}  DIFF')
    print(f'{len(fix_imgs)} fixtures + {len(rand)} random/flat images: '
          f'{"ALL EXACT" if not bad else f"{bad} DIFFER"}')
    return bad == 0


if __name__ == '__main__':
    sys.exit(0 if main() else 1)
