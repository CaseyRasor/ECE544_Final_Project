/**
 * @file    MBWB_HW.h
 * @brief   Hardware definitions for the MBWB SoC driver library.
 *
 * @author Roy Kravitz (roy.kravitz@pdx.edu) and ChatGPT
 * @copyright Copyright (c) 2026 Roy Kravitz
 * @license MIT
 *
 * @date    16-Jul-2026
 * @version 1.0
 *
 * @detail
 * This header file defines the memory map for the MicroBlaze/Wishbone (MBWB)
 * embedded-system platform. It contains:
 *   - The AXI-Lite-to-Wishbone MMIO aperture
 *   - Wishbone peripheral base addresses
 *   - Common Wishbone register indices
 *   - Peripheral-specific MMIO register maps
 *   - Custom Wishbone interrupt-controller input assignments
 *
 * The Wishbone subsystem occupies a 512-Kbyte MMIO aperture beginning at the
 * base address exported by the AXI-Lite-to-Wishbone bridge. Address bits
 * [18:16] select one of eight 64-Kbyte Wishbone peripheral regions:
 *   - Region 0: Board I/O
 *   - Region 1: Seven-segment display
 *   - Region 2: Error peripheral
 *   - Region 3: ST7796S SPI TFT LCD (replaces the VGA text display)
 *   - Region 4: ESP32 link - SPI (wb_esp_spi, MBWB_ESPSPI_*) in this build;
 *               the UART version (wb_esp, MBWB_ESP_*) uses the same region
 *   - Region 5: MobileNet CNN (wb_cnn, MBWB_CNN.h)
 *   - Region 6: OV5640 camera (wb_camera, MBWB_CAM_*)
 *   - Region 7: unused (answered by the error peripheral)
 * Each peripheral occupies one 64 KB MMIO region.
 *
 * All MBWB peripherals use 32-bit registers with:
 *
 *      register_address = peripheral_base + (register_index << 2)
 *
 */
/* SPDX-License-Identifier: MIT */

#ifndef MBWB_HW_H
#define MBWB_HW_H

#include "xparameters.h"
#include "xil_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------- */
/*  AXI-Lite-to-Wishbone MMIO aperture                                        */
/* -------------------------------------------------------------------------- */

#define MBWB_MMIO_BASEADDR       XPAR_AXLITE2WBSP_0_BASEADDR
#define MBWB_MMIO_HIGHADDR       XPAR_AXLITE2WBSP_0_HIGHADDR
#define MBWB_MMIO_SIZE           0x00080000U

/* -------------------------------------------------------------------------- */
/*  Wishbone peripheral regions                                               */
/* -------------------------------------------------------------------------- */

#define MBWB_BIO_BASEADDR        (MBWB_MMIO_BASEADDR + 0x00000000U)
#define MBWB_SSEG_BASEADDR       (MBWB_MMIO_BASEADDR + 0x00010000U)
#define MBWB_ERR_BASEADDR        (MBWB_MMIO_BASEADDR + 0x00020000U)
#define MBWB_LCD_BASEADDR        (MBWB_MMIO_BASEADDR + 0x00030000U)
#define MBWB_ESP_BASEADDR        (MBWB_MMIO_BASEADDR + 0x00040000U)
#define MBWB_CNN_BASEADDR        (MBWB_MMIO_BASEADDR + 0x00050000U)
#define MBWB_CAM_BASEADDR        (MBWB_MMIO_BASEADDR + 0x00060000U)

#define MBWB_PERIPHERAL_REGION_SIZE  0x00010000U

/* -------------------------------------------------------------------------- */
/*  Common Wishbone register indices                                          */
/* -------------------------------------------------------------------------- */

