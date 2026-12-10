/**
 * @file    MBWB_CNN.h
 * @brief   Header-only register interface to the MobileNet CNN accelerator
 *          (Verilog-MobileNet/rtl/wb_cnn.sv, Wishbone region 5).
 *
 * Usage (see final_application.c):
 *   1. Load the 128 x 128 RGB888 input image into the IMAGE window, as 32-bit
 *      words in ascending address order (or let the ESP32 link's / camera's
 *      hardware downscaler write it).  Any out-of-order write restarts the
 *      load, so START can only run on a complete image.
 *   2. Write COMMAND = 1 (START).  The weights are in ROM, nothing else needs
 *      loading.
 *   3. Wait for the DONE interrupt (IRQ_STATUS bit 0; bit 1 = ERROR), then read
 *      CLASS (0 bird, 1 cat, 2 dog, 3 horse), the four signed LOGITS and
 *      CYCLES (inference time in 150 MHz CNN clocks).
 *   4. Write the bits back to IRQ_STATUS to clear them (write-1-to-clear).
 *
 * COMMAND values (one per write): 1 START, 2 ABORT (also forgets a partly
 * loaded image), 4 MODEL_COMMIT (no-op: the model is built in).
 * ERROR codes: 1 bad address / alignment, 2 bad command, 3 busy, 4 no model,
 * 5 START with an IRQ pending or the image incomplete, 7 write to the ROM.
 */
#ifndef MBWB_CNN_H
#define MBWB_CNN_H
#include "xil_types.h"
#include "xil_io.h"
#include "MBWB_HW.h"

/* Register byte offsets from MBWB_CNN_BASEADDR. */
enum {
    CNN_ID=0x00,            /* RO  "CNN4" */
    CNN_COMMAND=0x04,       /* WO  1 START, 2 ABORT, 4 MODEL_COMMIT */
    CNN_STATUS=0x08,        /* RO  [0] BUSY [1] DONE [2] ERROR [3] MODEL_VALID */
    CNN_IRQ_ENABLE=0x0c,    /* RW  [0] DONE [1] ERROR */
    CNN_IRQ_STATUS=0x10,    /* RW1C sticky [0] DONE [1] ERROR */
    CNN_CLASS=0x14,         /* RO  argmax of the four scores (lowest index wins ties) */
    CNN_CYCLES=0x18,        /* RO  clock cycles of the last inference */
    CNN_ERROR=0x1c,         /* RO  error code (cleared with IRQ_STATUS bit 1) */
    CNN_PARAM_ADDR=0x30,    /* RW  byte offset into the weight ROM for readback */
    CNN_PARAM_DATA=0x34,    /* RO  ROM word at PARAM_ADDR, auto-incrementing */
    CNN_LOGITS=0x100,       /* RO  4 words: sign-extended int8 score per class */
    CNN_IMAGE=0x1000        /* RW  input image window, CNN_INPUT_BYTES long */
};
#define CNN_ID_VALUE 0x434E4E34U  /* CNN4 */
#define CNN_CONSTANT_BYTES 219592U    /* size of the built-in weight / bias ROM */
#define CNN_INPUT_WIDTH 128U
#define CNN_INPUT_BYTES (CNN_INPUT_WIDTH * CNN_INPUT_WIDTH * 3U)  /* 49,152 */

/* 32-bit register access at a byte offset from the CNN's base address. */
static inline u32 MBWB_CNN_Read(u32 offset) { return Xil_In32(MBWB_CNN_BASEADDR+offset); }
static inline void MBWB_CNN_Write(u32 offset,u32 value) { Xil_Out32(MBWB_CNN_BASEADDR+offset,value); }
/* Numeric words contain byte zero in bits 7:0; do not cast raw byte buffers. */
/* (Packs 4 consecutive image bytes into one IMAGE word explicitly, so the
 * result does not depend on buffer alignment.) */
static inline u32 MBWB_CNN_Pack(const u8 *p) {
    return (u32)p[0] | ((u32)p[1]<<8) | ((u32)p[2]<<16) | ((u32)p[3]<<24);
}
#endif
