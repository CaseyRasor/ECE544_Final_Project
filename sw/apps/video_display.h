/* SPDX-License-Identifier: MIT */
#ifndef VIDEO_DISPLAY_H
#define VIDEO_DISPLAY_H

#include "queue.h"
#include "MBWB_LCD.h"

typedef struct {
    u16 *pixels;
    u8 cls, clock_divider;
} DisplayFrame;

typedef struct {
    QueueHandle_t free_frames;
    QueueHandle_t pending;
} VideoDisplay;

static inline bool video_display_init(VideoDisplay *display, u16 *first, u16 *second)
{
    display->free_frames = xQueueCreate(2, sizeof(u16 *));
    display->pending = xQueueCreate(1, sizeof(DisplayFrame));
    if (!display->free_frames || !display->pending) return false;
    xQueueSend(display->free_frames, &first, 0);
    xQueueSend(display->free_frames, &second, 0);
    return true;
}

static inline void video_display_release(VideoDisplay *display, u16 *pixels)
{
    xQueueSend(display->free_frames, &pixels, 0);
}

/* A producer can replace a pending frame, while the display task keeps
 * exclusive ownership of the frame it has already dequeued. */
static inline u16 *video_display_acquire(VideoDisplay *display, bool latest)
{
    DisplayFrame pending;
    u16 *pixels;
    if (latest && xQueueReceive(display->pending, &pending, 0) == pdPASS)
        return pending.pixels;
    xQueueReceive(display->free_frames, &pixels, portMAX_DELAY);
    return pixels;
}

static inline void video_display_submit(VideoDisplay *display, const DisplayFrame *job)
{
    xQueueSend(display->pending, job, portMAX_DELAY);
}

static inline void video_display_wait(VideoDisplay *display)
{
    u16 *first = video_display_acquire(display, false);
    u16 *second = video_display_acquire(display, false);
    video_display_release(display, first);
    video_display_release(display, second);
}

static inline void video_display_draw(const DisplayFrame *job, u32 x, u32 y, u32 width, u32 height)
{
    MBWB_LCD_setClockDivider(job->clock_divider);
    MBWB_LCD_setWindow(x, y, x + width - 1U, y + height - 1U);
    for (u32 row = 0; row < height; row++) {
        MBWB_LCD_writePixels(job->pixels + row * width, width);
        taskYIELD();
    }
    MBWB_LCD_waitIdle();
}

#endif
