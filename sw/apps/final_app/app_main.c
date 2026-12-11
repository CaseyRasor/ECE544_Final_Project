/**
 * @file    app_main.c
 * @brief   Start-up of the final application: peripheral checks, FreeRTOS
 *          objects and tasks.
 *
 * @author    Casey Rasor and Claude
 * @copyright Copyright (c) 2026 Casey Rasor
 * @license   MIT
 *
 * @date    10-Dec-2026
 * @version 1.0
 *
 * @detail
 * The final application has two modes:
 *   SW15 down  Wi-Fi: photos and live browser video from the ESP32 web
 *              uploader, shown on the LCD and classified by the CNN
 *   SW15 up    the OV5640 camera on Pmods JA/JB: live view with continuous
 *              classification, BTNC capture, zoom, stream to the website
 * README.md in this folder describes the tasks, the files and the switches.
 *
 * Synchronization summary (who talks to whom):
 *
 *   Board I/O ISR --gBoardIoSemaphore--> BoardIoTask
 *       BoardIoTask --gButtonQueue + notification--> CameraTask
 *   ESP32 link ISR (mailbox) --gMailboxQueue--> LinkTask
 *       LinkTask --Stream_KeepAlive + notification--> StreamTask
 *   CNN ISR --task notification--> CnnTask
 *       LinkTask / CameraTask --gCnnRequestQueue--> CnnTask --gCnnResultQueue--> requester
 *   LinkTask / CameraTask --video_display queue--> DisplayTask (frames to draw)
 *   WatchdogTask --gCameraRequestQueue + notification--> CameraTask
 *   ConsoleTask --> BoardIoTask paths ("@sw", "@btn")
 *
 *   gPipelineMutex   LCD image area + downscaler + CNN input: LinkTask per
 *                    photo / video frame, CameraTask for all of camera mode
 *   gStreamMutex     ESP32 TX FIFO + stream buffers: StreamTask, LinkTask
 *                    replies, CameraTask raw frames
 *   gSsegMutex       7-segment display
 *   gConsoleMutex    console lines
 */
/* SPDX-License-Identifier: MIT */

#include "app.h"
#include "MBWB_BIO.h"
#include "MBWB_CAM.h"
#include "MBWB_CNN.h"
#include "MBWB_ESPSPI.h"
#include "MBWB_HW.h"
#include "MBWB_LCD.h"
#include "MBWB_SSEG.h"
#include "xstatus.h"

/* -------------------------------------------------------------------------- */
/*  FreeRTOS objects (see app.h for what each one is for)                     */
/* -------------------------------------------------------------------------- */

TaskHandle_t gBoardIoTask, gCnnTask, gConsoleTask, gWatchdogTask;
TaskHandle_t gLinkTask, gCameraTask, gStreamTask, gDisplayTask;

SemaphoreHandle_t gBoardIoSemaphore;
QueueHandle_t     gMailboxQueue;
QueueHandle_t     gButtonQueue;
QueueHandle_t     gCnnRequestQueue;
QueueHandle_t     gCnnResultQueue;
QueueHandle_t     gCameraRequestQueue;
SemaphoreHandle_t gConsoleMutex;
SemaphoreHandle_t gSsegMutex;
SemaphoreHandle_t gStreamMutex;
SemaphoreHandle_t gPipelineMutex;

bool lcd_ok, cnn_ok, esp_ok, jpeg_ok, cam_periph_ok, jpg_hw;

/* -------------------------------------------------------------------------- */
/*  Start-up: find and set up every peripheral (before the scheduler)         */
/* -------------------------------------------------------------------------- */

/**
 * @brief Platform_Init()
 *
 * Finds and sets up every peripheral and prints the start-up report
 * (before the scheduler starts).
 */
static void Platform_Init(void)
{
    Console_Printf("\r\n=== final_application: Wi-Fi photos + browser video + OV5640 camera -> LCD + CNN ===\r\n");
#if defined(__OPTIMIZE__)
    Console_Printf("Build       optimized (-O1 or higher)");
#else
    Console_Printf("Build       -O0 (no optimization)");
#endif
#if defined(XPAR_MICROBLAZE_USE_DCACHE) && (XPAR_MICROBLAZE_USE_DCACHE != 0)
    Console_Printf(", caches on, 8 FreeRTOS tasks\r\n");
#else
    Console_Printf(", no caches, 8 FreeRTOS tasks\r\n");
#endif

    crc_init();
    (void)MBWB_BIO_initialize(MBWB_BIO_BASEADDR);

    lcd_ok = (MBWB_LCD_initialize(MBWB_LCD_BASEADDR) == XST_SUCCESS);
    Console_Printf("LCD         %s\r\n", lcd_ok ? "ok" : "not found - console only");
    if (lcd_ok) {
        MBWB_LCD_setRotation(LCD_ROTATION);
        MBWB_LCD_setClockDivider(LCD_CLKDIV);
    }
    lcd_waiting();

    /* CNN: its interrupt stays off until CnnTask installs the handler. */
    MBWB_CNN_Write(CNN_IRQ_ENABLE, 0U);
    MBWB_CNN_Write(CNN_IRQ_STATUS, 3U);
    const u32 id = MBWB_CNN_Read(CNN_ID);
    cnn_ok = id == CNN_ID_VALUE;
    Console_Printf("CNN         ID 0x%08x %s\r\n", (unsigned)id, cnn_ok ? "ok" : "MISSING");
    if (!cnn_ok && lcd_ok) lcd_box(0, 280, LCD_W, 24, "CNN not found - display only", LCD_BAD, 1U);

    esp_ok = MBWB_ESPSPI_initialize(MBWB_ESPSPI_BASEADDR) == XST_SUCCESS;
    if (!esp_ok) {
        Console_Printf("ESP32 link  not found - check the bitstream\r\n");
        if (lcd_ok) lcd_box(0, 304, LCD_W, 24, "ESP32 link not found", LCD_BAD, 1U);
    } else {
        MBWB_ESPSPI_flushRx();
        MBWB_ESPSPI_flushTx();
        MBWB_ESPSPI_clearErrors(MBWB_ESPSPI_ERR_ALL);
        MBWB_ESPSPI_setAttentionAuto(true);     /* ATTN while TX data waits */
        jpeg_ok = MBWB_ESPSPI_jpegAvailable();
        MBWB_ESPSPI_jpegStop();
        if (jpeg_ok) link_caps |= STATUS_JPEG | STATUS_JPEG_VIDEO;
        Console_Printf("JPEG        %s\r\n", jpeg_ok ? "hardware decoder present" : "no decoder in this bitstream");
        set_link_status(STATUS_IDLE);
    }
    stopwatch_init();
    (void)MBWB_SSEG_initialize(MBWB_SSEG_BASEADDR);
    sseg_ready();

    /* Camera peripheral: camera held in reset, XCLK off until camera mode. */
    cam_periph_ok = MBWB_CAM_initialize(MBWB_CAM_BASEADDR) == XST_SUCCESS;
    jpg_hw = cam_periph_ok && MBWB_CAM_jpegAvailable();
    Console_Printf("Camera      %s\r\n", cam_periph_ok ? "peripheral ok (SW15 up: camera mode)"
                                                       : "no camera peripheral in this bitstream");
}