#define MBWB_REG0   0x00U
#define MBWB_REG1   0x01U
#define MBWB_REG2   0x02U
#define MBWB_REG3   0x03U
#define MBWB_REG4   0x04U
#define MBWB_REG5   0x05U
#define MBWB_REG6   0x06U
#define MBWB_REG7   0x07U
#define MBWB_REG8   0x08U
#define MBWB_REG9   0x09U
#define MBWB_REG10  0x0AU
#define MBWB_REG11  0x0BU
#define MBWB_REG12  0x0CU
#define MBWB_REG13  0x0DU
#define MBWB_REG14  0x0EU
#define MBWB_REG15  0x0FU
#define MBWB_REG16  0x10U
#define MBWB_REG17  0x11U
#define MBWB_REG18  0x12U
#define MBWB_REG19  0x13U
#define MBWB_REG20  0x14U
#define MBWB_REG21  0x15U
#define MBWB_REG22  0x16U
#define MBWB_REG23  0x17U

#define MBWB_REG_OFFSET(RegIndex)    ((u32)(RegIndex) << 2U)

/* -------------------------------------------------------------------------- */
/*  Board I/O peripheral register map                                         */
/* -------------------------------------------------------------------------- */

#define MBWB_BIO_BOARD_IN_REG         MBWB_REG0  // byte offset 0x00
#define MBWB_BIO_LEDS_REG             MBWB_REG1  // byte offset 0x04 
#define MBWB_BIO_IRQ_ENABLE_REG       MBWB_REG2  // byte offset 0x08 
#define MBWB_BIO_IRQ_STATUS_REG       MBWB_REG3  // byte offset 0x0C 
#define MBWB_BIO_BOARD_ID_REG         MBWB_REG4  // byte offset 0x10
#define MBWB_BIO_BOARD_CONFIG_REG     MBWB_REG5  // byte offset 0x14

#define MBWB_BIO_RGB_CONTROL_BASE_REG MBWB_REG8  // byte offset 0x20
#define MBWB_BIO_RGB_COUNT_BASE_REG   MBWB_REG16 // byte offset 0x40

#define MBWB_BIO_RGB_CONTROL_REG(Index) \
    (MBWB_BIO_RGB_CONTROL_BASE_REG + (u32)(Index))

#define MBWB_BIO_RGB_COUNT_REG(Index) \
    (MBWB_BIO_RGB_COUNT_BASE_REG + (u32)(Index))

/* RGB LED control-register fields. */
#define MBWB_BIO_RGB_ENABLE_MASK     0x80000000U
#define MBWB_BIO_RGB_RED_SHIFT       16U
#define MBWB_BIO_RGB_GREEN_SHIFT     8U
#define MBWB_BIO_RGB_BLUE_SHIFT      0U
#define MBWB_BIO_RGB_COMPONENT_MASK  0x000000FFU

/* -------------------------------------------------------------------------- */
/*  Seven-segment display peripheral register map                             */
/* -------------------------------------------------------------------------- */

#define MBWB_SSEG_ENABLES_REG        MBWB_REG0
#define MBWB_SSEG_DIGITS_LO_REG      MBWB_REG1
#define MBWB_SSEG_DIGITS_HI_REG      MBWB_REG2
#define MBWB_SSEG_RESERVED_REG       MBWB_REG3

/* -------------------------------------------------------------------------- */
/*  Error peripheral register map                                             */
/* -------------------------------------------------------------------------- */

#define MBWB_ERR_REG0                MBWB_REG0
#define MBWB_ERR_REG1                MBWB_REG1
#define MBWB_ERR_REG2                MBWB_REG2
#define MBWB_ERR_REG3                MBWB_REG3

/* -------------------------------------------------------------------------- */
/*  ST7796S SPI LCD peripheral register map (wb_lcd.sv)                       */
/* -------------------------------------------------------------------------- */

