# Project design and collaboration log

First recorded: 2026-11-21

Last updated: 2026-11-21

Scope: the MobileNet hardware, MicroBlaze integration, board validation and
memory/image-pipeline discussions in this chat.

This is a living design history. It records what the project owner requested,
how the assistant responded, what failed, and which results were actually
verified. The entries below follow conversation order; they are not individual
timestamped laboratory records. Proposed work is identified separately from
implemented work.

## Project direction

The intended application receives animal images from an external ESP32,
displays them on an ST7796S LCD, and classifies a resized image with the FPGA
MobileNet accelerator. MicroBlaze coordinates the peripherals through
Wishbone and runs the application under FreeRTOS.

The latest planned image flow is a **320×320 RGB565 source image**, held in
onboard DDR2, displayed by MicroBlaze, then resized and converted into the
CNN's **64×64 RGB888 input**. This DDR2 pipeline is planned, not implemented.

## 01 — Start with a repository-aware hardware review

**User interaction.** The owner asked the assistant to read
`Verilog-MobileNet/docs/hardware-plan.md`, summarize the plan, and propose
revisions in the context of the larger repository. The request specifically
included a testbench using real images and an iterative Vivado/Vitis debugging
process.

**Design implication.** The accelerator needed to match the existing software
MobileNet and fit into the actual MicroBlaze/Wishbone project. Verification
needed to compare against software-generated results, rather than merely show
that an RTL module compiled or produced a class number.

## 02 — Authorize implementation through physical-board validation

**User interaction.** After accepting the proposed revisions, the owner asked
the assistant to implement the hardware and keep its RTL in the MobileNet
subrepository. The requested sequence was: testbench verification, main-system
integration, FPGA synthesis/compilation, then a FreeRTOS test application once
the design fit. The owner explicitly permitted programming the attached board
and reading registers through JTAG.

**Implementation.** The supported hardware profile became MobileNetV1-0.25,
64×64 RGB, with four outputs: bird, cat, dog and horse. The implementation uses
integer arithmetic, synchronous memories and a sequential MAC engine.

The CNN was connected at **Wishbone address `0x80050000`**, with interrupt
controller input **6**, configured level-high. Its RTL, profile generator and
CNN-specific simulation remain in the submodule; system integration and the
FreeRTOS application are in the main repository.

## 03 — Resolve toolchain and workspace obstacles

**User interaction.** When the assistant could not find Vivado at the scripts'
assumed location or on PATH, the owner supplied
`E:\AMDDesignTools\2026.1\Vivado\bin\vivado.bat`. The owner later explicitly
asked the assistant to continue working through the remaining problems.

**Struggles and responses.**

| Obstacle | Response |
| --- | --- |
| Existing scripts assumed a missing `C:` tool installation | Use the installed Vivado/Vitis 2026.1 tools on `E:` and allow tool-path overrides |
| The project depended on an external `mbc_wb` custom IP repository | Locate and configure the installed IP repository |
| Vivado IP upgrade/generation failed with spaces in workspace paths | Use a temporary `R:` drive mapping to the same workspace |
| Board/IP metadata needed regeneration against the installed board definition | Build an isolated combined project, rebase generated-IP paths, and synchronize validated metadata |
| Reopening generated block designs exposed missing shared-IP source paths | Add a helper to populate the expected shared-source locations |
| Vitis OS names and workspace lifecycle differed from assumptions | Use the installed `freertos` OS name and fresh workspaces where necessary |
| An attempted project-file restore was rejected by automatic approval review | Preserve the working project and use backups/isolated project copies instead |

These steps produced reproducible build scripts while preserving a
pre-integration backup. They were part of making the implementation buildable
on the owner's actual computer, beyond writing the accelerator RTL.

## 04 — Change weights from software-loaded data to built-in ROM

**User interaction.** During implementation, the owner suggested hardcoding
the weights so a program would not have to load them over Wishbone.

