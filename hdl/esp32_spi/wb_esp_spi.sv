/**
 * @file	wb_esp_spi.sv
 * @brief	Wishbone SPI-slave peripheral for an ESP32 Wi-Fi co-processor link
 *
 * @date	06-Dec-2026
 * @version	2.4
 *
 * @detail
 * The ESP32 is the SPI master (mode 0, MSB first) and the FPGA is the slave.
 * The software interface matches the UART version (wb_esp): byte FIFOs in
 * each direction, read and written by the MicroBlaze through the same
 * TXDATA / RXDATA registers.  SPI has no flow control and only the master
 * can start a transfer, so every transaction begins with a fixed 8-byte
 * header exchange that carries the flow-control information instead:
 *
 * Transaction (CS# low ... CS# high), full duplex:
 *
 *   byte   MOSI (ESP32 -> FPGA)          MISO (FPGA -> ESP32)
 *   ----   ---------------------------   ------------------------------------
 *    0     CMD                           0xA5 (sync - check the link works)
 *    1     0 (reserved)                  FLAGS
 *    2     0 (reserved)                  RX_FREE[15:8]   bytes the FPGA can
 *    3     0 (reserved)                  RX_FREE[7:0]    accept right now
 *    4     MAILBOX[31:24]                TX_AVAIL[15:8]  bytes the FPGA has
 *    5     MAILBOX[23:16]                TX_AVAIL[7:0]   queued for the ESP32
 *    6     MAILBOX[15:8]                 USER[15:8]      software status word
 *    7     MAILBOX[7:0]                  USER[7:0]       (ESP_USER register)
 *    8..   payload in  (if CMD.WRITE)    payload out (if CMD.READ)
 *
 *   CMD    [0] WRITE   payload MOSI bytes go to the RX FIFO
 *          [1] READ    payload MISO bytes come from the TX FIFO
 *          [2] MAILBOX bytes 4-7 are stored in ESP_MAILBOX (and MBOX is set)
 *          [6:3] reserved, send 0.  CMD = 0 is a status poll (8 bytes).
 *          [7] QUAD    quad write (v2.0), see below
 *
 * Quad write (v2.0): CMD = 0x81, sent on MOSI alone, then the payload on four
 * lines (IO0 = MOSI, IO1 = MISO, IO2, IO3), two clocks per byte, high nibble
 * first: the ESP32's half-duplex QIO data phase.  There is no header: the
 * payload goes straight to the RX FIFO, and the FPGA releases MISO for the
 * whole transaction.  The ESP32 sizes each quad write from the RX_FREE of a
 * status poll (minus what it has sent since).  WRITE (bit 0) must be set.
 * Quad read (v2.4): CMD = 0x82 | D << 3 (QUAD | READ, D = dummy clocks,
 * 2..15; 0 and 1 count as 2), sent on MOSI alone, then D dummy clocks, then
 * the FPGA drives all four lines (IO0 = MOSI pin, IO1 = MISO, IO2, IO3), two
 * clocks per byte, high nibble first: the ESP32's half-duplex QIO read with
 * D dummy cycles.  The data is header bytes 1-7 (FLAGS ... USER[7:0]: the
 * sync byte would have gone out during the command) and then READ payload,
 * as in a single-line READ: at most this header's TX_AVAIL bytes come from
 * the TX FIFO, filler after that.  Each byte is removed from the TX FIFO when
 * it is loaded, not on its first clock: never end a quad read early.
 * See esp_spi_slave.sv for the edge-by-edge timing.
 *   FLAGS  [0] TX_PENDING  TX_AVAIL != 0
 *          [1] RX_EMPTY    the MicroBlaze has read everything sent so far
 *          [2] OVERRUN     payload was dropped (RX FIFO full) - sticky until
 *                          software clears it
 *          [3] ATTN        state of the ESP_ATTN pin
 *          [7:4] protocol version (1)
 *
 * RX_FREE / TX_AVAIL / FLAGS / USER are captured when CS# falls.  RX_FREE
 * only grows until the ESP32 sends more, so the ESP32 can size each WRITE
 * from the header it received in the previous transaction.  A READ returns
 * at most the TX_AVAIL in its own header; payload beyond that reads as 0x00
 * and nothing more is removed from the TX FIFO.  A TX byte
 * is only removed once the ESP32 clocks its first bit, so ending a READ early
 * never loses data.
 *
 * ESP_ATTN (FPGA -> ESP32, active high) is the "please talk to me" line,
 * since the slave cannot start a transfer.  It is driven by CTRL.ATTN, or
 * automatically while TX data is waiting when CTRL.ATTN_AUTO is set.
 *
 * Byte map (offsets from the peripheral base, 32-bit accesses only):
 *   0x00 ESP_CTRL      RW  [0] RX_IRQ_EN
 *                          [1] TX_IRQ_EN
 *                          [2] XFER_IRQ_EN  interrupt on XFER_DONE
 *                          [3] MBOX_IRQ_EN  interrupt on MBOX
 *                          [4] RX_FLUSH     write 1 to empty the RX FIFO (self-clearing)
 *                          [5] TX_FLUSH     write 1 to empty the TX FIFO (self-clearing)
 *                          [6] ATTN         drive ESP_ATTN high
 *                          [7] ATTN_AUTO    drive ESP_ATTN high while TX_AVAIL != 0
 *   0x04 ESP_STATUS    RO  [0] RX_AVAIL     RX FIFO not empty
 *                          [1] RX_FULL
 *                          [2] TX_EMPTY     nothing queued for the ESP32
 *                          [3] TX_FULL
 *                          [4] CS_ACTIVE    a transaction is in progress
 *                          [5] ATTN         state of the ESP_ATTN pin
 *                          [7] IRQ          state of o_irq
 *                          [8] RX_IRQ       RX interrupt condition (before enable)
 *                          [9] TX_IRQ       TX interrupt condition (before enable)
 *                      W1C [16] OVERRUN     payload byte received with RX FIFO full
 *                      W1C [17] FRAG        CS# rose in the middle of a byte
 *                      W1C [18] UNDERRUN    ESP_RXDATA32 read with fewer than 4 bytes
 *                      W1C [19] XFER_DONE   a WRITE transaction with payload ended
 *                      W1C [20] MBOX        the ESP32 wrote ESP_MAILBOX
 *   0x08 ESP_USER      RW  [15:0] status word sent to the ESP32 in every header
 *   0x0C ESP_LEVEL     RO  [15:0] bytes in RX FIFO, [31:16] bytes queued for TX
 *   0x10 ESP_RXTHRESH  RW  [15:0] RX IRQ when RX level >= this     (reset 1)
 *   0x14 ESP_MAILBOX   RO  [31:0] last mailbox word from the ESP32
 *   0x18 ESP_TXTHRESH  RW  [15:0] TX IRQ when TX level <= this     (reset 0)
 *   0x1C ESP_XFERCNT   RO  [15:0] completed transactions (wraps)
 *   0x20 ESP_TXDATA    WO  [7:0]  queue one byte
 *   0x24 ESP_TXDATA32  WO  [31:0] queue four bytes, [7:0] sent first
 *   0x28 ESP_RXDATA    RO  read one byte: [7:0] data, [31] = 1 if the FIFO was
 *                          empty (nothing removed)
 *   0x2C ESP_RXDATA32  RO  read four bytes, first received in [7:0].  Only read
 *                          when ESP_LEVEL shows >= 4 bytes; otherwise returns 0,
 *                          removes nothing, and sets UNDERRUN.
 *   0x30 ESP_ID        RO  32'h4553_5049 ("ESPI")
 *   0x34 ESP_FIFOSZ    RO  [15:0] RX FIFO depth, [31:16] TX FIFO depth
 *   0x38 ESP_LASTLEN   RO  payload bytes in the last WRITE transaction
 *                          (including any dropped by OVERRUN)
 *   0x3C ESP_RXCRC     RW  CRC-32 (zlib, final inversion applied) of every
 *                          payload byte stored in the RX FIFO since the last
 *                          write to this register (any value restarts it)
 *   0x40 ESP_DSCTRL    RW  image downscaler (esp_downscale.sv) and JPEG decoder:
 *                          [0] EN       downscale the image bytes into the CNN
 *                          [1] DEPTH24  RGB888 (1) or RGB565 (0) pixels (ignored
 *                                       with JPEG: decoded pixels are RGB565)
 *                          [2] JPEG     the RX FIFO holds a JPEG: hardware moves
 *                                       ESP_JPEGLEN bytes from it into the decoder
 *                                       (v2.2, JPEG builds only)
 *                          [3] PIXOUT   with JPEG: decoded RGB565 bytes also go to
 *                                       the pixel FIFO, read like RX data (below)
 *                          [8] DONE     RO: all 320 rows seen by the downscaler
 *                          [9] JPEG_DONE  RO: every decoded row sent on
 *                          [10] JPEG_ERROR RO: the decoder produced a pixel outside
 *                                       the image or out of order (bad JPEG)
 *                          [11] JPEG_AVAIL RO: this build has the JPEG decoder
 *                          Any write restarts the downscaler at row 0 and, with
 *                          JPEG set, restarts the decoder.
 *   0x44 ESP_DSCOUNT   RO  [13:0] 128x128 RGB888 words sent to the CNN (12288 per image)
 *   0x48 ESP_RXPIX32   RO  as ESP_RXDATA32, with the bytes of each half swapped:
 *                          two RGB565 pixels (sent high byte first), first in [15:0]
 *   0x4C ESP_RXPIX888  RO  six bytes (two RGB888 pixels, R G B) converted to two
 *                          RGB565 pixels, first in [15:0] (top 5/6/5 bits of R/G/B).
 *                          Only read when ESP_LEVEL shows >= 6 bytes; otherwise
 *                          returns 0, removes nothing, and sets UNDERRUN.
 *   0x50 ESP_JPEGLEN   RW  [23:0] JPEG file length in bytes: with DSCTRL.JPEG,
 *                          exactly this many RX FIFO bytes go to the decoder
 *                          (write it before DSCTRL)
 *   0x54 ESP_JPEGCNT   RO  [23:0] JPEG bytes given to the decoder so far
 *   0x58 ESP_JPEGSIZE  RO  [15:0] width, [31:16] height from the JPEG header
 *                          (0 until the decoder has read it)
 *
 * JPEG mode (v2.2): software reads the image header from the RX FIFO as usual,
 * then writes ESP_JPEGLEN and DSCTRL (JPEG = 1).  From then on the hardware,
 * not the CPU, empties the RX FIFO: the next ESP_JPEGLEN bytes go to jpeg_rx
 * (hdl/jpeg), so the link runs at full speed and RX_FREE / CRC / OVERRUN work
 * as for any payload.  Decoded pixels come out as the bytes of a raw RGB565
 * image and go to the downscaler (EN) and/or, with PIXOUT, a 2 KB pixel FIFO.
 * While DSCTRL.JPEG is set, ESP_LEVEL[15:0], ESP_RXDATA / RXDATA32 / RXPIX32,
 * STATUS.RX_AVAIL / RX_FULL and the RX interrupt refer to that pixel FIFO (so
 * the raw RGB565 display code reads decoded pixels unchanged); the SPI header's
 * RX_FREE and RX_EMPTY still describe the RX FIFO.  Clear DSCTRL.JPEG (write
 * DSCTRL) once ESP_JPEGCNT = ESP_JPEGLEN and JPEG_DONE are seen, to read the
 * RX FIFO again.
 *
 * Bus notes (same as wb_esp):
 *   - The request is captured on the one-cycle STB, and only one transaction
 *     is outstanding.
 *   - A write to TXDATA/TXDATA32 holds ACK until all its bytes are in the TX
 *     FIFO, so a full FIFO stalls the CPU instead of losing data.  Software
 *     that must not block can check ESP_LEVEL first.
 *   - Writes ignore i_wb_sel; use 32-bit accesses (Xil_Out32 / Xil_In32).
 *
 * Hardware CRC and downscale (v2.0): every payload byte that enters the RX
 * FIFO also goes through a CRC-32 and, when ESP_DSCTRL.EN is set, through
 * esp_downscale, which writes the 128x128 CNN input straight into the CNN
 * (o_ds_we / o_ds_word, one word at a time in ascending order).  Software then
 * only copies the pixels out of the FIFO for the LCD.
 *
 * Camera input (v2.3): while i_ext_ds_sel is high (wb_camera CAM_CTRL.DS_OWN),
 * the downscaler takes its bytes from i_ext_ds_valid / i_ext_ds_byte (RGB565,
 * high byte first) instead of the SPI payload or the JPEG decoder; DSCTRL
 * and DSCOUNT work as before (DEPTH24 is ignored).  Tie i_ext_ds_sel to 0
 * when there is no camera.
 *
 * SPI timing: see esp_spi_slave.sv (v1.2: MISO flip-flop clocked by SCLK).
 * SCLK <= 25 MHz; the ESP32 uploader runs it at 20 MHz.
 */
 // SPDX-License-Identifier: MIT