#define MBWB_LCD_CTRL_REG            MBWB_REG0  // byte offset 0x00  RW
#define MBWB_LCD_STATUS_REG          MBWB_REG1  // byte offset 0x04  RO
#define MBWB_LCD_CLKDIV_REG          MBWB_REG2  // byte offset 0x08  RW
#define MBWB_LCD_FILLCNT_REG         MBWB_REG3  // byte offset 0x0C  RW
#define MBWB_LCD_CMD_REG             MBWB_REG4  // byte offset 0x10  WO
#define MBWB_LCD_DATA8_REG           MBWB_REG5  // byte offset 0x14  WO
#define MBWB_LCD_DATA16_REG          MBWB_REG6  // byte offset 0x18  WO
#define MBWB_LCD_FILL_REG            MBWB_REG7  // byte offset 0x1C  WO
#define MBWB_LCD_ID_REG              MBWB_REG8  // byte offset 0x20  RO
#define MBWB_LCD_FIFOSZ_REG          MBWB_REG9  // byte offset 0x24  RO

/* LCD_CTRL fields */
#define MBWB_LCD_CTRL_RST_MASK       0x00000001U  // 1 = panel held in reset
#define MBWB_LCD_CTRL_BL_MASK        0x00000002U  // 1 = backlight on
#define MBWB_LCD_CTRL_IRQ_EN_MASK    0x00000004U  // 1 = IRQ while interface idle
#define MBWB_LCD_CTRL_FLUSH_MASK     0x00000008U  // write 1: empty FIFO, abort transfer

/* LCD_STATUS fields */
#define MBWB_LCD_STATUS_BUSY_MASK    0x00000001U
#define MBWB_LCD_STATUS_FULL_MASK    0x00000002U
#define MBWB_LCD_STATUS_EMPTY_MASK   0x00000004U
#define MBWB_LCD_STATUS_IRQ_MASK     0x00000008U
#define MBWB_LCD_STATUS_LEVEL_SHIFT  16U
#define MBWB_LCD_STATUS_LEVEL_MASK   0x03FF0000U

#define MBWB_LCD_CLKDIV_MASK         0x000000FFU
#define MBWB_LCD_FILLCNT_MASK        0x0003FFFFU
#define MBWB_LCD_ID_VALUE            0x37373936U  // "7796"

/* -------------------------------------------------------------------------- */
/*  ESP32 UART link peripheral register map (wb_esp.sv)                       */
/* -------------------------------------------------------------------------- */

#define MBWB_ESP_CTRL_REG            MBWB_REG0   // byte offset 0x00  RW
#define MBWB_ESP_STATUS_REG          MBWB_REG1   // byte offset 0x04  RO + W1C error bits
#define MBWB_ESP_BAUDDIV_REG         MBWB_REG2   // byte offset 0x08  RW
#define MBWB_ESP_LEVEL_REG           MBWB_REG3   // byte offset 0x0C  RO
#define MBWB_ESP_RXTHRESH_REG        MBWB_REG4   // byte offset 0x10  RW
#define MBWB_ESP_RXTIMEOUT_REG       MBWB_REG5   // byte offset 0x14  RW
#define MBWB_ESP_TXTHRESH_REG        MBWB_REG6   // byte offset 0x18  RW
#define MBWB_ESP_TXDATA_REG          MBWB_REG8   // byte offset 0x20  WO
#define MBWB_ESP_TXDATA32_REG        MBWB_REG9   // byte offset 0x24  WO
#define MBWB_ESP_RXDATA_REG          MBWB_REG10  // byte offset 0x28  RO (pops)
#define MBWB_ESP_RXDATA32_REG        MBWB_REG11  // byte offset 0x2C  RO (pops)
#define MBWB_ESP_ID_REG              MBWB_REG12  // byte offset 0x30  RO
#define MBWB_ESP_FIFOSZ_REG          MBWB_REG13  // byte offset 0x34  RO

/* ESP_CTRL fields */
#define MBWB_ESP_CTRL_RX_IRQ_EN_MASK   0x00000001U
#define MBWB_ESP_CTRL_TX_IRQ_EN_MASK   0x00000002U
#define MBWB_ESP_CTRL_FLOW_EN_MASK     0x00000004U  // RTS/CTS flow control
#define MBWB_ESP_CTRL_LOOPBACK_MASK    0x00000008U  // internal TX -> RX
#define MBWB_ESP_CTRL_RX_FLUSH_MASK    0x00000010U  // write 1: empty RX FIFO
#define MBWB_ESP_CTRL_TX_FLUSH_MASK    0x00000020U  // write 1: empty TX FIFO

