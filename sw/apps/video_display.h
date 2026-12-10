/* SPDX-License-Identifier: MIT */
/**
 * @file    video_display.h
 * @brief   Frame-buffer hand-off between a producer task and the LCD display task
 *
 * The final application decodes or captures frames in one FreeRTOS task (the
 * producer) and draws them on the ST7796S LCD in another (the display task), so
 * receiving frame N+1 overlaps with drawing frame N.  Ownership of each frame
 * buffer moves between the tasks through two FreeRTOS queues:
 *
 *     free_frames  (u16 * pointers)   buffers nobody is using
 *     pending      (DisplayFrame)     filled buffers waiting to be drawn
 *
 *   producer: acquire() a free buffer -> fill it -> submit() it to pending
 *   display:  receive from pending -> video_display_draw() -> release() it
 *
 * A buffer is therefore always owned by exactly one party, and no locking of
 * the pixel data itself is needed.  Everything is static inline so this header
 * can be included by the application without a separate .c file.
 */
#ifndef VIDEO_DISPLAY_H
#define VIDEO_DISPLAY_H

#include "queue.h"
#include "MBWB_LCD.h"

/* One frame submitted for display. */
typedef struct {
    u16 *pixels;                /* RGB565 frame buffer, row-major */
    u8 cls, clock_divider;      /* class to annotate; LCD SPI clock divider to use */
    u32 queued_at;              /* optional: the producer's timestamp */
} DisplayFrame;

/* The two queues that carry buffer ownership (see the file header). */
typedef struct {
    QueueHandle_t free_frames;
    QueueHandle_t pending;
    u32 count;                  /* frame buffers */
} VideoDisplay;

/* count frame buffers; up to `waiting` submitted frames queue for the
 * display task (count >= waiting + 2: one drawn, one being filled). */
/* Returns false if FreeRTOS could not allocate either queue. */
static inline bool video_display_init_n(VideoDisplay *display, u16 *const *buffers, u32 count, u32 waiting)
{
    display->free_frames = xQueueCreate(count, sizeof(u16 *));
    display->pending = xQueueCreate(waiting, sizeof(DisplayFrame));
    display->count = count;
    if (!display->free_frames || !display->pending) return false;
    /* Initially every buffer is free. */
    for (u32 i = 0; i < count; i++) xQueueSend(display->free_frames, &buffers[i], 0);
    return true;
}

/* Classic double buffering: two buffers, at most one frame waiting. */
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

/* Display task: give a buffer back once it has been drawn. */
static inline void video_display_release(VideoDisplay *display, u16 *pixels)
{
    xQueueSend(display->free_frames, &pixels, 0);
}

/* A producer can replace a pending frame, while the display task keeps
 * exclusive ownership of the frame it has already dequeued. */
/*
 * latest = true  : if a frame is still waiting to be drawn, take it back and
 *                  reuse its buffer (the old frame is dropped).  This keeps live
 *                  video current when the producer is faster than the LCD.
 * latest = false : always wait (forever) for a free buffer.
 */
static inline u16 *video_display_acquire(VideoDisplay *display, bool latest)
{
    DisplayFrame pending;
    u16 *pixels;
    if (latest && xQueueReceive(display->pending, &pending, 0) == pdPASS)
        return pending.pixels;
    xQueueReceive(display->free_frames, &pixels, portMAX_DELAY);
    return pixels;
}

/* Producer: queue a filled frame for the display task (blocks if full). */
static inline void video_display_submit(VideoDisplay *display, const DisplayFrame *job)
{
    xQueueSend(display->pending, job, portMAX_DELAY);
}

/* Until the display task is idle and every buffer is free. */
/*
 * Works by acquiring every buffer (which can only succeed once the display task
 * has released them all) and then releasing them again.  Used whenever the
 * application needs the LCD to itself (drawing text, switching modes, ...) so
 * no in-flight frame is drawn over what it is about to draw.
 */
static inline void video_display_wait(VideoDisplay *display)
{
    u16 *held[8];
    const u32 n = display->count < 8U ? display->count : 8U;
    for (u32 i = 0; i < n; i++) held[i] = video_display_acquire(display, false);
    for (u32 i = 0; i < n; i++) video_display_release(display, held[i]);
}

/*
 * Display task: draw one frame into the LCD window at (x, y) of the given size.
 * The LCD address window is set once, then the pixels are streamed row by row
 * into the LCD peripheral's FIFO.  taskYIELD() after each row lets the producer
 * task run while the hardware SPI engine drains the FIFO.  Returns only after
 * the last pixel has left the SPI engine.
 */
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
