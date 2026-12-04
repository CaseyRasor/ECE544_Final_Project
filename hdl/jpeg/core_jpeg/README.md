# core_jpeg (vendored)

Baseline JPEG decoder by Ultra-Embedded, Apache License 2.0 (see `LICENSE`
and the header of each file).

- Source: https://github.com/ultraembedded/core_jpeg, directory `src_v/`
- Commit: bb03cce45d0b7459d395486e9e1db3de1b416bd2 (2020-10-26)
- Local modifications (each marked in the file), for 100 MHz timing and
  block RAM use on the Artix-7; pixel output is unchanged (checked bit-exact):
  - `jpeg_output.v`: one more pipeline stage in the YCbCr->RGB conversion.
  - `jpeg_dht.v` (writable tables only): the Huffman lookup latches its input
    on the request; results come one cycle later.
  - `jpeg_mcu_id.v`: the image ends after its last block row (frame height),
    not only when EOI has been seen; fixes a phantom row below the image when
    the last block's data outruns the input lookahead.
  - `jpeg_idct_ram_dp.v`, `jpeg_idct_transpose_ram.v`, `jpeg_dqt.v`: small
    RAMs in distributed (LUT) RAM instead of block RAM.
- Project-specific logic lives in `hdl/jpeg/` (`jpeg_rx.sv`, `jpeg_raster.sv`).

Supported: baseline (sequential) JPEG, monochrome, YCbCr 4:4:4 and 4:2:0,
standard or (with `SUPPORT_WRITABLE_DHT=1`) image-supplied Huffman tables.
Not supported: progressive, 4:2:2, restart markers.

## Known problems (worked around in `../jpeg_rx.sv`, found in simulation)

1. `inport_last_i` on a word makes `jpeg_input` accept that word after its
   first byte, dropping the rest, which can include the image's closing
   `FF D9`; the decoder then never finishes.  `jpeg_rx` never sets last and
   pads the final word with `00` bytes (ignored after EOI).
2. `jpeg_input` decodes markers from `inport_data_i` without checking
   `inport_valid_i`, so a stale word during an input gap can fake a marker
   (e.g. `FF D8`) and restart the image.  `jpeg_rx` drives the bus to zero
   when it is not valid.
3. With `SUPPORT_WRITABLE_DHT=1`, `jpeg_dht` keeps Huffman state from the
   previous image: the symbol RAM write pointer is only cleared by reset, and
   code lengths with no codes keep their old min/max codes.  Every image after
   the first can decode wrongly.  `jpeg_rx` resets the core at the start of
   every image.

Checked with `sim/jpeg/run_jpeg_sim.py` against the bit-exact model
`sim/jpeg/jpeg_ref.py`.
