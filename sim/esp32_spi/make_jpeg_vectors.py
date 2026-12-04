"""Test vectors for tb_wb_esp_spi test 18 (JPEG mode).

Writes, next to this script:
  jpeg_test.hex      the JPEG file, one byte (hex) per line
  jpeg_test_565.hex  its decoded image as the RGB565 bytes jpeg_rx sends
                     (raster order, high byte first), one per line
The decoded pixels come from the bit-exact core_jpeg model in sim/jpeg/jpeg_ref.py.
usage: python make_jpeg_vectors.py [jpeg]   (default: sim/jpeg/images/cat1_q75_opt.jpg)
"""
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "jpeg"))
import jpeg_ref  # noqa: E402
import numpy as np  # noqa: E402

src = Path(sys.argv[1]) if len(sys.argv) > 1 else HERE.parent / "jpeg" / "images" / "cat1_q75_opt.jpg"
data = src.read_bytes()
rgb = jpeg_ref.decode(data).astype(np.uint16)
assert rgb.shape == (320, 320, 3), rgb.shape
px = ((rgb[..., 0] >> 3) << 11) | ((rgb[..., 1] >> 2) << 5) | (rgb[..., 2] >> 3)
out = px.astype(">u2").tobytes()
(HERE / "jpeg_test.hex").write_text("".join(f"{b:02x}\n" for b in data))
(HERE / "jpeg_test_565.hex").write_text("".join(f"{b:02x}\n" for b in out))
print(f"{src.name}: {len(data)} JPEG bytes -> {len(out)} RGB565 bytes")