**Decision.** Compile weights and biases into initialized, immutable FPGA
BRAM ROM. Use BRAM rather than a large flip-flop register array. Keep diagnostic
readback, reject weight writes, and make the model valid after reset. Replacing
the model requires regenerating the ROM and rebuilding the bitstream.

**Struggle.** Automatic ROM inference duplicated storage and exceeded the
device's BRAM budget. The implementation was changed to **54 explicitly banked
RAMB36E1 blocks**, with two read ports sharing the same stored weights.

**Verification.** Simulation checked all **54,898 words** on both physical ROM
ports. The eventual board test also checked all **219,592 model bytes** through
MMIO using CRC32, obtaining **`0xc184bf5f`**.

## 05 — Match the software's integer arithmetic and close timing

**Struggle.** Matching final classes alone was insufficient. The reference
runtime's rounding behavior differed between operator types: the tested
TensorFlow 2.20.0 native kernels used single rounding for convolution/dense,
double rounding for depthwise, and a distinct pooling rounding behavior.

**Response.** Compare every intermediate tensor against the pinned software
oracle and fix arithmetic at the first mismatch. The image regression covered
the supplied reference image plus four real CIFAR test photographs, one for
each deployed class.

Timing also required changes to the MAC/requantization pipeline and address
calculations. Arithmetic and address work were split across cycles rather than
relying on a long combinational path.

**Verified result.** All **115,460 intermediate tensor bytes per image** matched
for all five fixtures. Each inference took **17,938,797 core cycles**, or about
**179.4 ms at 100 MHz**, excluding host image loading and readback. This small
corpus demonstrates agreement on those inputs, not overall classification
accuracy.

## 06 — Board testing exposes a Wishbone integration problem

**Struggle.** Direct Wishbone simulation passed, but the actual
AXI-to-Wishbone bridge could advance its address before a delayed peripheral
ACK. The parent mux decoded the live address and STALL was tied low. This could
lose a delayed CNN transaction and stall MicroBlaze.

**Response.** Make the mux retain the accepted address, data and controls until
ACK. Connect STALL to limit the bridge to one outstanding peripheral request.
Add a regression that advances the master address to another region and queues
a second request while the CNN response is pending.

**Verified result.** The new delayed/queued transaction test and existing
LCD/subsystem regression passed. All 14 ESP UART regression cases also passed.
The full system was rebuilt and routed with the fix included.

## 07 — Adapt board verification around debugger instability

**Struggle.** Early FreeRTOS tests were controlled through a JTAG mailbox.
Large transfers and repeated run/stop/write sequences proved unreliable.
Observed errors included “Already running” and “MicroBlaze is not being
clocked.” A hardware-breakpoint checkpoint did not halt as expected. A software
breakpoint worked in an isolated check and allowed several image cases to pass,
but later mailbox writes still failed.

**Response.** Change the test application to run autonomously. Compile five
images and their expected scores into the test ELF, let FreeRTOS execute the
complete polling/interrupt sequence without debugger writes between cases,
then retain a report for JTAG readback. The task suspends after completion.

This avoided the unreliable interactive mailbox workflow. It does not establish
the root cause of every remaining debugger error or prove that arbitrary
interactive JTAG writes are now reliable.

**Verified result on 2026-11-21.**

- All five images passed in polling mode and again in interrupt mode.
- Scores, lowest-index argmax and cycle counts matched the reference.
- Exactly five CNN interrupts were recorded.
- Built-in model CRC32 matched the software bundle.
- A separate direct JTAG check confirmed ID `0x434e4e33`, idle/model-valid
  STATUS `0x8`, cleared IRQ enable/status, ERROR zero, class 3, and final scores
  `[-71, -58, -35, 15]`.
- The final autonomous test application occupied **172,584 bytes** of
  text/data/bss, including the embedded images.

The programmed configuration and application were volatile; this work did not
establish a standalone flash boot flow.

## 08 — Investigate why BRAM usage is high

**User interaction.** After the implementation report stated 96.7% BRAM usage,
the owner asked what “full system” included, what could be removed, and whether
MicroBlaze used FPGA BRAM or the board's external RAM.

**Measured routed result.**