/* ESP_STATUS fields */
#define MBWB_ESP_STATUS_RX_AVAIL_MASK   0x00000001U
#define MBWB_ESP_STATUS_RX_FULL_MASK    0x00000002U
#define MBWB_ESP_STATUS_TX_EMPTY_MASK   0x00000004U
#define MBWB_ESP_STATUS_TX_FULL_MASK    0x00000008U
#define MBWB_ESP_STATUS_TX_IDLE_MASK    0x00000010U  // TX FIFO empty, nothing on the wire
#define MBWB_ESP_STATUS_RX_BUSY_MASK    0x00000020U
#define MBWB_ESP_STATUS_RX_TIMEOUT_MASK 0x00000040U
#define MBWB_ESP_STATUS_IRQ_MASK        0x00000080U
#define MBWB_ESP_STATUS_RX_IRQ_MASK     0x00000100U
#define MBWB_ESP_STATUS_TX_IRQ_MASK     0x00000200U
#define MBWB_ESP_STATUS_OVERRUN_MASK    0x00010000U  // W1C
#define MBWB_ESP_STATUS_FRAME_ERR_MASK  0x00020000U  // W1C
#define MBWB_ESP_STATUS_UNDERRUN_MASK   0x00040000U  // W1C
#define MBWB_ESP_STATUS_ERROR_MASK      0x00070000U
#define MBWB_ESP_STATUS_CTS_MASK        0x01000000U  // 1 = ESP32 ready to receive
#define MBWB_ESP_STATUS_RTS_MASK        0x02000000U  // 1 = FPGA ready to receive

/* ESP_LEVEL / ESP_FIFOSZ fields */
#define MBWB_ESP_RX_FIELD_MASK       0x0000FFFFU
#define MBWB_ESP_TX_FIELD_SHIFT      16U

#define MBWB_ESP_RXDATA_EMPTY_MASK   0x80000000U  // ESP_RXDATA: FIFO was empty
#define MBWB_ESP_BAUDDIV_MIN         8U
#define MBWB_ESP_BAUDDIV_MAX         0xFFFFU
#define MBWB_ESP_ID_VALUE            0x45533332U  // "ES32"

/* -------------------------------------------------------------------------- */
/*  ESP32 SPI link peripheral register map (wb_esp_spi.sv)                    */
/* -------------------------------------------------------------------------- */

/*
 * Same region (and same FIFO data registers) as the UART version above; only
 * one of the two is built into the hardware at a time.  Check the ID register
 * to tell them apart.
 */
#define MBWB_ESPSPI_BASEADDR            MBWB_ESP_BASEADDR

