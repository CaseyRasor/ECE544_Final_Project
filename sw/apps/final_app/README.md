# final_application: FreeRTOS, 8 tasks

The demo program: everything the system does, in one FreeRTOS application. It is the Vitis component `final_application`, and the app stored in the QSPI flash.

- **SW15 down, Wi-Fi mode.** Photos and live browser video come from the ESP32 web uploader, either from its local page or through the Cloudflare relay. They are shown on the LCD and classified by the CNN.
- **SW15 up, camera mode.** The OV5640 camera on Pmods JA/JB gives a live view with continuous classification. BTNC captures and classifies a shot, BTNL/BTNR zoom, and the frames can stream to the website.

The switch map and the controls are in the root `README.md` under *Switches and controls*. The switch bits are defined in `app_config.h`.

## How it is organised

**Each peripheral or job has one task, in its own file.**

- **Hardware events arrive as interrupts.** Each one is handed to its task through a FreeRTOS semaphore, queue or task notification.
- **Tasks talk to each other only through queues and notifications.** No task reaches into another task's work.
- **Shared hardware is protected by mutexes.** The LCD and CNN pipeline, the ESP32 send FIFO, the 7-segment display and the console each have one.

Every task, queue, semaphore and mutex is created in `app_main.c` before the scheduler starts. The header comment there is a diagram of who talks to whom.

## The 8 tasks

Each task's priority, stack size and name are in `app_config.h`.

| Task | File | Priority | Wakes on | Owns / does |
|---|---|---|---|---|
| **BoardIo** | `boardio_task.c` | idle+4 | **Board I/O interrupt** (binary semaphore), or 50 ms as a safety net | The switches, buttons, LEDs, RGB LED and 7-segment display. Debounces buttons (200 ms lockout) and puts presses on `gButtonQueue`. On any press or switch change it notifies the Camera task. |
| **Cnn** | `cnn_task.c` | idle+3 | A request on `gCnnRequestQueue`; the **CNN interrupt** (task notification) | The hardware CNN accelerator. Runs it for whoever asked and returns the class, scores, cycles and timing on `gCnnResultQueue`. Results carry the request's id, so a stale result is never taken for a new one. |
| **Console** | `console_task.c` | idle+3 | Every 10 ms | The USB-UART receive side: the board-test commands `@sw`, `@btn`, `@state` and `@tasks`. |
| **Watchdog** | `watchdog_task.c` | idle+3 | Every 100 ms (checks once a second) | Camera health: PCLK running, 320×320 frames, frames reaching the LCD. If the LCD freezes it asks for a live-view restart. If the camera is bad for 2 s in a row it asks for a sensor reset, sent on `gCameraRequestQueue`. It never touches the camera itself. |
| **Link** | `link_task.c` (+ `link_photo.c`, `link_video.c`) | idle+2 | **ESP32 mailbox interrupt** (`gMailboxQueue`), or 10 ms for text and error checks | The ESP32 SPI link: receives photos (RGB or JPEG) and browser video, sends replies, and forwards stream keep-alives to the Stream task. |
| **Camera** | `camera_task.c` (+ `camera_live.c`) | idle+2 | Notifications from BoardIo and the watchdog, or each tick | The OV5640 and camera mode: enter and leave (SW15), live view, live classification, BTNC capture, zoom, the SW4 CNN view, the SW13 LCD speed, and the watchdog's restart or reset requests. |
| **Stream** | `stream_task.c` | idle+2 | Notification, or each tick | Sends camera frames to the website viewers, as raw RGB565 or hardware JPEG. Also handles the viewer count and the RGB LED status. |
| **Display** | `display_task.c` | idle+2 | The `video_display` frame queue | Draws queued frames on the LCD (browser video, CNN-view pictures), so the task producing a frame never waits for the LCD. |

**Why these priorities.**
- The idle+3 and idle+4 tasks sleep almost all the time and run for microseconds when woken. Their higher priority means a button press, a CNN completion or a console command is handled at once, even while a photo is being received.
- The idle+2 tasks do the heavy, long-running work. They share the CPU through time slicing (100 Hz tick) and `taskYIELD()`.

## Interrupts

Each handler follows the pattern of the course's `mbc_wb_freertos_demo.c`: read the cause, clear it, hand off with a FromISR call, request a context switch, and return. None of them does any processing.

| Source | ID | Handler | Hands off to |
|---|---|---|---|
| Board I/O (buttons + switches) | 2 | `BoardIoIntrHandler` | `xSemaphoreGiveFromISR(gBoardIoSemaphore)` → BoardIo task |
| ESP32 SPI mailbox | 5 | `LinkIntrHandler` | `xQueueSendFromISR(gMailboxQueue, mailbox word)` → Link task |
| CNN done / error | 6 | `CnnIntrHandler` | `vTaskNotifyGiveFromISR(gCnnTask)` → Cnn task |

The 50 ms and 10 ms timeouts are only a safety net: the board inputs and the mailbox are still seen if an interrupt is ever lost.

## Shared resources (mutexes)

| Mutex | Protects | Who takes it |
|---|---|---|
| `gPipelineMutex` | The image path: LCD image area, downscaler, CNN input | Link, for each photo or video frame. Camera, for the whole time camera mode is on; this is how Wi-Fi images are refused in camera mode. |
| `gStreamMutex` (recursive) | ESP32 TX FIFO and the stream buffers | Stream, Link (replies), Camera (raw frame capture) |
| `gSsegMutex` | 7-segment display | Anyone writing digits |
| `gConsoleMutex` (recursive) | Console output | `Console_Printf`, plus `Console_Lock` / `Console_Unlock` around multi-line reports so lines from different tasks never interleave |

