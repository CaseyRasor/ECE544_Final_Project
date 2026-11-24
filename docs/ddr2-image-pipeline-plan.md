# DDR2-backed MicroBlaze image pipeline implementation plan

Status: proposed; this document does not indicate that DDR2 or the ESP32 SPI
transport has been implemented.

## Objective

Move MicroBlaze's main application memory into the Nexys A7's onboard 128 MiB
DDR2, retaining a small FPGA BRAM startup area and the existing Wishbone
peripheral address map. Receive a full **320×320 RGB565 image**, display it on
the LCD, resize it to **64×64 RGB888**, and classify it with the existing
MobileNet accelerator.

DDR2 is external to the FPGA but already installed on the board. The proposed
source format uses **16 bits per pixel**, not 16 bits per color channel.

```mermaid
flowchart LR
    ESP[ESP32] <-->|SPI| MB[MicroBlaze]
    MB <--> DDR[DDR2: application and image buffers]
    BOOT[Small BRAM boot area] --> MB
    MB -->|Wishbone RGB565 pixels| LCD[LCD]
    MB -->|Wishbone 64x64 RGB888| CNN[MobileNet CNN]
```

## Current baseline

- MicroBlaze has 256 KiB of local BRAM memory; DDR2 is not connected.
- The complete system uses 130.5 of 135 BRAM tiles and meets 100 MHz timing.
- The CPU local memory accounts for 64 BRAM tiles.
- CNN RTL resides in the `Verilog-MobileNet` submodule. Its weights and biases
  are immutable FPGA ROM; its input and activation buffers are also local.
- The CNN accepts 12,288 raw RGB888 bytes through Wishbone at `0x80050000`.
- The existing autonomous FreeRTOS test passes five images in polling mode and
  five in interrupt mode, with matching scores and 17,938,797 core cycles each.
- The LCD already supports incremental RGB565 pixel writes. The ESP32 link is
  currently UART; the separate SPI transport is proposed work.

See [current integration and validation](cnn-implementation.md) for the
baseline build, tests and reports.

## 1. Preserve the baseline and establish the memory layout

Preserve the current timing-approved bitstream, XSA, ELF and test reports as a
rollback baseline. Keep the CNN RTL in the submodule, including its built-in
weights and working buffers.

Use this proposed memory map, subject to Vivado address validation:

| Region | Proposed allocation |
| --- | --- |
| `0x00000000–0x00007FFF` | 32 KiB BRAM for startup, vectors and diagnostics |
| `0x90000000–0x97FFFFFF` | 128 MiB DDR2 |
| Existing peripheral addresses | Retained |
| `0x80030000` | Existing LCD MMIO interface |
| `0x80040000` | Existing ESP32 UART MMIO interface |
| `0x80050000` | Existing CNN MMIO interface |
| `0x80060000` | Proposed ESP32 SPI peripheral |

Reserve separate DDR2 regions for application memory and framebuffers so heap
or stack growth cannot overwrite images. Keep linker reservations and software
buffer definitions consistent with the generated hardware memory map.

Reducing local RAM from 256 KiB to 32 KiB would release **56 BRAM tiles before
accounting for the DDR controller and any caches**. Measure actual savings from
the implemented utilization report.

## 2. Add and validate the DDR2 controller

Generate a MIG controller for the board's installed DDR2 memory using its
documented device settings and fixed pinout. Connect its AXI memory interface
to MicroBlaze with the required clock-domain crossings, resets and
calibration-status monitoring.

Start with a small diagnostic program executing from BRAM. It must wait for
calibration, report a timeout if initialization fails, and then test DDR2.
DDR2 application downloads must also wait until calibration completes.

**Acceptance:** address-alias tests, walking-bit patterns, byte-enable writes,
pseudorandom data and repeated reads pass across the memory. Repeat after
processor resets and FPGA reconfiguration. Run destructive whole-memory tests
from BRAM; later tests executing from DDR2 must exclude live application data.

## 3. Move the application into DDR2

Add MicroBlaze instruction access to DDR2 and update the Vitis platform and
linker configuration. Place application code, read-only data, FreeRTOS heap,
task stacks and image buffers in DDR2. Retain correct startup and interrupt
vector handling in the small BRAM region.

Initially load the DDR2 application through JTAG after calibration completes.
Enable and evaluate caches in a separate step, with peripheral MMIO excluded
from caching.