#define MBWB_ESPSPI_CTRL_REG            MBWB_REG0   // byte offset 0x00  RW
#define MBWB_ESPSPI_STATUS_REG          MBWB_REG1   // byte offset 0x04  RO + W1C flag bits
#define MBWB_ESPSPI_USER_REG            MBWB_REG2   // byte offset 0x08  RW
#define MBWB_ESPSPI_LEVEL_REG           MBWB_REG3   // byte offset 0x0C  RO
#define MBWB_ESPSPI_RXTHRESH_REG        MBWB_REG4   // byte offset 0x10  RW
#define MBWB_ESPSPI_MAILBOX_REG         MBWB_REG5   // byte offset 0x14  RO
#define MBWB_ESPSPI_TXTHRESH_REG        MBWB_REG6   // byte offset 0x18  RW
#define MBWB_ESPSPI_XFERCNT_REG         MBWB_REG7   // byte offset 0x1C  RO
#define MBWB_ESPSPI_TXDATA_REG          MBWB_REG8   // byte offset 0x20  WO
#define MBWB_ESPSPI_TXDATA32_REG        MBWB_REG9   // byte offset 0x24  WO
#define MBWB_ESPSPI_RXDATA_REG          MBWB_REG10  // byte offset 0x28  RO (pops)
#define MBWB_ESPSPI_RXDATA32_REG        MBWB_REG11  // byte offset 0x2C  RO (pops)
#define MBWB_ESPSPI_ID_REG              MBWB_REG12  // byte offset 0x30  RO
#define MBWB_ESPSPI_FIFOSZ_REG          MBWB_REG13  // byte offset 0x34  RO
#define MBWB_ESPSPI_LASTLEN_REG         MBWB_REG14  // byte offset 0x38  RO
#define MBWB_ESPSPI_RXCRC_REG           MBWB_REG15  // byte offset 0x3C  RO (write: restart)   v2.0
#define MBWB_ESPSPI_DSCTRL_REG          MBWB_REG16  // byte offset 0x40  RW (write: restart)   v2.0
#define MBWB_ESPSPI_DSCOUNT_REG         MBWB_REG17  // byte offset 0x44  RO                    v2.0
#define MBWB_ESPSPI_RXPIX32_REG         MBWB_REG18  // byte offset 0x48  RO (pops)             v2.0
#define MBWB_ESPSPI_RXPIX888_REG        MBWB_REG19  // byte offset 0x4C  RO (pops 6 bytes)     v2.1
#define MBWB_ESPSPI_JPEGLEN_REG         MBWB_REG20  // byte offset 0x50  RW                    v2.2
#define MBWB_ESPSPI_JPEGCNT_REG         MBWB_REG21  // byte offset 0x54  RO                    v2.2
#define MBWB_ESPSPI_JPEGSIZE_REG        MBWB_REG22  // byte offset 0x58  RO                    v2.2

/* ESPSPI_CTRL fields */
#define MBWB_ESPSPI_CTRL_RX_IRQ_EN_MASK    0x00000001U
#define MBWB_ESPSPI_CTRL_TX_IRQ_EN_MASK    0x00000002U
#define MBWB_ESPSPI_CTRL_XFER_IRQ_EN_MASK  0x00000004U  // IRQ on XFER_DONE
#define MBWB_ESPSPI_CTRL_MBOX_IRQ_EN_MASK  0x00000008U  // IRQ on MBOX
#define MBWB_ESPSPI_CTRL_RX_FLUSH_MASK     0x00000010U  // write 1: empty RX FIFO
#define MBWB_ESPSPI_CTRL_TX_FLUSH_MASK     0x00000020U  // write 1: empty TX FIFO
#define MBWB_ESPSPI_CTRL_ATTN_MASK         0x00000040U  // drive ESP_ATTN high
#define MBWB_ESPSPI_CTRL_ATTN_AUTO_MASK    0x00000080U  // ESP_ATTN high while TX data waits

/* ESPSPI_STATUS fields */
#define MBWB_ESPSPI_STATUS_RX_AVAIL_MASK   0x00000001U
#define MBWB_ESPSPI_STATUS_RX_FULL_MASK    0x00000002U
#define MBWB_ESPSPI_STATUS_TX_EMPTY_MASK   0x00000004U  // nothing waiting for the ESP32
#define MBWB_ESPSPI_STATUS_TX_FULL_MASK    0x00000008U
#define MBWB_ESPSPI_STATUS_CS_ACTIVE_MASK  0x00000010U  // SPI transaction in progress
#define MBWB_ESPSPI_STATUS_ATTN_MASK       0x00000020U
#define MBWB_ESPSPI_STATUS_IRQ_MASK        0x00000080U
#define MBWB_ESPSPI_STATUS_RX_IRQ_MASK     0x00000100U
#define MBWB_ESPSPI_STATUS_TX_IRQ_MASK     0x00000200U
#define MBWB_ESPSPI_STATUS_OVERRUN_MASK    0x00010000U  // W1C
#define MBWB_ESPSPI_STATUS_FRAG_MASK       0x00020000U  // W1C
#define MBWB_ESPSPI_STATUS_UNDERRUN_MASK   0x00040000U  // W1C
#define MBWB_ESPSPI_STATUS_XFER_DONE_MASK  0x00080000U  // W1C
#define MBWB_ESPSPI_STATUS_MBOX_MASK       0x00100000U  // W1C
#define MBWB_ESPSPI_STATUS_ERROR_MASK      0x00070000U
#define MBWB_ESPSPI_STATUS_W1C_MASK        0x001F0000U

