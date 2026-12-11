# Camera streaming design log

December 5, 2026

This log records the decisions behind adding camera streaming and browser-visible FPGA predictions to the ESP32 image uploader. For deployment instructions, see the [HTTPS camera uploader handoff](https-camera-handoff.md).

## 1. Start with the existing raw image path

The goal was to use a laptop or phone camera to show live images on the LCD and classify them on the FPGA. The main questions were whether Wi-Fi would limit frame rate and whether the LCD could finish drawing before the next frame arrived.

We chose **320×320 RGB565** for the first video implementation. It reuses the existing uploader, quad-SPI transport, FPGA downscaler, and 128×128 CNN input. Each raw frame is 200 KiB. At 10 FPS, that is about 16.4 Mbit/s of image payload before network overhead. JPEG remains available for photo uploads. It can reduce network traffic, but it adds MicroBlaze decode and resize work and still produces the same number of RGB565 pixels for the LCD.

The existing board measurements put raw ESP32-to-FPGA receive at about **25 ms**, inference at **2.8 ms**, and a 320×320 LCD update at about **67 ms** at 25 MHz. Wi-Fi was outside those measurements. The LCD was the slowest measured stage, and the post-image result screen and three-second demo hold added further delay. At that resolution and clock, 67 ms corresponds to roughly 15 displayed FPS before other overhead. [Project measurements](../README.md)

## 2. Offer separate photo and video modes

The uploader gained **Upload picture** and **Video mode**. Photo upload keeps the crop controls, expected class, image formats, and detailed on-board result. Video uses a live preview, a center crop, and a compact LCD prediction label. Stopping video or switching back to photo mode releases the camera.

The first video implementation sent one frame at a time, waited for classification and drawing, and capped sends at 8 FPS. That provided a simple baseline for bring-up. We later raised the cap to 15 FPS to evaluate pipelining, then removed it because the goal was to show fresh frames as quickly as the camera and transport allow. The browser still keeps one upload in flight and samples the newest available camera frame when it can send again. [Browser video sender](../PlatformIO/ESP32-image-uploader/web/src/LiveVideo.svelte)

## 3. Overlap reception and drawing with two DDR2 buffers

The ESP32 receives the complete HTTP frame in PSRAM before sending its pixels over SPI. Forwarding chunks over SPI as Wi-Fi delivers the same frame was discussed separately. The implemented overlap is across successive frames.

We added a second 200 KiB DDR2 frame buffer and a separate LCD task. The FPGA acknowledges a video frame after its SPI write, CRC check, and classification. The next upload can begin while the LCD task draws the previous frame. The two tasks exchange ownership by passing buffer pointers, with no pixel copies between the buffers. The LCD returns a buffer after it finishes drawing from it.

At first, video waited when both buffers were occupied. We changed that policy so that a new frame can replace the one waiting for display. The receiver claims the pending buffer before SPI writes to it. The buffer currently being drawn stays under the LCD task’s exclusive ownership. If the LCD finishes while the spare buffer is being written, it waits for a complete, validated frame and its prediction. A frame that has already been classified can be replaced before it reaches the screen. This favors fresh imagery over displaying every accepted frame.

The browser shows **FPGA acceptance FPS** and **LCD display FPS** separately. The first is based on upload replies, while the second uses the FPGA’s LCD completion counter. The latest LCD completion can appear in a later upload response because the counters are sampled during uploads. Normal photo mode still waits for pending video drawing and processes photos one at a time with the existing hold. Using the spare buffer for photos was discussed as a follow-up that would preserve submission order. [FPGA frame ownership and display task](../sw/apps/test_mbwb_esp_image_freertos.c)

## 4. Return the FPGA prediction to the browser

The ESP32 now matches the FPGA’s `CLASS` reply and image receipt to the same frame ID. The upload response includes the predicted class or an unavailable result. The photo view shows the last successfully submitted photo’s prediction. The video view updates with each acknowledged classification, so it can show a prediction ahead of the image currently on the LCD. The LCD still draws each frame with its own matching prediction. [ESP32 SPI reply handling](../PlatformIO/ESP32-image-uploader/src/SpiLink.cpp)

## 5. Keep the local demo simple and document remote HTTPS

The laptop demo uses Vite on `http://localhost` and proxies `/api` to the ESP32. The browser treats localhost as a secure context for camera access. A phone on the same Wi-Fi can open the ESP32’s HTTP page for photo uploads, but live camera access needs a secure context. Joining the same network or requesting the desktop version of the page does not change that. [Browser secure contexts](https://developer.mozilla.org/en-US/docs/Web/Security/Defenses/Secure_Contexts)

We discussed three HTTPS deployment choices.

| Setup | Reason to choose it | Status |
| --- | --- | --- |
| Local HTTPS reverse proxy | Keeps live camera traffic on the LAN when the phone and ESP32 share a network | Discussed |
| Cloudflare Tunnel to the existing uploader | Uses the current page and `/api` on one HTTPS hostname from a different network. An internet-connected computer near the ESP32 runs the connector | Documented |
| GitHub Pages or Cloudflare static hosting plus a relay | Lets the ESP32 open its own outbound secure WebSocket, so it can run without a connector computer on its network | Documented as future work |

Static hosting supplies the HTTPS page. Remote frames still need a route to the ESP32. For a direct relay, the planned design pairs authenticated phone and ESP32 connections, keeps at most one waiting frame, and returns predictions with the matching frame ID. A full-frame cloud relay can add substantial delay. As an illustration, a 200 KiB frame takes about 82 ms on a 20 Mbit/s link, before internet travel time or forwarding on the second leg. The remote latency estimates have not been measured on this setup. [HTTPS deployment handoff](https-camera-handoff.md)

## Verification and open work

- The updated MicroBlaze app and both ESP32 targets built successfully. The SPI host tests and all 14 browser tests passed. Browser tests use mocked device replies.
- The software changes reuse the FPGA bitstream. Load the updated `ddr2_test` app and ESP32 firmware for an end-to-end run. Use the latest local Vite frontend or upload the rebuilt website filesystem for the ESP32-hosted page.
- On hardware, compare accepted FPS and LCD FPS, confirm that a newer pending frame replaces an older one, and verify that the LCD waits for a complete frame when it catches up to the receiver.
- Measure local and remote camera-to-prediction and camera-to-LCD latency under the same conditions before choosing a remote deployment or adding compression.
