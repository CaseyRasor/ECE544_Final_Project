#ifndef MBWB_CNN_H
#define MBWB_CNN_H
#include "xil_types.h"
#include "xil_io.h"
#include "MBWB_HW.h"
enum {
    CNN_ID=0x00, CNN_COMMAND=0x04, CNN_STATUS=0x08, CNN_IRQ_ENABLE=0x0c,
    CNN_IRQ_STATUS=0x10, CNN_CLASS=0x14, CNN_CYCLES=0x18, CNN_ERROR=0x1c,
    CNN_PARAM_ADDR=0x30, CNN_PARAM_DATA=0x34, CNN_LOGITS=0x100, CNN_IMAGE=0x1000
};
#define CNN_ID_VALUE 0x434E4E34U  /* CNN4 */
#define CNN_CONSTANT_BYTES 219592U
#define CNN_INPUT_WIDTH 128U
#define CNN_INPUT_BYTES (CNN_INPUT_WIDTH * CNN_INPUT_WIDTH * 3U)
static inline u32 MBWB_CNN_Read(u32 offset) { return Xil_In32(MBWB_CNN_BASEADDR+offset); }
static inline void MBWB_CNN_Write(u32 offset,u32 value) { Xil_Out32(MBWB_CNN_BASEADDR+offset,value); }
/* Numeric words contain byte zero in bits 7:0; do not cast raw byte buffers. */
static inline u32 MBWB_CNN_Pack(const u8 *p) {
    return (u32)p[0] | ((u32)p[1]<<8) | ((u32)p[2]<<16) | ((u32)p[3]<<24);
}
#endif