/* ESPSPI_LEVEL / ESPSPI_FIFOSZ fields */
#define MBWB_ESPSPI_RX_FIELD_MASK       0x0000FFFFU
#define MBWB_ESPSPI_TX_FIELD_SHIFT      16U

#define MBWB_ESPSPI_RXDATA_EMPTY_MASK   0x80000000U  // ESPSPI_RXDATA: FIFO was empty

/* ESPSPI_DSCTRL fields (image downscaler, v2.0) */
#define MBWB_ESPSPI_DSCTRL_EN_MASK      0x00000001U  // process the payload bytes
#define MBWB_ESPSPI_DSCTRL_DEPTH24_MASK 0x00000002U  // RGB888 (else RGB565)
#define MBWB_ESPSPI_DSCTRL_DONE_MASK    0x00000100U  // RO: all 320 rows seen
#define MBWB_ESPSPI_DSCTRL_JPEG_MASK    0x00000004U  // v2.2: RX FIFO holds a JPEG, hardware decodes it
#define MBWB_ESPSPI_DSCTRL_PIXOUT_MASK  0x00000008U  // v2.2: decoded pixels also to the CPU (RXPIX32)
#define MBWB_ESPSPI_DSCTRL_JDONE_MASK   0x00000200U  // RO v2.2: every decoded row sent on
#define MBWB_ESPSPI_DSCTRL_JERROR_MASK  0x00000400U  // RO v2.2: decoder output out of range/order
#define MBWB_ESPSPI_DSCTRL_JAVAIL_MASK  0x00000800U  // RO v2.2: this build has the JPEG decoder
#define MBWB_ESPSPI_JPEGLEN_MASK        0x00FFFFFFU
#define MBWB_ESPSPI_DSCOUNT_MASK        0x00003FFFU  // CNN words written (12288 per image)
#define MBWB_ESPSPI_ID_VALUE            0x45535049U  // "ESPI"

/* -------------------------------------------------------------------------- */
/*  OV5640 camera peripheral register map (hdl/camera/wb_camera.sv)            */
/* -------------------------------------------------------------------------- */

#define MBWB_CAM_CTRL_REG          MBWB_REG0   // byte offset 0x00  RW
#define MBWB_CAM_STATUS_REG        MBWB_REG1   // byte offset 0x04  RO + W1C flag bits
#define MBWB_CAM_CAPTURE_REG       MBWB_REG2   // byte offset 0x08  RW (write: arm)
#define MBWB_CAM_SIZE_REG          MBWB_REG3   // byte offset 0x0C  RW  [11:0] W, [27:16] H
#define MBWB_CAM_LASTSIZE_REG      MBWB_REG4   // byte offset 0x10  RO  last line / frame
#define MBWB_CAM_FRAMES_REG        MBWB_REG5   // byte offset 0x14  RO  [15:0] frames, [31:16] LCD frames
#define MBWB_CAM_FTIME_REG         MBWB_REG6   // byte offset 0x18  RO  frame period, 100 MHz clocks
#define MBWB_CAM_LTIME_REG         MBWB_REG7   // byte offset 0x1C  RO  line period, clocks
#define MBWB_CAM_HTIME_REG         MBWB_REG8   // byte offset 0x20  RO  HREF active time, clocks
#define MBWB_CAM_PCLKFREQ_REG      MBWB_REG9   // byte offset 0x24  RO  PCLK in kHz
#define MBWB_CAM_PIXDATA_REG       MBWB_REG10  // byte offset 0x28  RO (pops) two RGB565 pixels
#define MBWB_CAM_PIXLEVEL_REG      MBWB_REG11  // byte offset 0x2C  RO  [15:0] words, [31:16] depth
#define MBWB_CAM_SCCB_REG          MBWB_REG12  // byte offset 0x30  W: start, R: result
#define MBWB_CAM_SCCBCFG_REG       MBWB_REG13  // byte offset 0x34  RW  [7:0] ID, [31:16] divider
#define MBWB_CAM_XCLKDIV_REG       MBWB_REG14  // byte offset 0x38  RW
#define MBWB_CAM_LCDTHR_REG        MBWB_REG15  // byte offset 0x3C  RW
#define MBWB_CAM_TPCFG_REG         MBWB_REG16  // byte offset 0x40  RW  test pattern timing
#define MBWB_CAM_ID_REG            MBWB_REG17  // byte offset 0x44  RO
#define MBWB_CAM_DROPS_REG         MBWB_REG18  // byte offset 0x48  RO  [15:0] cut, [31:16] skipped
#define MBWB_CAM_LIVE_REG          MBWB_REG19  // byte offset 0x4C  RW  [0] live view


