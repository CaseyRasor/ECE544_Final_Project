/**
 * @file    flash_bootloader.c
 * @brief   Standalone boot: copy the application from the QSPI flash into DDR2
 *          and start it.
 *
 * Boot sequence on the Nexys A7 (mode jumper JP1 = QSPI):
 *   1. The FPGA configures itself from the QSPI flash (bitstream at 0x0).  This
 *      program is merged into the bitstream's local BRAM, so it is the first
 *      thing the MicroBlaze runs.  (The MicroBlaze is held in reset until the
 *      MIG has calibrated DDR2, so DDR2 is usable from the first instruction.)
 *   2. It reads the application image from flash offset FLASH_APP_OFFSET,
 *      checks it, copies every segment to its load address, clears the
 *      zero-initialised part, and verifies each segment's CRC-32 in place.
 *   3. It writes the application's vectors (0x00-0x27 in local BRAM) last and
 *      jumps to the application's entry point.
 * On any error it prints the reason on the UART and halts rather than jump
 * into a partly loaded program.
 *
 * Image format (little endian, built by scripts/make_flash_app_image.py):
 *   0x00  magic    "BOOT" (0x544F4F42)
 *   0x04  version  1
 *   0x08  entry    application entry point (0x0: the reset vector)
 *   0x0C  nseg     number of segments (1..MAX_SEGS)
 *   0x10  size     total image size in bytes, header included
 *   0x14  hdr_crc  CRC-32 of bytes 0x00-0x13 followed by the segment table
 *   0x18  segment table, nseg x { addr, file_size, mem_size, offset, crc }
 *         (offset from the image start; crc = CRC-32 of the file_size bytes)
 *   ...   segment data
 *
 * Flash access: AXI Quad SPI (block design, 0x44A0_0000) used through its
 * register interface in manual slave-select mode, standard SPI read (0x03)
 * with a 3-byte address.  The IP is configured for quad mode but executes
 * standard commands on one data line; 25 MHz single-line reads move the
 * ~60 KB application in about 25 ms, so quad reads are not worth the extra
 * set-up (they would need the flash's QE bit).
 *
 * Build: Vitis application on a *standalone* domain for microblaze_0, linked
 * with sw/apps/flash_bootloader_lscript.ld (everything in local BRAM).
 */

#include <stdint.h>
#include <stdbool.h>
#include "xil_types.h"
#include "xil_io.h"
#include "xil_printf.h"
#include "xil_cache.h"
#include "mb_interface.h"
#include "xparameters.h"

/* ---------------- configuration ---------------- */

#define FLASH_APP_OFFSET    0x00800000U     /* must match scripts/make_flash_mcs.tcl */
#define FLASH_SIZE          0x01000000U     /* S25FL128S: 16 MB */

#if defined(XPAR_AXI_QUAD_SPI_0_BASEADDR)
#define QSPI_BASE           XPAR_AXI_QUAD_SPI_0_BASEADDR
#else
#define QSPI_BASE           0x44A00000U     /* block design address */
#endif

#define IMG_MAGIC           0x544F4F42U     /* "BOOT" */
#define IMG_VERSION         1U
#define IMG_HDR_BYTES       24U
#define IMG_SEG_BYTES       20U
#define MAX_SEGS            8U

/* Where segments may be loaded. */
#define VEC_END             0x50U           /* app vectors: 0x00..0x4F (bootloader code starts at 0x50) */
#define DDR_BASE            0x88000000U
#define DDR_SIZE            0x08000000U     /* 128 MB */

/* ---------------- AXI Quad SPI registers (PG153) ---------------- */

#define QSPI_SRR            0x40U           /* software reset: write 0x0A */
#define QSPI_CR             0x60U
#define QSPI_SR             0x64U
#define QSPI_DTR            0x68U
#define QSPI_DRR            0x6CU
#define QSPI_SSR            0x70U
#define QSPI_DGIER          0x1CU