/* -------------------------------------------------------------------------- */
/*  FreeRTOS objects and tasks                                                */
/* -------------------------------------------------------------------------- */

/**
 * @brief CreateRtosObjects()
 *
 * Creates every queue, semaphore and mutex.
 *
 * @return false if the heap runs out
 */
static bool CreateRtosObjects(void)
{
    gBoardIoSemaphore   = xSemaphoreCreateBinary();
    gMailboxQueue       = xQueueCreate(MAILBOX_QUEUE_LENGTH, sizeof(u32));
    gButtonQueue        = xQueueCreate(BUTTON_QUEUE_LENGTH, sizeof(u8));
    gCnnRequestQueue    = xQueueCreate(1U, sizeof(CnnRequest));
    gCnnResultQueue     = xQueueCreate(2U, sizeof(CnnResult));
    gCameraRequestQueue = xQueueCreate(CAMERA_REQUEST_LENGTH, sizeof(CamRequest));
    gConsoleMutex       = xSemaphoreCreateRecursiveMutex();
    gSsegMutex          = xSemaphoreCreateMutex();
    gStreamMutex        = xSemaphoreCreateRecursiveMutex();
    gPipelineMutex      = xSemaphoreCreateMutex();
    return gBoardIoSemaphore != NULL && gMailboxQueue != NULL && gButtonQueue != NULL &&
           gCnnRequestQueue != NULL && gCnnResultQueue != NULL && gCameraRequestQueue != NULL &&
           gConsoleMutex != NULL && gSsegMutex != NULL && gStreamMutex != NULL && gPipelineMutex != NULL;
}

typedef struct {
    TaskFunction_t fn;
    const char    *name;
    uint32_t       stack;
    UBaseType_t    priority;
    TaskHandle_t  *handle;
} TaskEntry;

static const TaskEntry gTasks[] = {
    { BoardIoTask,  BOARDIO_TASK_NAME,  BOARDIO_STACK_SIZE,  BOARDIO_PRIORITY,  &gBoardIoTask  },
    { CnnTask,      CNN_TASK_NAME,      CNN_STACK_SIZE,      CNN_PRIORITY,      &gCnnTask      },
    { ConsoleTask,  CONSOLE_TASK_NAME,  CONSOLE_STACK_SIZE,  CONSOLE_PRIORITY,  &gConsoleTask  },
    { WatchdogTask, WATCHDOG_TASK_NAME, WATCHDOG_STACK_SIZE, WATCHDOG_PRIORITY, &gWatchdogTask },
    { DisplayTask,  DISPLAY_TASK_NAME,  DISPLAY_STACK_SIZE,  DISPLAY_PRIORITY,  &gDisplayTask  },
    { CameraTask,   CAMERA_TASK_NAME,   CAMERA_STACK_SIZE,   CAMERA_PRIORITY,   &gCameraTask   },
    { StreamTask,   STREAM_TASK_NAME,   STREAM_STACK_SIZE,   STREAM_PRIORITY,   &gStreamTask   },
    { LinkTask,     LINK_TASK_NAME,     LINK_STACK_SIZE,     LINK_PRIORITY,     &gLinkTask     },
};

/***** main() - checks the peripherals, creates the FreeRTOS objects and tasks, starts the scheduler *****/
int main(void)
{
    caches_enable();

    u16 *const buffers[DISPLAY_FRAMES] = { frames[0], frames[1], frames[2], frames[3] };
    if (!video_display_init_n(&video_display, buffers, DISPLAY_FRAMES, DISPLAY_WAITING) ||
        !CreateRtosObjects()) {
        Console_Printf("FreeRTOS    out of heap creating the queues\r\n");
        return 1;
    }
    Platform_Init();

    for (u32 i = 0; i < sizeof(gTasks) / sizeof(gTasks[0]); i++) {
        const TaskEntry *t = &gTasks[i];
        if (xTaskCreate(t->fn, t->name, t->stack, NULL, t->priority, t->handle) != pdPASS) {
            Console_Printf("FreeRTOS    cannot create task %s (out of heap)\r\n", t->name);
            return 1;
        }
    }
    vTaskStartScheduler();
    return 2;
}
