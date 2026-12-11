"""Make 320x320 baseline test JPEGs from a folder of photos.

Each photo is center-cropped to a square and resized to 320x320 (Lanczos),
then saved as 4:2:0 baseline JPEG with standard (std) and image-optimized
(opt) Huffman tables. Writes sim/jpeg/images/<name>_q<Q>_<std|opt>.jpg.
usage: python make_test_jpegs.py <photo folder> [quality ...]
"""
import sys
from pathlib import Path
from PIL import Image

if len(sys.argv) < 2:
    sys.exit("usage: make_test_jpegs.py <photo folder> [quality ...]")
src = Path(sys.argv[1])
out = Path(__file__).resolve().parent / "images"
out.mkdir(exist_ok=True)
qualities = [int(q) for q in sys.argv[2:]] or [90]
for path in sorted(src.glob("*.jpg")):
    im = Image.open(path).convert("RGB")
    s = min(im.size)
    left, top = (im.width - s) // 2, (im.height - s) // 2
    im = im.crop((left, top, left + s, top + s)).resize((320, 320), Image.LANCZOS)
    name = path.stem.replace(" ", "")
    for q in qualities:
        for tag, opt in (("std", False), ("opt", True)):
            dst = out / f"{name}_q{q}_{tag}.jpg"
            im.save(dst, "JPEG", quality=q, subsampling=2, optimize=opt, progressive=False)
            print(dst.name, dst.stat().st_size)