## The files

There are 14 `.c` files: one per task, a few helper files named after the task that runs them, and shared code. Each file's header comment describes it in detail.

**Start-up and shared code**

| File | What it is |
|---|---|
| `app_main.c` | `main()`. Prints the start-up report and checks every peripheral (LCD, CNN ID, ESP32 link, JPEG decoder, 7-segment, camera). Then it creates all the queues, semaphores and mutexes, creates the 8 tasks from a table, and starts the scheduler. |
| `app.h` | The one shared header: every cross-file declaration, grouped by the file that owns it. Read it to see each file's public interface. |
| `app_config.h` | All the constants: the task table (names, stacks, priorities), queue lengths, the switch and button map, LCD layout, the ESP32 protocol, and camera and stream timing. |
| `app_util.c` | Small helpers every task uses: building text without `printf` (`Str`), the hardware stopwatch, CRC-32, the thread-safe `Console_Printf`, and caches on/off with the per-task fix for SW3. |
| `app_result.c` | Shows a classification: the LCD verdict and scores, the console timing breakdown, the 7-segment times. Also runs the software CNN when SW0 is up. Used by both Wi-Fi photos and camera shots. |

**Tasks** (`<name>_task.c`: the task, its ISR if it has one, and its public API)

| File | What it is |
|---|---|
| `boardio_task.c` | **BoardIo task + ISR.** Switches, buttons, LEDs, RGB LED and 7-segment. The rest of the app reads inputs only through `BoardIo_Switches()` / `BoardIo_TakeButtons()`, so the console's `@sw` / `@btn` overrides work everywhere. |
| `cnn_task.c` | **Cnn task + ISR.** `Cnn_Start` / `Cnn_Wait` / `Cnn_Abort` are the only way to use the accelerator. Also the helpers that downscale an image to the CNN's 128×128 input. |
| `console_task.c` | **Console task.** The board-test command interpreter. |
| `watchdog_task.c` | **Watchdog task.** The once-a-second camera health check. `Watchdog_Arm()` gives each live-view (re)start a generation number, so a stale request (for example one measured during a zoom) is ignored. |
| `link_task.c` | **Link task + mailbox ISR.** Decodes each mailbox command and dispatches it (photo, video, stream keep-alive, TX test). Also the reply and status functions and the "read exactly N bytes" helpers. |
| `camera_task.c` | **Camera task.** The camera-mode state machine (OFF → LIVE → RESULT), OV5640 setup and recovery, zoom, capture, the LCD speed switch, and acting on watchdog requests. |
| `stream_task.c` | **Stream task.** Website streaming: frame capture buffers, pacing each frame out through the TX FIFO, hardware JPEG control, viewer count and RGB LED status. |
| `display_task.c` | **Display task.** The frame buffers and every LCD drawing helper: top label, bottom result bar, score bars, "waiting" screen. |

**Task helpers** (`<owner>_<job>.c`: code split out of a large task, run only by that task)

| File | What it is |
|---|---|
| `link_photo.c` | Receiving a Wi-Fi photo: raw RGB565 / RGB888, or JPEG (hardware decoder, or the software decoder with SW2 up). The photo goes straight onto the LCD and into the CNN. Run by the Link task. |
| `link_video.c` | Receiving live browser video frames (JPEG, or raw with CRC) and queuing them for the Display task. Run by the Link task. |
| `camera_live.c` | Camera-mode helpers run by the Camera task: continuous live classification, the SW4 "what the CNN sees" view, and fps measurement. |

The application also uses `sw/apps/sw_cnn.c`, `sw_cnn_model.c` and `sw_jpeg.c` (the software CNN and JPEG decoder), `sw/apps/video_display.h`, and the MBWB drivers. `final_application/src/UserConfig.cmake` lists every source file.

## Three example flows

**You press BTNC in camera mode.**
1. The board I/O interrupt gives the semaphore, and the BoardIo task wakes.
2. BoardIo debounces the press, queues `BTN_C` and notifies the Camera task.
3. The Camera task captures the next frame to the LCD and the downscaler, then calls `Cnn_Start()`.
4. The Cnn task starts the accelerator. About 1 ms later the CNN interrupt notifies it, and it sends the result back.
5. The Camera task's `cnn_result()` draws the verdict and prints the timing.

**A photo arrives over Wi-Fi.**
1. The ESP32 writes the mailbox. The mailbox interrupt queues the word.
2. The Link task wakes and takes `gPipelineMutex`. It reads the photo through the SPI link, which also feeds the hardware downscaler.
3. The Link task asks the Cnn task for a result, shows it, and replies `TIMING` / `LCD` to the ESP32. Then it releases the mutex.

**The camera's LCD freezes.**
1. The Watchdog task sees too few frames reaching the LCD.
2. It sends a `RESTART_LIVE` request on `gCameraRequestQueue` and notifies the Camera task.
3. The Camera task checks the request's generation number. If the request is still current, it restarts the live view, which re-arms the watchdog.

## Testing

- **Host test.** In `sim/camera/app_test`, run `set APP=final_app`, then `run_app_test.bat`. This compiles these files and the real drivers for the PC, against a register model of the hardware. `sim_rtos.c` runs the 8 tasks with FreeRTOS scheduling rules, and the model raises the three interrupts. There are 6 scenarios: camera, stream, jstream, cnnview, nocamera, noperiph.
- **On the board.** Load over JTAG with `xsdb scripts/board_test/load_app.tcl`, then run `scripts/board_test/board_test.py` (27 tests). Typing `@tasks` on the console lists the tasks with their state, priority and unused stack.