| Resource | Usage |
| --- | ---: |
| LUTs | 8,330 / 63,400 |
| Flip-flops | 4,626 / 126,800 |
| BRAM tiles | 130.5 / 135 |
| DSPs | 4 / 240 |
| Worst setup slack at 100 MHz | +0.142 ns |
| Worst hold slack | +0.030 ns |

The hierarchical report explained the BRAM allocation:

| Consumer | 36 Kbit tile equivalents |
| --- | ---: |
| MicroBlaze 256 KiB local RAM | 64 |
| CNN weights and biases | 54 |
| CNN activation buffers | 6 |
| CNN input image buffer | 4 |
| CNN pixel lookup table | 0.5 |
| ESP UART FIFOs | 1.5 |
| LCD FIFO | 0.5 |
| **Total** | **130.5** |

**Clarification.** The CPU currently uses local BRAM, not DDR2. Suggested
savings included reducing local CPU RAM, moving its main memory to DDR2,
moving small ROM/FIFOs into distributed memory, and repacking the image buffer.
Those suggestions were not implemented during this discussion.

## 09 — Clarify unnecessary peripherals and SPI expansion

**User interaction.** The owner asked whether VGA or RGB LED support remained
and stated that those features were unnecessary. The owner also asked whether
there was room for another SPI connection to the ESP32.

**Findings.** VGA is absent from the implemented system; old source/template
material remains in the repository. RGB LED register/PWM support remains in the
source design and consumes no BRAM. Its removal was discussed but not performed.
The LCD and seven-segment controllers also remain.

Unused Pmod JC/JD signals, substantial spare LUT capacity, and free Wishbone
regions make a separate SPI connection a feasible addition. A proposed design
uses the FPGA as controller, ESP32 as peripheral and a READY handshake, with
shallow buffers to avoid a large BRAM allocation. That SPI link has not yet
been implemented or timing-validated.

## 10 — Clarify embedded images versus physical BRAM allocation

**User interaction.** The owner asked whether embedded test images force the
program to allocate extra BRAM.

**Clarification.** The five images are uncompressed 64×64 RGB888 arrays in the
ELF's read-only data section: **12 KiB each, 60 KiB total**, plus 20 bytes of
expected scores. They occupy part of the existing 256 KiB processor memory.
They are not five additional hardware image buffers.

Removing the arrays frees software capacity inside that allocation; it does
not automatically release BRAM tiles. The Vivado memory configuration must also
be reduced and the hardware rebuilt to obtain physical BRAM savings. The
assistant explicitly clarified this distinction after previously suggesting
that removing images could enable a 128 KiB CPU-memory configuration.

## 11 — Refine the actual image-storage requirement

**User interaction.** The owner explained the application goal: MicroBlaze
should display a 320×320 image and then subsample it for the CNN. This shifted
the discussion from fitting a hardware test to supporting the production image
pipeline.

The owner initially specified 16-bit RGB, then said an 8-bit image would be
acceptable. The assistant explained RGB332 at 8 bits per pixel, its 100 KiB
storage requirement, and the need to expand colors for the LCD and CNN. This
was a possible fallback, not an implemented format change.

The discussion then returned to retaining **16-bit RGB565** using DDR2:

| Representation | Storage |
| --- | ---: |
| 320×320 RGB332 | 100 KiB |
| 320×320 RGB565 | 200 KiB |
| 320×320 RGB888 | 300 KiB |
| 64×64 RGB888 CNN input | 12 KiB |

The assistant identified two approaches: stream image chunks while preparing a
thumbnail, or retain the complete image in DDR2 and process it after display.
The LCD has its own display memory, so keeping a picture visible does not itself
require an FPGA framebuffer. However, the current LCD connection has no MISO
readback, so it should not be treated as a source store for later resizing.

## 12 — Choose a DDR2-backed direction and package the plan

**User interaction.** The owner asked for more detail about DDR2, whether most
MicroBlaze memory could move there while preserving Wishbone MMIO, and whether
that would accommodate the full 16-bit image and the CNN input. After discussing
the architecture, the owner requested an implementation plan and then asked to
package it into a Markdown file.