/* hardware JPEG encoder (wb_camera v1.1), byte offsets 0x80.. */
#define MBWB_CAM_JPG_CTRL_REG      0x20U       // byte offset 0x80  RW  [0] CONT, [1] ONE; W [2] RESET
#define MBWB_CAM_JPG_STATUS_REG    0x21U       // byte offset 0x84  RO [0] BUSY [1] LEN_AVAIL; W1C [16] DONE [17] BAD [18] LEN_OVF
#define MBWB_CAM_JPG_LEN_REG       0x22U       // byte offset 0x88  RO (pops) [31] VALID [30] BAD [23:0] bytes
#define MBWB_CAM_JPG_DATA_REG      0x23U       // byte offset 0x8C  RO (pops) scan word, first byte in [7:0]
#define MBWB_CAM_JPG_LEVEL_REG     0x24U       // byte offset 0x90  RO  [15:0] words, [31:16] depth (0: no encoder)
#define MBWB_CAM_JPG_QTAB_REG      0x25U       // byte offset 0x94  W   [22:16] entry, [15:0] round(65536/Q)

#define MBWB_CAM_JPG_CTRL_CONT_MASK    0x00000001U
#define MBWB_CAM_JPG_CTRL_ONE_MASK     0x00000002U
#define MBWB_CAM_JPG_CTRL_RESET_MASK   0x00000004U
#define MBWB_CAM_JPG_STATUS_BUSY_MASK  0x00000001U
#define MBWB_CAM_JPG_STATUS_LEN_MASK   0x00000002U
#define MBWB_CAM_JPG_STATUS_DONE_MASK  0x00010000U
#define MBWB_CAM_JPG_STATUS_BAD_MASK   0x00020000U
#define MBWB_CAM_JPG_STATUS_LOVF_MASK  0x00040000U
#define MBWB_CAM_JPG_LEN_VALID_MASK    0x80000000U
#define MBWB_CAM_JPG_LEN_BAD_MASK      0x40000000U
#define MBWB_CAM_JPG_LEN_BYTES_MASK    0x00FFFFFFU

#define MBWB_CAM_ID_VALUE          0x43414D35U  // "CAM5"

/* CAM_CTRL fields */
#define MBWB_CAM_CTRL_XCLK_EN_MASK    0x00000001U  // drive XCLK
#define MBWB_CAM_CTRL_PWDN_MASK       0x00000002U  // drive PWDN high (only if R7 is not fitted)
#define MBWB_CAM_CTRL_RESET_MASK      0x00000004U  // hold RESETB low
#define MBWB_CAM_CTRL_DS_OWN_MASK     0x00000010U  // camera feeds the ESP link's downscaler
#define MBWB_CAM_CTRL_VSYNC_POL_MASK  0x00000020U  // frame starts on VSYNC falling
#define MBWB_CAM_CTRL_HREF_POL_MASK   0x00000040U  // HREF low = line data
#define MBWB_CAM_CTRL_PCLK_POL_MASK   0x00000080U  // sample on PCLK falling
#define MBWB_CAM_CTRL_DLY_SHIFT       8U           // [9:8] sample delay
#define MBWB_CAM_CTRL_DLY_MASK        0x00000300U
#define MBWB_CAM_CTRL_SWAP_MASK       0x00000400U  // low byte of each pixel first
#define MBWB_CAM_CTRL_TEST_MASK       0x00000800U  // built-in test pattern instead of the pins

