/* SPDX-License-Identifier: MIT */
#ifndef VIDEO_DISPLAY_H
#define VIDEO_DISPLAY_H

#include "queue.h"
#include "MBWB_LCD.h"

typedef struct {
    u16 *pixels;
    u8 cls, clock_divider;
    u32 queued_at;              /* optional: the producer's timestamp */
} DisplayFrame;

typedef struct {
    QueueHandle_t free_frames;
    QueueHandle_t pending;
    u32 count;                  /* frame buffers */
} VideoDisplay;

/* count frame buffers; up to `waiting` submitted frames queue for the
 * display task (count >= waiting + 2: one drawn, one being filled). */
static inline bool video_display_init_n(VideoDisplay *display, u16 *const *buffers, u32 count, u32 waiting)
{
    display->free_frames = xQueueCreate(count, sizeof(u16 *));
    display->pending = xQueueCreate(waiting, sizeof(DisplayFrame));
    display->count = count;
    if (!display->free_frames || !display->pending) return false;
    for (u32 i = 0; i < count; i++) xQueueSend(display->free_frames, &buffers[i], 0);
    return true;
}

static inline bool video_display_init(VideoDisplay *display, u16 *first, u16 *second)
{
    u16 *const buffers[2] = { first, second };
    return video_display_init_n(display, buffers, 2U, 1U);
}

/* Submitted frames not yet taken by the display task. */
static inline u32 video_display_waiting(VideoDisplay *display)
{
    return (u32)uxQueueMessagesWaiting(display->pending);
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

/* Until the display task is idle and every buffer is free. */
static inline void video_display_wait(VideoDisplay *display)
{
    u16 *held[8];
    const u32 n = display->count < 8U ? display->count : 8U;
    for (u32 i = 0; i < n; i++) held[i] = video_display_acquire(display, false);
    for (u32 i = 0; i < n; i++) video_display_release(display, held[i]);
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