**Design direction.** Use the board's **128 MiB DDR2** for program/data memory
and image buffers, retain a small BRAM startup/vector area, and leave the CNN's
weights and working memories local. Keep the existing peripheral addresses.
MMIO address ranges route accesses to hardware; they do not require reserving
an equally sized portion of ordinary RAM.

The proposed plan uses a **32 KiB BRAM startup area** and a provisional DDR2
range of **`0x90000000–0x97FFFFFF`**, separate from existing Wishbone addresses.
It covers controller/calibration bring-up, memory tests, instruction access and
linker changes, the RGB565 framebuffer, reference-matched resizing, LCD output,
ESP32 SPI transport, FreeRTOS integration and optional flash boot.

The owner asked for this design log so the record can be updated as development
continues. The detailed next-work plan is
[DDR2 image pipeline implementation plan](ddr2-image-pipeline-plan.md).

## Collaboration observations

- The owner set concrete integration constraints: keep accelerator RTL in the
  submodule, use Wishbone, test real images, prove device fit, and validate on the
  attached board.
- The owner steered the implementation during execution, particularly the move
  to built-in weights, and supplied local installation information when needed.
- Follow-up questions examined the reported resource usage rather than treating
  “it fits” as sufficient. That exposed CPU RAM as a major BRAM consumer.
- The owner clarified the intended image workflow and explored color-depth
  tradeoffs before requesting the DDR2 plan.
- The assistant used simulation, synthesis, implementation and board tests in
  sequence. Several issues only appeared at the next layer: arithmetic in full
  traces, timing during routing, bridge behavior on the board, and debugger
  instability during interactive tests.
- Explanations needed to distinguish logical memory use, allocated hardware
  blocks, memory-mapped registers, persistent flash and volatile DDR2. Those
  distinctions directly affected the design choices.

## State at the end of this entry

**Implemented and verified:** fixed-profile CNN RTL and ROM, Wishbone
integration with retained transactions/STALL, real-image simulation, routed
100 MHz system, autonomous FreeRTOS tests and direct JTAG register checks.

**Documented proposals, not implemented:** DDR2 controller and processor
migration, reduced BRAM startup memory, full-resolution framebuffer and resize
pipeline, separate ESP32 SPI link, optional standalone flash boot, and removal
of RGB LED support.

**Outstanding checks:** net BRAM use after adding MIG/caches; DDR2 calibration
and reset behavior; startup/interrupt placement; cache/MMIO boundaries; exact
RGB565 conversion and resizing semantics; SPI reliability; end-to-end latency
and classification behavior on production-format images.

## Evidence and related documents

- [CNN implementation report](cnn-implementation.md).
- [Routed utilization](validation/cnn/utilization_routed.rpt).
- [Hierarchical utilization](validation/cnn/utilization_hierarchical.rpt).
- [Timing report](validation/cnn/timing_routed.rpt).
- [Hardware acceptance hashes](validation/cnn/timing_accepted.json).
- [Board test transcript](validation/cnn/board_results.txt).
- [Direct JTAG register transcript](validation/cnn/board_registers.txt).
- [Firmware build and source hashes](validation/cnn/firmware.json).
- [DDR2 implementation plan](ddr2-image-pipeline-plan.md).

## How to extend this log

Append new numbered entries with a date. Record the user request or steering,
the decision and reason, implementation changes, encountered problems,
verification evidence, and remaining work. Preserve historical measurements
and identify which build each new measurement belongs to. Correct prior
assumptions explicitly instead of silently rewriting the history.

Suggested entry template:

```markdown
## NN — YYYY-MM-DD — Topic

**User interaction:** Request, correction, constraint or decision.

**Decision and implementation:** What changed and why; mark proposals clearly.

**Struggles and response:** Failure symptoms, investigation and resolution or
remaining uncertainty.

**Verification:** Build/artifact identity, tests, board observations and links.

**Remaining work:** Follow-up items and unresolved questions.
```