/* CAM_STATUS fields */
#define MBWB_CAM_STATUS_VSYNC_MASK      0x00000001U
#define MBWB_CAM_STATUS_HREF_MASK       0x00000002U
#define MBWB_CAM_STATUS_PCLK_OK_MASK    0x00000004U
#define MBWB_CAM_STATUS_LCD_FRAME_MASK  0x00000008U
#define MBWB_CAM_STATUS_CAP_ARMED_MASK  0x00000010U
#define MBWB_CAM_STATUS_CAP_BUSY_MASK   0x00000020U
#define MBWB_CAM_STATUS_SCCB_BUSY_MASK  0x00000040U
#define MBWB_CAM_STATUS_SCCB_NACK_MASK  0x00000080U
#define MBWB_CAM_STATUS_CAP_DONE_MASK   0x00010000U  // W1C
#define MBWB_CAM_STATUS_LCD_OVF_MASK    0x00020000U  // W1C
#define MBWB_CAM_STATUS_FIFO_OVF_MASK   0x00040000U  // W1C
#define MBWB_CAM_STATUS_SIZE_ERR_MASK   0x00080000U  // W1C
#define MBWB_CAM_STATUS_FRAME_MASK      0x00100000U  // W1C
#define MBWB_CAM_STATUS_W1C_MASK        0x001F0000U

/* CAM_CAPTURE sinks */
#define MBWB_CAM_CAPTURE_FIFO_MASK   0x00000001U  // pixel FIFO (CAM_PIXDATA)
#define MBWB_CAM_CAPTURE_DS_MASK     0x00000002U  // downscaler -> CNN input
#define MBWB_CAM_CAPTURE_LCD_MASK    0x00000004U  // LCD (and stop the live view after it)

/* CAM_SCCB fields */
#define MBWB_CAM_SCCB_READ_MASK      0x80000000U
#define MBWB_CAM_SCCB_REG_SHIFT      8U
#define MBWB_CAM_SCCB_DATA_MASK      0x000000FFU
#define MBWB_CAM_SCCB_BUSY_MASK      0x00000100U
#define MBWB_CAM_SCCB_NACK_MASK      0x00000200U

/* -------------------------------------------------------------------------- */
/*  AXI interrupt-controller input assignments                                */
/* -------------------------------------------------------------------------- */

/*
 * These interrupt IDs must match the bit positions of the interrupt sources
 * connected to the AXI Interrupt Controller in the Vivado block design.
 * Timer interrupt IDs are generated in xparameters.h. The Wishbone interrupt
 * inputs are external signals and therefore require MBWB-specific constants.
 *
 * The interrupt controller treats inputs 2-5 as rising-edge sensitive
 * (C_KIND_OF_INTR = 0xFFFFFFBC), so a Wishbone IRQ that stays high does not
 * interrupt again until it has gone low.  Input 6 (CNN) is level-high: its
 * IRQ stays asserted until software clears CNN_IRQ_STATUS.
 */
#define MBWB_BIO_INTERRUPT_ID        2U  // wb_irq0: board I/O
#define MBWB_LCD_INTERRUPT_ID        3U  // wb_irq1: LCD interface idle
#define MBWB_RESERVED_INTERRUPT_ID   MBWB_LCD_INTERRUPT_ID  // legacy name
#define MBWB_ESP_INTERRUPT_ID        5U  // wb_irq2: ESP32 link (UART or SPI)
#define MBWB_ESPSPI_INTERRUPT_ID     MBWB_ESP_INTERRUPT_ID
#define MBWB_CNN_INTERRUPT_ID        6U  // wb_irq3: CNN done/error (level-high)

#ifdef __cplusplus
}
#endif

#endif /* MBWB_HW_H */
