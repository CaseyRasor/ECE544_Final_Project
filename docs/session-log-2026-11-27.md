# Integration session log — 2026-11-27

**Roles.** Casey did the design work: the end-to-end architecture (ESP32 → SPI → FPGA →
LCD + CNN, streamed with no frame buffer), the test plan and the order of steps, the
choice of test images, the screen behavior, the timing requirement, and all Vivado,
Vitis and board work. Claude (AI assistant) wrote the low-level code under Casey's
direction, checked builds, and diagnosed problems from the board output Casey supplied.

## Decisions (Casey)
- Images: ten or so animal photos, sent as 320×320 RGB565 from the ESP32.
- Bring-up order: first stream to the LCD only, then add the CNN.
- Hold each image for 3 s and cycle through all 8.
- Classification time is measured by a software timer from the start of image receipt
  to the CNN result, not the CNN's own cycle register.

## Work
| Area | Change | Verified |
|---|---|---|
| ESP32 config | N16R8: 16 MB flash, octal PSRAM on, custom `partitions.csv` (4 MB app, about 12 MB `images`) | builds |
| Image prep | `scripts/make_esp_images.py`: crops, resizes to 320×320, outputs RGB565 big-endian `images.bin`, `esp_images.h` and previews (JPEG/PNG/WebP/AVIF in) | 8 images converted |
| ESP32 firmware | `images.bin` embedded; `/imgs`, `/img <n>\|all`, `/imgbulk <n>`; IMAGE protocol (mailbox `0x02IILL00`, user bit `0x0004`, `IMAGE`/`CLASS` replies) | board |
| FPGA app | `sw/apps/test_mbwb_esp_image_freertos.c` (Vitis `esp_screen_CNN`): streams rows to the LCD as they arrive and checks them with a CRC-32 | board: 8/8 |
| CNN | 5×5 box average into 64×64 RGB888 during streaming, CNN with interrupt; result bar, PASS/FAIL, scores | board |
| Timing | Stopwatch: AXI timer 0, counter 1 at 100 MHz, from "ready for image" to the CNN done interrupt; console shows the receive/load/CNN breakdown | board |

## Notes
- The CNN's 179.4 ms is its hardware cycle count (START to done). It's the same for
  every image because the network does a fixed amount of work.
- Bug: this BSP's timer library puts the FreeRTOS tick on AXI timer 1 and the sleep
  timer on timer 0 (`bsp/include/xtimer_config.h`). The first stopwatch reprogrammed
  timer 1, which stopped the tick and hung the app at its first `vTaskDelay`. The
  stopwatch moved to counter 1 of timer 0, which is unused.
- The ESP32 project's text files use CRLF line endings, so keep them CRLF when editing.
- Open: box average vs. the bilinear resize the model was trained with (check with the
  teammate). These are photos, but the model was trained on CIFAR, so expect some
  misclassifications.
- Uncommitted: all of the above, plus the 2026-11-26 LCD test change and its log.
