# Phone camera and FPGA classifier design log

Created December 5, 2026 at 11:49:48 AM PST (America/Los_Angeles).

## Deployment and data path

The phone browser captures and center-crops live frames to 320 × 320. Photos use an adjustable crop. The hosted page sends binary images over a secure WebSocket to a Cloudflare Worker. The ESP32 opens its own outbound WebSocket to the Worker, receives the image, and sends it over SPI to the FPGA. The FPGA verifies the image, prepares the CNN input, classifies it, and updates the LCD. The prediction returns to the browser through the ESP32 and Worker.

We chose the hosted relay so the phone and ESP32 can be on separate networks without a connector computer near the ESP32. Cloudflare can serve the app on its provided `workers.dev` hostname or on `verysafedomain.dev`. The phone opens the HTTPS root page and the ESP32 connects to `wss://verysafedomain.dev/api/device` when using the custom domain. Git-connected production deployments use the uploader submodule's `prod` branch when configured as the production branch.

Direct HTTP still serves the ESP32-hosted build on its Wi-Fi network or access point. It is the shortest path when the client can reach the board directly. Cloudflare Tunnel can expose that same HTTP path if a connector can reach the ESP32. We considered WebRTC to remove the relay from the data path where a peer connection succeeds. That remains an experiment because the current Arduino firmware uses ESP-IDF 4.4 and the Espressif peer demo targets a newer toolchain.

## Camera controls and compression

- **Picture mode** offers an in-page camera preview with a shutter button and a separate upload picker. Native file input capture opened the picker on the tested device, so the new flow requests the camera with `getUserMedia()`. It requires HTTPS or localhost. Captured stills go through the existing crop editor, and closing or capturing releases the camera.
- **Video mode** keeps its local preview visible if the ESP32 is offline or busy. The visitor can retry the relay connection while keeping the preview open.
- Both modes default to JPEG at 95% quality, with a 1–100% slider and an option to disable compression. Pictures can use raw RGB565 or RGB888. Raw video uses RGB565 at 200 KiB per frame. JPEG reduces the bytes sent over the network and SPI while adding browser encoding and FPGA decoding work.

## Sessions and timing

Public visitors can request a stream without a browser access key. The ESP32 still authenticates with its own Worker secret and grants one hosted session at a time. The relay releases the slot on stop, disconnect, reconnect, or the 15-minute limit. The browser also stops the camera at the limit. A power loss frees the slot once the relay sees the disconnect or the ESP32 reconnects.

Wi-Fi credentials, Worker URL, device token, and root CA live in the same Git-ignored `secrets.h`. Cloud mode is explicit. During Feather V2 bring-up, local Wi-Fi and SPI initialized successfully while the WebSocket upgrade returned 403. Checking the HTTP response identified the Worker runtime `DEVICE_TOKEN` as the authentication issue.

The page reports JPEG encoding, upload, SPI payload transfer, FPGA preparation, CNN input loading and inference, response, and total time to prediction or error as available. Hosted one-way network times are estimates based on separate clocks. Some FPGA stages overlap transfer, so their durations do not add up to the browser total. Photo LCD completion arrives separately, and failed FPGA deliveries keep the measurements gathered before the error. Video reports the LCD completion rate because queued preview frames can be replaced.

## Merge and buffering decisions

The final-project merge is pending. The pre-merge uploader uses SPI command `0x03` for JPEG and incoming main uses command `0x02` with selector `0x4A` for the hardware decoder. The recommended direction is to standardize on the incoming JPEG format if the ESP32 and FPGA are upgraded together. Keep a compatibility handler for `0x03` if already-flashed boards must keep working. The merged receiver needs to recognize the live label `0xFF` on the hardware JPEG path and preserve classification, LCD, and timing behavior.

The recommended buffering design shares receive, decode, classify, and display code and reuses the FPGA's two frame buffers. Accepted photos stay in order and wait or return busy when the queue fills. Video may replace an undisplayed frame to keep the preview current. Move the photo hold out of the receive task so a new image can be processed while the previous result remains visible. Keep one upload awaiting a prediction at a time on the ESP32 and relay. Correlate LCD updates by image ID so a subsequent upload cannot discard an earlier completion. This is a proposal and has not been implemented.

Before merging, reconcile the uploader histories and retain the hosted WebSocket, multipart HTTP, and incoming direct HTTP paths. Publish the uploader commit before updating the parent repo's submodule pointer. Resolve the conflict markers in the [MicroBlaze receiver](../sw/apps/test_mbwb_esp_image_freertos.c), align the Vivado sources, bitstream, and Vitis platform, and separate regenerated files from authored changes. Verify both ESP32 targets, the `ddr2_test` and software CNN apps, and raw and JPEG photo and video paths on matching hardware.

The camera capture and JPEG defaults passed 22 desktop and mobile browser tests with a simulated camera, and the hosted frontend built successfully. Those checks do not verify the pending FPGA merge or end-to-end operation on the physical board.