#define CR_SPE              (1U << 1)
#define CR_MASTER           (1U << 2)
#define CR_TXFIFO_RST       (1U << 5)
#define CR_RXFIFO_RST       (1U << 6)
#define CR_MANUAL_SS        (1U << 7)
#define CR_INHIBIT          (1U << 8)
#define CR_IDLE             (CR_SPE | CR_MASTER | CR_MANUAL_SS | CR_INHIBIT)

#define QSPI_TXOCC          0x74U           /* TX FIFO occupancy - 1 */
#define SR_RX_EMPTY         (1U << 0)
#define SR_TX_EMPTY         (1U << 2)
#define SR_CMD_ERR          (1U << 10)

#define QSPI_FIFO_DEPTH     256U
#define CMD_READ            0x03U           /* READ, 3-byte address, no dummy cycles */
#define CMD_RDID            0x9FU           /* JEDEC ID */
#define CHUNK_MAX           (QSPI_FIFO_DEPTH - 4U)      /* data bytes per READ command */
#define SPI_TIMEOUT         1000000U

static inline u32  qspi_rd(u32 reg)        { return Xil_In32(QSPI_BASE + reg); }
static inline void qspi_wr(u32 reg, u32 v) { Xil_Out32(QSPI_BASE + reg, v); }

/* ---------------- helpers ---------------- */

static u8 seg_table[MAX_SEGS * IMG_SEG_BYTES];
static u8 vectors[VEC_END];     /* app vectors, applied just before the jump */

/* Little-endian 32-bit field from a byte buffer (no alignment needed). */
static u32 get32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

/* CRC-32 (IEEE, as zlib / Python's zlib.crc32), bitwise: no table needed. */
static u32 crc32_update(u32 crc, const volatile u8 *p, u32 n)
{
    while (n--) {
        crc ^= *p++;
        /* (0 - lsb) is all ones when the low bit is set: a branch-free
         * "if (crc & 1) crc ^= poly" after the shift. */
        for (u32 k = 0; k < 8U; k++) crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
    }
    return crc;
}

/*
 * A pointer to an absolute address.  The empty asm hides the value from the
 * compiler, so a store to (or call through) address 0 is not treated as a null
 * dereference and removed.
 */
static inline uintptr_t opaque_addr(uintptr_t a)
{
    __asm__ volatile ("" : "+r"(a));
    return a;
}

/* Fatal error: report it on the UART and stop (never jump into a partly
 * loaded application). */
static void halt(const char *why)
{
    xil_printf("\r\n[boot] FAILED: %s\r\n", why);
    xil_printf("[boot] halted. Reprogram the flash image, or load over JTAG.\r\n");
    for (;;) { }
}

/* ---------------- QSPI flash ---------------- */

/*
 * The FIFO resets cross into the ext_spi_clk domain and take a few clocks.
 * Bytes written to DTR before the reset has finished can be lost; the core
 * then takes the next byte as the command and sets CMD_ERR.  Behind the old
 * AXI SmartConnect every register access was slow enough to hide this; the
 * AXI Interconnect (2026-12-03) is fast enough to hit it.  Wait for both
 * FIFOs to read empty, then a little longer.
 */
static void qspi_settle(void)
{
    for (u32 i = 0; i < 1000U; i++)
        if ((qspi_rd(QSPI_SR) & (SR_RX_EMPTY | SR_TX_EMPTY)) == (SR_RX_EMPTY | SR_TX_EMPTY)) break;
    for (volatile u32 i = 0; i < 64U; i++) { }
}

/* Reset the AXI Quad SPI core and leave it as an idle, polled master with
 * manual slave select, transfers inhibited and both FIFOs empty. */
static void qspi_init(void)
{
    qspi_wr(QSPI_SRR, 0x0AU);                   /* reset the core (16 AXI clocks) */
    for (volatile u32 i = 0; i < 64U; i++) { }
    qspi_wr(QSPI_DGIER, 0U);                    /* polled: no interrupts */
    qspi_wr(QSPI_SSR, 0xFFFFFFFFU);             /* no slave selected */
    qspi_wr(QSPI_CR, CR_IDLE | CR_TXFIFO_RST | CR_RXFIFO_RST);
    qspi_settle();
}