**Acceptance:** the existing autonomous FreeRTOS CNN regression passes from
DDR2—five images in polling mode and five in interrupt mode—with unchanged
scores, argmax and CNN cycle counts.

## 4. Implement the framebuffer and image conversion

Allocate the following buffers in DDR2:

| Buffer | Required size |
| --- | ---: |
| Primary 320×320 RGB565 framebuffer | 200 KiB |
| Optional second framebuffer | 200 KiB |
| 64×64 RGB888 thumbnail | 12 KiB |

The CNN's existing separate 12 KiB input buffer remains inside the FPGA and
requires no enlargement.

Start with one framebuffer and explicit ownership: receive the complete frame,
validate it, display it, resize it, then classify it.

Define RGB565 channel order and transport byte order. Implement RGB565-to-RGB888
expansion and a deterministic resize algorithm. Extend the software oracle to
perform the same conversion and resize, generating expected thumbnail bytes
and classification scores.

The existing reference uses PIL bilinear resizing. A simpler averaging or
sampling method must be treated as a preprocessing change and validated. Build
goldens from the decoded RGB565 source so they include its color quantization.

**Acceptance:** MicroBlaze's thumbnail matches the software reference
byte-for-byte.

## 5. Validate LCD output from DDR2

Use the existing LCD pixel-writing interface to send the framebuffer in rows
or chunks. Configure a 320×320 display window at the chosen screen position.

Test solid colors, color bars, gradients and real photographs. Check
orientation, RGB/BGR ordering, byte order and clipping.

**Acceptance:** simulation verifies the transmitted pixel sequence, and the
physical LCD displays the expected images correctly.

## 6. Add the ESP32 SPI transport

Use a separate SPI connection on an unused Pmod header, with the FPGA as
controller, the ESP32 as peripheral, and a READY handshake. Select final ESP32
GPIOs against the actual module and its existing connections.

Transfer frames in bounded chunks rather than adding a large FPGA FIFO.
Define a packet format containing frame ID, dimensions, pixel format, chunk
offset, payload length and CRC.

Add bounds checks, transfer timeouts and recovery for interrupted or corrupt
frames. Publish a framebuffer for processing only after the complete frame
passes validation. Use shallow SPI buffers to conserve BRAM.

**Acceptance:** the received DDR2 framebuffer matches the ESP32 source CRC,
including tests with deliberately corrupted and interrupted transfers.

## 7. Connect the complete FreeRTOS workflow

Implement this sequence:

**Receive → validate → display → resize → load CNN → infer → return/display result**

Write the thumbnail into the existing CNN input window in the required
ascending word order. Retain its completion interrupt and error handling.

Begin with sequential processing. Add double buffering only after the complete
path works reliably. Measure SPI reception, LCD transfer, resizing, CNN loading
and inference separately.

**Acceptance:** multiple real 320×320 images pass through the complete system,
with results matching the software reference.

## 8. Complete hardware acceptance and optional standalone boot

Rebuild and route the full system. Require passing setup and hold timing,
review BRAM usage by hierarchy, and rerun the Wishbone, LCD, ESP UART and CNN
regressions. Export the matching XSA and rebuild software.

Once JTAG operation is reliable, optionally add flash boot. Retain the FPGA
configuration image and application in separate flash regions. Have the BRAM
loader wait for DDR2, verify and load the application, then start it. Establish
the flash partition layout before programming either image.

## Deliverables

- Reproducible Vivado build scripts, DDR2 constraints and updated hardware export.
- Vitis platform, linker configuration, BRAM startup program and DDR2 application.
- ESP32 SPI firmware and FPGA SPI peripheral/driver.
- RGB565 conversion and resize implementation with software-reference fixtures.
- Autonomous board tests, transport-error tests and memory diagnostics.
- Updated memory map, boot instructions, resource reports and stage timings.

## References

- [Current CNN integration and validation](cnn-implementation.md).
- [CNN input and arithmetic contract](../Verilog-MobileNet/docs/numeric-contract.md).
- [Digilent Nexys A7 reference manual](https://digilent.com/reference/_media/reference/programmable-logic/nexys-a7/nexys-a7_rm.pdf): DDR2 device, capacity and board settings.
- [AMD MIG AXI4 interface documentation](https://docs.amd.com/r/en-US/ug586_7Series_MIS/AXI4-Slave-Interface).
- [ESP-IDF ESP32-S3 SPI peripheral documentation](https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/api-reference/peripherals/spi_slave.html).