`default_nettype wire

module wb_esp_spi #(
    parameter int RX_LG = 12,		// RX FIFO depth = 2**RX_LG bytes (4096), max 15
    parameter int TX_LG = 10,		// TX FIFO depth = 2**TX_LG bytes (1024), max 15
    parameter bit JPEG  = 1,		// include the JPEG decoder (hdl/jpeg/jpeg_rx.sv)
    parameter int PIX_LG = 11		// JPEG pixel FIFO depth = 2**PIX_LG bytes (2048)
) (
    input  logic        i_clk,
    input  logic        i_reset,

    // Wishbone slave interface
    input  logic        i_wb_cyc,
    input  logic        i_wb_stb,
    input  logic        i_wb_we,
    input  logic [31:0] i_wb_addr,	// byte address (low 16 bits used)
    input  logic [31:0] i_wb_data,
    input  logic [3:0]  i_wb_sel,

    output logic [31:0] o_wb_data,
    output logic        o_wb_ack,

    // ESP32 SPI pins (ESP32 is the master)
    input  logic        ESP_SCLK,
    input  logic        ESP_CS_N,
    input  logic        ESP_MOSI,	// ESP32 -> FPGA (IO0)
    output logic        ESP_MISO,	// FPGA -> ESP32 (IO1), driven while ESP_MISO_OE
    output logic        ESP_MISO_OE,	// 0 during a quad write: the ESP32 drives IO1
    input  logic        ESP_IO1,	// the MISO pin read back (quad data)
    input  logic        ESP_IO2,	// quad data
    input  logic        ESP_IO3,	// quad data
    output logic        ESP_IO0_OUT,	// quad read: FPGA drives IO0 (the MOSI pin),
    output logic        ESP_IO2_OUT,	//   IO2 and IO3 while ESP_QOE is high
    output logic        ESP_IO3_OUT,
    output logic        ESP_QOE,
    output logic        ESP_ATTN,	// FPGA -> ESP32 attention request (active high)

    // CNN input words from the downscaler (to wb_cnn)
    output logic        o_ds_we,
    output logic [31:0] o_ds_word,

    // camera bytes for the downscaler (wb_camera), used while i_ext_ds_sel
    input  logic        i_ext_ds_sel,
    input  logic        i_ext_ds_valid,
    input  logic [7:0]  i_ext_ds_byte,

    // interrupt (level, active high)
    output logic        o_irq
);

    //--------------------------------------------------------------------------
    // Register map (local word addresses = byte offset >> 2)
    //--------------------------------------------------------------------------
    localparam logic [13:0] REG_CTRL      = 14'h0000;
    localparam logic [13:0] REG_STATUS    = 14'h0001;
    localparam logic [13:0] REG_USER      = 14'h0002;
    localparam logic [13:0] REG_LEVEL     = 14'h0003;
    localparam logic [13:0] REG_RXTHRESH  = 14'h0004;
    localparam logic [13:0] REG_MAILBOX   = 14'h0005;
    localparam logic [13:0] REG_TXTHRESH  = 14'h0006;
    localparam logic [13:0] REG_XFERCNT   = 14'h0007;
    localparam logic [13:0] REG_TXDATA    = 14'h0008;
    localparam logic [13:0] REG_TXDATA32  = 14'h0009;
    localparam logic [13:0] REG_RXDATA    = 14'h000A;
    localparam logic [13:0] REG_RXDATA32  = 14'h000B;
    localparam logic [13:0] REG_ID        = 14'h000C;
    localparam logic [13:0] REG_FIFOSZ    = 14'h000D;
    localparam logic [13:0] REG_LASTLEN   = 14'h000E;
    localparam logic [13:0] REG_RXCRC     = 14'h000F;
    localparam logic [13:0] REG_DSCTRL    = 14'h0010;
    localparam logic [13:0] REG_DSCOUNT   = 14'h0011;
    localparam logic [13:0] REG_RXPIX32   = 14'h0012;
    localparam logic [13:0] REG_RXPIX888  = 14'h0013;
    localparam logic [13:0] REG_JPEGLEN   = 14'h0014;
    localparam logic [13:0] REG_JPEGCNT   = 14'h0015;
    localparam logic [13:0] REG_JPEGSIZE  = 14'h0016;

    localparam logic [31:0] ESP_ID_VALUE  = 32'h4553_5049;	// "ESPI"

    // SPI header
    localparam int          HDR_LEN       = 8;
    localparam logic [7:0]  HDR_SYNC      = 8'hA5;
    localparam logic [3:0]  PROTO_VER     = 4'd1;
    localparam logic [7:0]  TX_FILL       = 8'h00;

    localparam int CMD_WRITE   = 0;
    localparam int CMD_READ    = 1;
    localparam int CMD_MAILBOX = 2;
    localparam int CMD_QUAD    = 7;

    localparam int RX_DEPTH = 1 << RX_LG;
    localparam int TX_DEPTH = 1 << TX_LG;

    // CRC-32 (zlib: reflected, polynomial 0xEDB88320), one byte, no inversion
    function automatic logic [31:0] crc32_byte(input logic [31:0] crc, input logic [7:0] b);
        logic [31:0] c;
        c = crc ^ {24'h0, b};
        for (int k = 0; k < 8; k++)
            c = c[0] ? ((c >> 1) ^ 32'hEDB8_8320) : (c >> 1);
        return c;
    endfunction

    //--------------------------------------------------------------------------
    // Signals
    //--------------------------------------------------------------------------
    logic [13:0] local_word_addr;
    logic        wb_access;
    logic        bus_busy;

    // control / config registers
    logic        ctrl_rx_irq_en;
    logic        ctrl_tx_irq_en;
    logic        ctrl_xfer_irq_en;
    logic        ctrl_mbox_irq_en;
    logic        ctrl_attn;
    logic        ctrl_attn_auto;
    logic        rx_flush;			// one-cycle pulses
    logic        tx_flush;
    logic [15:0] user_reg;
    logic [15:0] rx_thresh;
    logic [15:0] tx_thresh;

    // sticky flags
    logic        err_overrun;
    logic        err_frag;
    logic        err_underrun;
    logic        xfer_done;
    logic        mbox_flag;

    // SPI engine
    logic        spi_cs_active;
    logic        spi_start, spi_end, spi_frag;
    logic        spi_tx_load, spi_tx_commit;
    logic        spi_qread;			// quad read transaction
    logic        spi_rx_valid;
    logic [7:0]  spi_rx_byte;
    logic [7:0]  tx_next;			// byte the engine loads next

    // transaction state
    logic [3:0]  rx_idx;			// MOSI byte index, saturates at HDR_LEN
    logic [3:0]  tx_idx;			// index of the byte in tx_next, saturates at HDR_LEN
    logic [7:0]  cmd;
    logic [23:0] mbox_sh;
    logic [31:0] mailbox;
    logic [31:0] wr_count;			// payload bytes in this WRITE
    logic [31:0] last_len;
    logic [15:0] xfer_cnt;
    logic        loaded_from_hold;	// the byte now on the wire came from tx_hold
    logic [15:0] rd_count;			// READ payload bytes loaded this transaction

    // header snapshot (tracks live values while CS# is high)
    logic [7:0]  snap_flags;
    logic [15:0] snap_rx_free;
    logic [15:0] snap_tx_avail;
    logic [15:0] snap_user;

    // TX FIFO + one-byte output stage (first-word-fall-through)
    logic        tx_wr, tx_rd, tx_full, tx_empty;
    logic [7:0]  tx_din, tx_dout;
    logic [TX_LG:0] tx_level;
    logic [7:0]  tx_hold;
    logic        tx_hold_valid;
    logic        tx_fetch;			// FIFO read in flight to tx_hold
    logic        tx_pop;			// tx_hold consumed by the ESP32
    logic [16:0] tx_avail;

    // RX FIFO
    logic        rx_wr, rx_rd, rx_full, rx_empty;
    logic [7:0]  rx_dout;
    logic [RX_LG:0] rx_level;
    logic [16:0] rx_free;
    logic        rx_payload;		// this MOSI byte is WRITE payload

    // bus write -> TX FIFO sequencer
    logic [2:0]  wpend_cnt;			// bytes still to push
    logic [31:0] wpend_word;

    // bus read <- RX FIFO sequencer
    logic [2:0]  pop_left;			// pops still to issue
    logic [2:0]  cap_left;			// bytes still to capture
    logic [2:0]  cap_idx;
    logic        cap_valid;			// rx_dout holds a popped byte this cycle
    logic [47:0] rd_word;			// up to 6 bytes (RXPIX888)
    logic [47:0] rd_word_next;
    logic        rd_swap;			// RXPIX32: swap the bytes of each half
    logic        rd_888;			// RXPIX888: two RGB888 pixels -> two RGB565
    logic [31:0] rd_out;			// the word returned to the bus

    // CRC-32 and downscaler
    logic [31:0] rx_crc;			// running, not inverted
    logic        ds_start, ds_en, ds_depth24, ds_done;
    logic [13:0] ds_count;
    logic        ds_valid;			// one byte into the downscaler
    logic [7:0]  ds_byte;

    // JPEG decoder (v2.2)
    logic        jp_mode, jp_pixout;		// DSCTRL.JPEG / PIXOUT
    logic [23:0] jp_len;			// ESP_JPEGLEN
    logic [23:0] jp_cnt;			// bytes given to the decoder
    logic        jp_pop;			// RX FIFO read for the decoder
    logic        jp_fetch;			// that read's byte is on rx_dout
    logic        jp_hold_valid;
    logic [7:0]  jp_hold;
    logic        jp_in_ready;
    logic        jo_valid, jo_ready;		// decoded RGB565 bytes
    logic [7:0]  jo_byte;
    logic        jp_done, jp_error;
    logic [15:0] jp_width, jp_height;

    // the FIFO the CPU reads: RX FIFO, or the pixel FIFO in JPEG mode
    logic        cpu_rd;
    logic [7:0]  cpu_dout;
    logic [16:0] cpu_level;
    logic        cpu_empty, cpu_full;
    logic        pix_wr, pix_rd, pix_full, pix_empty;
    logic [7:0]  pix_dout;
    logic [PIX_LG:0] pix_level;

    // interrupts
    logic        rx_irq;
    logic        tx_irq;

    //--------------------------------------------------------------------------
    // Address decode
    //--------------------------------------------------------------------------
    assign local_word_addr = i_wb_addr[15:2];
    assign wb_access       = i_wb_cyc && i_wb_stb;
    assign bus_busy        = (wpend_cnt != 0) || (pop_left != 0) || (cap_left != 0);

    //--------------------------------------------------------------------------
    // FIFO data paths driven by the bus sequencers
    //--------------------------------------------------------------------------
    assign tx_wr  = (wpend_cnt != 0) && !tx_full;
    assign tx_din = wpend_word[7:0];

    // CPU reads: the RX FIFO, or in JPEG mode the decoded-pixel FIFO (the
    // mode cannot change while a read is in flight: DSCTRL waits for !bus_busy)
    assign cpu_rd    = (pop_left != 0);	// count is guaranteed: only this logic pops
    assign rx_rd     = jp_mode ? jp_pop : cpu_rd;
    assign pix_rd    = jp_mode && cpu_rd;
    assign cpu_dout  = jp_mode ? pix_dout : rx_dout;
    assign cpu_level = jp_mode ? 17'(pix_level) : 17'(rx_level);
    assign cpu_empty = jp_mode ? pix_empty : rx_empty;
    assign cpu_full  = jp_mode ? pix_full : rx_full;

    always_comb begin
        rd_word_next = rd_word;
        rd_word_next[8*cap_idx +: 8] = cpu_dout;
    end

    // Bus word for the read registers.  RXPIX888: bytes R0 G0 B0 R1 G1 B1 in
    // [7:0] .. [47:40]; each pixel keeps the top 5/6/5 bits (RGB565).
    always_comb begin
        if (rd_888)
            rd_out = {rd_word_next[31:27], rd_word_next[39:34], rd_word_next[47:43],
                      rd_word_next[7:3],   rd_word_next[15:10], rd_word_next[23:19]};
        else if (rd_swap)
            rd_out = {rd_word_next[23:16], rd_word_next[31:24],
                      rd_word_next[7:0],   rd_word_next[15:8]};
        else
            rd_out = rd_word_next[31:0];
    end

    //--------------------------------------------------------------------------
    // Wishbone register logic
    //--------------------------------------------------------------------------
    always_ff @(posedge i_clk) begin
        if (i_reset) begin
            o_wb_ack         <= 1'b0;
            o_wb_data        <= 32'h0;
            ctrl_rx_irq_en   <= 1'b0;
            ctrl_tx_irq_en   <= 1'b0;
            ctrl_xfer_irq_en <= 1'b0;
            ctrl_mbox_irq_en <= 1'b0;
            ctrl_attn        <= 1'b0;
            ctrl_attn_auto   <= 1'b0;
            rx_flush         <= 1'b0;
            tx_flush         <= 1'b0;
            user_reg         <= 16'h0;
            rx_thresh        <= 16'd1;
            tx_thresh        <= 16'd0;
            err_overrun      <= 1'b0;
            err_frag         <= 1'b0;
            err_underrun     <= 1'b0;
            xfer_done        <= 1'b0;
            mbox_flag        <= 1'b0;
            wpend_cnt        <= '0;
            wpend_word       <= '0;
            pop_left         <= '0;
            cap_left         <= '0;
            cap_idx          <= '0;
            cap_valid        <= 1'b0;
            rd_word          <= '0;
            rd_swap          <= 1'b0;
            rd_888           <= 1'b0;
            rx_crc           <= 32'hFFFF_FFFF;
            ds_start         <= 1'b0;
            ds_en            <= 1'b0;
            ds_depth24       <= 1'b0;
            jp_mode          <= 1'b0;
            jp_pixout        <= 1'b0;
            jp_len           <= '0;
        end
        else begin
            o_wb_ack  <= 1'b0;
            rx_flush  <= 1'b0;
            tx_flush  <= 1'b0;
            ds_start  <= 1'b0;
            cap_valid <= cpu_rd;

            // CRC over every byte stored in the RX FIFO (a restart below wins)
            if (rx_wr)
                rx_crc <= crc32_byte(rx_crc, spi_rx_byte);

            // ---- write sequencer: one byte per cycle into the TX FIFO ----
            // A TXDATA/TXDATA32 write loads wpend_word/wpend_cnt; the bytes go
            // in low byte first and the ACK is given with the last one.
            if (tx_wr) begin
                wpend_word <= {8'h00, wpend_word[31:8]};
                wpend_cnt  <= wpend_cnt - 3'd1;
                if (wpend_cnt == 3'd1)
                    o_wb_ack <= 1'b1;
            end

            // ---- read sequencer: pop, then capture one cycle later ----
            // A multi-byte read (RXDATA32 / RXPIX32: 4 bytes, RXPIX888: 6)
            // pops one byte per clock (pop_left) and, because the FIFO output
            // is registered, stores each byte one clock later into rd_word
            // (cap_left / cap_idx).  The ACK carries the assembled word.
            if (cpu_rd)
                pop_left <= pop_left - 3'd1;

            if (cap_valid) begin
                rd_word  <= rd_word_next;
                cap_idx  <= cap_idx + 3'd1;
                cap_left <= cap_left - 3'd1;
                if (cap_left == 3'd1) begin
                    o_wb_ack  <= 1'b1;
                    o_wb_data <= rd_out;
                end
            end

            // ---- new bus request ----
            if (wb_access && !bus_busy) begin
                if (i_wb_we) begin
                    case (local_word_addr)
                        REG_TXDATA: begin
                            wpend_word <= {24'h0, i_wb_data[7:0]};
                            wpend_cnt  <= 3'd1;
                        end
                        REG_TXDATA32: begin
                            wpend_word <= i_wb_data;
                            wpend_cnt  <= 3'd4;
                        end
                        default: begin
                            o_wb_ack <= 1'b1;
                            case (local_word_addr)
                                REG_CTRL: begin
                                    ctrl_rx_irq_en   <= i_wb_data[0];
                                    ctrl_tx_irq_en   <= i_wb_data[1];
                                    ctrl_xfer_irq_en <= i_wb_data[2];
                                    ctrl_mbox_irq_en <= i_wb_data[3];
                                    rx_flush         <= i_wb_data[4];
                                    tx_flush         <= i_wb_data[5];
                                    ctrl_attn        <= i_wb_data[6];
                                    ctrl_attn_auto   <= i_wb_data[7];
                                end
                                REG_STATUS: begin
                                    if (i_wb_data[16]) err_overrun  <= 1'b0;
                                    if (i_wb_data[17]) err_frag     <= 1'b0;
                                    if (i_wb_data[18]) err_underrun <= 1'b0;
                                    if (i_wb_data[19]) xfer_done    <= 1'b0;
                                    if (i_wb_data[20]) mbox_flag    <= 1'b0;
                                end
                                REG_USER:     user_reg  <= i_wb_data[15:0];
                                REG_RXTHRESH: rx_thresh <= i_wb_data[15:0];
                                REG_TXTHRESH: tx_thresh <= i_wb_data[15:0];
                                REG_RXCRC:    rx_crc    <= 32'hFFFF_FFFF;
                                REG_DSCTRL: begin
                                    ds_en      <= i_wb_data[0];
                                    ds_depth24 <= i_wb_data[1];
                                    jp_mode    <= JPEG && i_wb_data[2];
                                    jp_pixout  <= JPEG && i_wb_data[3];
                                    ds_start   <= 1'b1;
                                end
                                REG_JPEGLEN:  jp_len    <= i_wb_data[23:0];
                                default: ;	// read-only or unmapped - ignore
                            endcase
                        end
                    endcase
                end
                else begin
                    // Remember the output format for this read (see rd_out).
                    rd_swap <= (local_word_addr == REG_RXPIX32);
                    rd_888  <= (local_word_addr == REG_RXPIX888);
                    case (local_word_addr)
                        REG_RXDATA: begin
                            if (cpu_empty) begin
                                o_wb_ack  <= 1'b1;
                                o_wb_data <= 32'h8000_0000;
                            end
                            else begin
                                pop_left <= 3'd1;
                                cap_left <= 3'd1;
                                cap_idx  <= '0;
                                rd_word  <= '0;
                            end
                        end
                        REG_RXDATA32, REG_RXPIX32: begin
                            if (cpu_level < 4) begin
                                o_wb_ack     <= 1'b1;
                                o_wb_data    <= 32'h0;
                                err_underrun <= 1'b1;
                            end
                            else begin
                                pop_left <= 3'd4;
                                cap_left <= 3'd4;
                                cap_idx  <= '0;
                                rd_word  <= '0;
                            end
                        end
                        REG_RXPIX888: begin
                            if (cpu_level < 6) begin
                                o_wb_ack     <= 1'b1;
                                o_wb_data    <= 32'h0;
                                err_underrun <= 1'b1;
                            end
                            else begin
                                pop_left <= 3'd6;
                                cap_left <= 3'd6;
                                cap_idx  <= '0;
                                rd_word  <= '0;
                            end
                        end
                        default: begin
                            o_wb_ack <= 1'b1;
                            case (local_word_addr)
                                REG_CTRL:     o_wb_data <= {24'h0, ctrl_attn_auto, ctrl_attn,
                                                            2'b00, ctrl_mbox_irq_en, ctrl_xfer_irq_en,
                                                            ctrl_tx_irq_en, ctrl_rx_irq_en};
                                REG_STATUS:   o_wb_data <= {11'h0, mbox_flag, xfer_done,
                                                            err_underrun, err_frag, err_overrun,
                                                            6'h0, tx_irq, rx_irq,
                                                            o_irq, 1'b0, ESP_ATTN, spi_cs_active,
                                                            tx_full, (tx_avail == 0), cpu_full, !cpu_empty};
                                REG_USER:     o_wb_data <= {16'h0, user_reg};
                                REG_LEVEL:    o_wb_data <= {tx_avail[15:0], cpu_level[15:0]};
                                REG_RXTHRESH: o_wb_data <= {16'h0, rx_thresh};
                                REG_MAILBOX:  o_wb_data <= mailbox;
                                REG_TXTHRESH: o_wb_data <= {16'h0, tx_thresh};
                                REG_XFERCNT:  o_wb_data <= {16'h0, xfer_cnt};
                                REG_ID:       o_wb_data <= ESP_ID_VALUE;
                                REG_FIFOSZ:   o_wb_data <= {16'(TX_DEPTH), 16'(RX_DEPTH)};
                                REG_LASTLEN:  o_wb_data <= last_len;
                                REG_RXCRC:    o_wb_data <= ~rx_crc;
                                REG_DSCTRL:   o_wb_data <= {20'h0, JPEG, jp_error, jp_done, ds_done,
                                                            4'h0, jp_pixout, jp_mode, ds_depth24, ds_en};
                                REG_JPEGLEN:  o_wb_data <= {8'h0, jp_len};
                                REG_JPEGCNT:  o_wb_data <= {8'h0, jp_cnt};
                                REG_JPEGSIZE: o_wb_data <= {jp_height, jp_width};
                                REG_DSCOUNT:  o_wb_data <= {18'h0, ds_count};
                                default:      o_wb_data <= 32'h0;
                            endcase
                        end
                    endcase
                end
            end

            // ---- SPI events (placed last so a new event wins over a clear) ----
            if (spi_rx_valid && rx_payload && rx_full)        err_overrun <= 1'b1;
            if (spi_frag)                                     err_frag    <= 1'b1;
            if (spi_end && cmd[CMD_WRITE] && (wr_count != 0)) xfer_done   <= 1'b1;
            if (spi_rx_valid && (rx_idx == 4'd7) && cmd[CMD_MAILBOX])
                                                              mbox_flag   <= 1'b1;
        end
    end

    //--------------------------------------------------------------------------
    // SPI byte engine
    //--------------------------------------------------------------------------
    esp_spi_slave u_spi (
        .i_clk       (i_clk),
        .i_rst       (i_reset),
        .i_sclk      (ESP_SCLK),
        .i_cs_n      (ESP_CS_N),
        .i_mosi      (ESP_MOSI),
        .i_io1       (ESP_IO1),
        .i_io2       (ESP_IO2),
        .i_io3       (ESP_IO3),
        .o_miso      (ESP_MISO),
        .o_miso_oe   (ESP_MISO_OE),
        .o_io0       (ESP_IO0_OUT),
        .o_io2       (ESP_IO2_OUT),
        .o_io3       (ESP_IO3_OUT),
        .o_qoe       (ESP_QOE),
        .i_tx_byte   (tx_next),
        .o_cs_active (spi_cs_active),
        .o_start     (spi_start),
        .o_end       (spi_end),
        .o_frag      (spi_frag),
        .o_tx_load   (spi_tx_load),
        .o_tx_commit (spi_tx_commit),
        .o_rx_valid  (spi_rx_valid),
        .o_rx_byte   (spi_rx_byte),
        .o_quad      (),
        .o_qread     (spi_qread)
    );

    //--------------------------------------------------------------------------
    // Header snapshot: follows the live values while CS# is high and freezes
    // for the duration of a transaction.
    //--------------------------------------------------------------------------
    assign rx_free  = 17'(RX_DEPTH) - 17'(rx_level);
    assign tx_avail = 17'(tx_level) + 17'(tx_hold_valid) + 17'(tx_fetch);

    always_ff @(posedge i_clk) begin
        if (i_reset) begin
            snap_flags    <= '0;
            snap_rx_free  <= '0;
            snap_tx_avail <= '0;
            snap_user     <= '0;
        end
        else if (!spi_cs_active) begin
            snap_flags    <= {PROTO_VER, ESP_ATTN, err_overrun, rx_empty, (tx_avail != 0)};
            snap_rx_free  <= (rx_free  > 17'hFFFF) ? 16'hFFFF : rx_free[15:0];
            snap_tx_avail <= (tx_avail > 17'hFFFF) ? 16'hFFFF : tx_avail[15:0];
            snap_user     <= user_reg;
        end
    end

    //--------------------------------------------------------------------------
    // MISO byte selection.  READ payload is limited to the TX_AVAIL sent in
    // this transaction's header, so bytes queued by software mid-transaction
    // are never mixed in after filler bytes.
    //--------------------------------------------------------------------------
    logic tx_from_hold;
    assign tx_from_hold = cmd[CMD_READ] && tx_hold_valid && (rd_count < snap_tx_avail);

    always_comb begin
        if (!spi_cs_active)
            tx_next = HDR_SYNC;
        else begin
            case (tx_idx)
                4'd0:    tx_next = HDR_SYNC;
                4'd1:    tx_next = snap_flags;
                4'd2:    tx_next = snap_rx_free[15:8];
                4'd3:    tx_next = snap_rx_free[7:0];
                4'd4:    tx_next = snap_tx_avail[15:8];
                4'd5:    tx_next = snap_tx_avail[7:0];
                4'd6:    tx_next = snap_user[15:8];
                4'd7:    tx_next = snap_user[7:0];
                default: tx_next = tx_from_hold ? tx_hold : TX_FILL;
            endcase
        end
    end

    //--------------------------------------------------------------------------
    // Transaction state
    //--------------------------------------------------------------------------
    // rx_idx / tx_idx: position in the transaction (0-7 header, 8 = payload,
    // where they stay).  rx_payload: this received byte is WRITE payload.
    assign rx_payload = (rx_idx == 4'(HDR_LEN)) && cmd[CMD_WRITE];

    always_ff @(posedge i_clk) begin
        if (i_reset) begin
            rx_idx           <= '0;
            tx_idx           <= '0;
            cmd              <= '0;
            mbox_sh          <= '0;
            mailbox          <= '0;
            wr_count         <= '0;
            last_len         <= '0;
            xfer_cnt         <= '0;
            loaded_from_hold <= 1'b0;
            rd_count         <= '0;
        end
        else begin
            if (spi_start) begin
                rx_idx   <= '0;
                cmd      <= '0;
                wr_count <= '0;
                rd_count <= '0;
            end
            else if (spi_rx_valid) begin
                if (rx_idx != 4'(HDR_LEN))
                    rx_idx <= rx_idx + 4'd1;

                // a quad write has no header: payload follows the command byte
                if ((rx_idx == 4'd0) && spi_rx_byte[CMD_QUAD])
                    rx_idx <= 4'(HDR_LEN);

                // Header bytes: 0 = CMD, 4-7 = MAILBOX (big-endian).
                case (rx_idx)
                    4'd0: cmd <= spi_rx_byte;
                    4'd4, 4'd5, 4'd6: mbox_sh <= {mbox_sh[15:0], spi_rx_byte};
                    4'd7: if (cmd[CMD_MAILBOX]) mailbox <= {mbox_sh, spi_rx_byte};
                    default: ;
                endcase

                if (rx_payload)
                    wr_count <= wr_count + 32'd1;
            end

            // the start strobe is also a load strobe (byte 0 was preloaded)
            if (!spi_cs_active)
                tx_idx <= '0;
            else if (spi_tx_load) begin
                if (tx_idx != 4'(HDR_LEN))
                    tx_idx <= tx_idx + 4'd1;
                loaded_from_hold <= (tx_idx == 4'(HDR_LEN)) && tx_from_hold;
                if ((tx_idx == 4'(HDR_LEN)) && (rd_count != 16'hFFFF))
                    rd_count <= rd_count + 16'd1;
            end

            if (spi_end) begin
                xfer_cnt         <= xfer_cnt + 16'd1;
                loaded_from_hold <= 1'b0;
                if (cmd[CMD_WRITE] && (wr_count != 0))
                    last_len <= wr_count;
            end
        end
    end

    //--------------------------------------------------------------------------
    // FIFOs
    //--------------------------------------------------------------------------
    assign rx_wr = spi_rx_valid && rx_payload && !rx_full;	// dropped (OVERRUN) when full

    lcd_fifo #(
        .W  (8),
        .LG (TX_LG)
    ) u_tx_fifo (
        .i_clk   (i_clk),
        .i_rst   (i_reset),
        .i_clr   (tx_flush),
        .i_wr    (tx_wr),
        .i_din   (tx_din),
        .i_rd    (tx_rd),
        .o_dout  (tx_dout),
        .o_full  (tx_full),
        .o_empty (tx_empty),
        .o_level (tx_level)
    );

    lcd_fifo #(
        .W  (8),
        .LG (RX_LG)
    ) u_rx_fifo (
        .i_clk   (i_clk),
        .i_rst   (i_reset),
        .i_clr   (rx_flush),
        .i_wr    (rx_wr),
        .i_din   (spi_rx_byte),
        .i_rd    (rx_rd),
        .o_dout  (rx_dout),
        .o_full  (rx_full),
        .o_empty (rx_empty),
        .o_level (rx_level)
    );

    //--------------------------------------------------------------------------
    // TX output stage: keeps the next byte for the ESP32 in tx_hold so it can
    // be shown on MISO without a FIFO read in the critical path.  The byte is
    // removed when the ESP32 clocks its first bit (commit); in a quad read,
    // when it is loaded (two clocks per byte leave no time to wait).
    //--------------------------------------------------------------------------
    assign tx_pop = spi_qread ? (spi_tx_load && (tx_idx == 4'(HDR_LEN)) && tx_from_hold)
                              : (spi_tx_commit && loaded_from_hold && tx_hold_valid);
    assign tx_rd  = !tx_empty && !tx_fetch && (!tx_hold_valid || tx_pop);

    always_ff @(posedge i_clk) begin
        if (i_reset || tx_flush) begin
            tx_hold_valid <= 1'b0;
            tx_fetch      <= 1'b0;
            tx_hold       <= '0;
        end
        else begin
            tx_fetch <= tx_rd;
            if (tx_fetch) begin
                tx_hold       <= tx_dout;
                tx_hold_valid <= 1'b1;
            end
            else if (tx_pop)
                tx_hold_valid <= 1'b0;
        end
    end

    //--------------------------------------------------------------------------
    // Downscaler: payload bytes -> 128x128 RGB888 CNN input
    //--------------------------------------------------------------------------
    // raw images: the payload bytes as they enter the RX FIFO; JPEG: the
    // decoded RGB565 bytes (at most one per clock, which esp_downscale takes)
    // camera (v2.3): wb_camera's RGB565 bytes while it owns the downscaler
    assign ds_valid = i_ext_ds_sel ? i_ext_ds_valid :
                      jp_mode      ? (jo_valid && jo_ready) : rx_wr;
    assign ds_byte  = i_ext_ds_sel ? i_ext_ds_byte :
                      jp_mode      ? jo_byte : spi_rx_byte;

    esp_downscale u_ds (
        .i_clk     (i_clk),
        .i_rst     (i_reset),
        .i_start   (ds_start),
        .i_enable  (ds_en),
        .i_depth24 (ds_depth24 && !jp_mode && !i_ext_ds_sel),
        .i_valid   (ds_valid),
        .i_byte    (ds_byte),
        .o_we      (o_ds_we),
        .o_word    (o_ds_word),
        .o_count   (ds_count),
        .o_done    (ds_done)
    );

    //--------------------------------------------------------------------------
    // JPEG decoder (v2.2): RX FIFO -> jpeg_rx -> downscaler and/or pixel FIFO
    //--------------------------------------------------------------------------
    generate
    if (JPEG) begin : g_jpeg
        // RX FIFO -> one-byte holding register -> decoder.  One FIFO read at
        // a time (about one byte per 3 clocks, 33 MB/s at 100 MHz), and
        // never past the JPEG's length, so bytes after it stay in the FIFO.
        // Not in the ds_start cycle: jp_mode is already 1 then, but ds_start
        // clears jp_fetch/jp_cnt below, so a byte popped in that cycle would
        // be lost (it was: the first JPEG byte, whenever file bytes were
        // already waiting in the RX FIFO when the CPU started JPEG mode).
        assign jp_pop = jp_mode && !ds_start && !rx_empty && !jp_fetch && !jp_hold_valid &&
                        (jp_cnt != jp_len);

        always_ff @(posedge i_clk) begin
            if (i_reset || ds_start || rx_flush) begin
                jp_fetch      <= 1'b0;
                jp_hold_valid <= 1'b0;
                jp_hold       <= '0;
                jp_cnt        <= '0;
            end
            else begin
                jp_fetch <= jp_pop;
                if (jp_fetch) begin
                    jp_hold       <= rx_dout;
                    jp_hold_valid <= 1'b1;
                end
                else if (jp_hold_valid && jp_in_ready) begin
                    jp_hold_valid <= 1'b0;
                    jp_cnt        <= jp_cnt + 24'd1;
                end
            end
        end

        // decoded bytes: the downscaler never stalls; the pixel FIFO may
        assign jo_ready = !jp_pixout || !pix_full;
        assign pix_wr   = jp_mode && jp_pixout && jo_valid && !pix_full;

        jpeg_rx #(
            .MAXW                 (320),
            .NSTRIPS              (2),
            .SUPPORT_WRITABLE_DHT (1)
        ) u_jpeg (
            .i_clk    (i_clk),
            .i_rst    (i_reset),
            .i_start  (ds_start && jp_mode),
            .i_valid  (jp_hold_valid),
            .o_ready  (jp_in_ready),
            .i_byte   (jp_hold),
            .i_last   (jp_cnt == jp_len - 24'd1),
            .o_valid  (jo_valid),
            .i_ready  (jo_ready),
            .o_byte   (jo_byte),
            .o_done   (jp_done),
            .o_error  (jp_error),
            .o_width  (jp_width),
            .o_height (jp_height)
        );

        lcd_fifo #(
            .W  (8),
            .LG (PIX_LG)
        ) u_pix_fifo (
            .i_clk   (i_clk),
            .i_rst   (i_reset),
            .i_clr   (rx_flush || (ds_start && jp_mode)),
            .i_wr    (pix_wr),
            .i_din   (jo_byte),
            .i_rd    (pix_rd),
            .o_dout  (pix_dout),
            .o_full  (pix_full),
            .o_empty (pix_empty),
            .o_level (pix_level)
        );
    end
    else begin : g_no_jpeg
        assign jp_pop        = 1'b0;
        assign jp_fetch      = 1'b0;
        assign jp_hold_valid = 1'b0;
        assign jp_hold       = '0;
        assign jp_cnt        = '0;
        assign jp_in_ready   = 1'b0;
        assign jo_valid      = 1'b0;
        assign jo_ready      = 1'b0;
        assign jo_byte       = '0;
        assign jp_done       = 1'b0;
        assign jp_error      = 1'b0;
        assign jp_width      = '0;
        assign jp_height     = '0;
        assign pix_wr        = 1'b0;
        assign pix_dout      = '0;
        assign pix_full      = 1'b0;
        assign pix_empty     = 1'b1;
        assign pix_level     = '0;
    end
    endgenerate

    //--------------------------------------------------------------------------
    // Attention output
    //--------------------------------------------------------------------------
    always_ff @(posedge i_clk) begin
        if (i_reset)
            ESP_ATTN <= 1'b0;
        else
            ESP_ATTN <= ctrl_attn || (ctrl_attn_auto && (tx_avail != 0));
    end

    //--------------------------------------------------------------------------
    // Interrupt
    //--------------------------------------------------------------------------
    assign rx_irq = !cpu_empty && (32'(cpu_level) >= 32'(rx_thresh));
    assign tx_irq = (32'(tx_avail) <= 32'(tx_thresh));
    assign o_irq  = (ctrl_rx_irq_en   && rx_irq)    ||
                    (ctrl_tx_irq_en   && tx_irq)    ||
                    (ctrl_xfer_irq_en && xfer_done) ||
                    (ctrl_mbox_irq_en && mbox_flag);

endmodule: wb_esp_spi