/*
 * One CS-low transaction: send tx[0..ntx) followed by nrx dummy bytes, store
 * the bytes received during the dummy part in rx.  ntx + nrx <= FIFO depth.
 * rx may point anywhere (BRAM or DDR2); it is written byte by byte.
 */
static bool qspi_xfer(const u8 *tx, u32 ntx, volatile u8 *rx, u32 nrx)
{
    const u32 total = ntx + nrx;
    u32 sent, got = 0, idle = 0;

    qspi_wr(QSPI_CR, CR_IDLE | CR_TXFIFO_RST | CR_RXFIFO_RST);
    qspi_settle();
    for (sent = 0; sent < ntx; sent++) qspi_wr(QSPI_DTR, tx[sent]);
    for (; sent < total; sent++)       qspi_wr(QSPI_DTR, 0U);
    /* Every byte must be in the TX FIFO before the transfer starts
     * (TXOCC = entries - 1). */
    if (qspi_rd(QSPI_TXOCC) != total - 1U) return false;

    qspi_wr(QSPI_SSR, ~1U);                     /* select the flash (slave 0) */
    qspi_wr(QSPI_CR, CR_IDLE & ~CR_INHIBIT);    /* start shifting */

    while (got < total) {
        if ((qspi_rd(QSPI_SR) & SR_RX_EMPTY) == 0U) {
            u8 b = (u8)qspi_rd(QSPI_DRR);
            if (got >= ntx) rx[got - ntx] = b;
            got++;
            idle = 0;
        } else if (++idle > SPI_TIMEOUT) {
            break;
        }
    }

    qspi_wr(QSPI_CR, CR_IDLE);                  /* stop */
    qspi_wr(QSPI_SSR, 0xFFFFFFFFU);             /* deselect */
    return (got == total) && ((qspi_rd(QSPI_SR) & SR_CMD_ERR) == 0U);
}

/* Read len bytes from flash address addr.  Each READ command (1 opcode + 3
 * address bytes) plus its data must fit in the 256-byte FIFO, so long reads
 * are split into CHUNK_MAX-byte commands. */
static bool flash_read(u32 addr, volatile u8 *dst, u32 len)
{
    while (len != 0U) {
        const u32 n = (len < CHUNK_MAX) ? len : CHUNK_MAX;
        const u8 cmd[4] = { CMD_READ, (u8)(addr >> 16), (u8)(addr >> 8), (u8)addr };
        if (!qspi_xfer(cmd, sizeof(cmd), dst, n)) return false;
        addr += n;
        dst  += n;
        len  -= n;
    }
    return true;
}

/* ---------------- image checks ---------------- */

/* True if [a, a + n) lies inside [base, base + size).  Written so that no
 * intermediate sum can overflow 32 bits. */
static bool in_range(u32 a, u32 n, u32 base, u32 size)
{
    return a >= base && n <= size && (a - base) <= size - n;
}

/* ---------------- main ---------------- */

