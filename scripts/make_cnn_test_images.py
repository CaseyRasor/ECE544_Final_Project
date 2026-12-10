"""Copy the verified 128x128 TFLite fixture header into the MicroBlaze app.

Generate the fixtures first with Verilog-MobileNet/tools/compile_hardware.py.
"""

import json
from pathlib import Path
import shutil
import zlib


ROOT = Path(__file__).resolve().parents[1]
CNN = ROOT / "Verilog-MobileNet"
FIXTURES = CNN / "build" / "fixtures"


def main():
    # Refuse a fixture header built for a different model: its model hash must
    # match the RTL profile, and its CRC must match the weight ROM the
    # bitstream is built with.
    profile = json.loads((CNN / "rtl/generated/profile.json").read_text(encoding="utf-8"))
    fixture = json.loads((FIXTURES / "metadata.json").read_text(encoding="utf-8"))
    header = FIXTURES / "cnn_test_images.h"
    constants = (CNN / "rtl/generated/weights.mem").read_text().split()
    crc = zlib.crc32(b"".join(int(word, 16).to_bytes(4, "little") for word in constants))
    if (fixture["model_sha256"] != profile["model_sha256"] or
            f"#define CNN_TEST_MODEL_CRC32 0x{crc:08x}U" not in header.read_text()):
        raise ValueError("Regenerate the CNN fixtures for the current RTL model")
    shutil.copyfile(header, ROOT / "sw/apps/cnn_test_images.h")


if __name__ == "__main__":
    main()