int main(void)
{
    u8 hdr[IMG_HDR_BYTES];
    u8 id[3];
    const u8 rdid = CMD_RDID;

    microblaze_disable_interrupts();
    xil_printf("\r\n[boot] QSPI flash bootloader\r\n");

    qspi_init();
    /* The STARTUPE2 clock switch swallows the first few SCK edges after
     * configuration: run one throw-away transfer, then read the ID for real. */
    (void)qspi_xfer(&rdid, 1U, id, sizeof(id));
    if (!qspi_xfer(&rdid, 1U, id, sizeof(id))) halt("no response from the QSPI flash");
    xil_printf("[boot] flash JEDEC ID %02x %02x %02x\r\n", id[0], id[1], id[2]);

    /* Header */
    if (!flash_read(FLASH_APP_OFFSET, hdr, sizeof(hdr))) halt("flash read error (header)");
    const u32 magic = get32(&hdr[0]),  version = get32(&hdr[4]), entry = get32(&hdr[8]);
    const u32 nseg  = get32(&hdr[12]), size    = get32(&hdr[16]), hdr_crc = get32(&hdr[20]);

    if (magic != IMG_MAGIC) halt("no application image in flash (bad magic)");
    if (version != IMG_VERSION) halt("unsupported image version");
    if (nseg == 0U || nseg > MAX_SEGS) halt("bad segment count");
    if (size < IMG_HDR_BYTES + nseg * IMG_SEG_BYTES || size > FLASH_SIZE - FLASH_APP_OFFSET)
        halt("bad image size");

    /* Segment table, then the header CRC over header (minus its CRC field)
     * and table together. */
    const u32 table_bytes = nseg * IMG_SEG_BYTES;
    if (!flash_read(FLASH_APP_OFFSET + IMG_HDR_BYTES, seg_table, table_bytes))
        halt("flash read error (segment table)");
    u32 crc = crc32_update(0xFFFFFFFFU, hdr, IMG_HDR_BYTES - 4U);
    crc = ~crc32_update(crc, seg_table, table_bytes);
    if (crc != hdr_crc) halt("header CRC mismatch");

    xil_printf("[boot] image: %d segment(s), %d bytes, entry 0x%08x\r\n",
               (int)nseg, (int)size, (unsigned)entry);

    /* Segments: check every one before loading any. */
    for (u32 i = 0; i < nseg; i++) {
        const u8 *s = &seg_table[i * IMG_SEG_BYTES];
        const u32 addr = get32(&s[0]), fsz = get32(&s[4]), msz = get32(&s[8]), off = get32(&s[12]);
        if (fsz > msz) halt("segment file size > memory size");
        if (off < IMG_HDR_BYTES + table_bytes || off > size || fsz > size - off)
            halt("segment data outside the image");
        if (!in_range(addr, msz, 0U, VEC_END) && !in_range(addr, msz, DDR_BASE, DDR_SIZE))
            halt("segment load address outside vectors / DDR2");
    }

    /* Load. Vector segments go to a buffer and are applied last. */
    for (u32 i = 0; i < nseg; i++) {
        const u8 *s = &seg_table[i * IMG_SEG_BYTES];
        const u32 addr = get32(&s[0]), fsz = get32(&s[4]), msz = get32(&s[8]);
        const u32 off = get32(&s[12]), seg_crc = get32(&s[16]);
        const bool is_vec = (addr < VEC_END);
        volatile u8 *dst = is_vec ? (volatile u8 *)&vectors[addr]
                                  : (volatile u8 *)opaque_addr(addr);

        xil_printf("[boot] segment %d: 0x%08x  %d bytes (+%d zeroed)\r\n",
                   (int)i, (unsigned)addr, (int)fsz, (int)(msz - fsz));
        if (!flash_read(FLASH_APP_OFFSET + off, dst, fsz)) halt("flash read error (segment data)");
        for (u32 k = fsz; k < msz; k++) dst[k] = 0U;
        if (~crc32_update(0xFFFFFFFFU, dst, fsz) != seg_crc) halt("segment CRC mismatch");
    }

    xil_printf("[boot] starting application\r\n\r\n");

    /* The application invalidates and enables its own caches; ours were never
     * enabled, but make sure nothing stale is left in either. */
    Xil_DCacheInvalidate();
    Xil_ICacheInvalidate();

    /* Apply the vectors (only the segments that targeted them were filled in;
     * other bytes are zero, matching an unused vector slot). */
    {
        volatile u8 *vec = (volatile u8 *)opaque_addr(0U);
        for (u32 k = 0; k < VEC_END; k++) {
            bool used = false;
            for (u32 i = 0; i < nseg; i++) {
                const u8 *s = &seg_table[i * IMG_SEG_BYTES];
                const u32 a = get32(&s[0]), m = get32(&s[8]);
                if (a < VEC_END && k >= a && k < a + m) used = true;
            }
            if (used) vec[k] = vectors[k];
        }
    }

    /* Wait for every outstanding store (DDR2 over AXI, vectors over LMB) to
     * complete before fetching the application's instructions. */
    __asm__ volatile ("mbar 1" ::: "memory");
    __asm__ volatile ("mbar 2" ::: "memory");

    void (*app)(void) = (void (*)(void))opaque_addr(entry);
    app();

    halt("application returned");
    return 0;
}
