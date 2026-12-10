// JPEG decoder output (8x8 blocks, any order within a 16-row strip) to a
// raster-order RGB565 byte stream.
//
// core_jpeg emits each pixel with its (x, y).  All pixels of one 16-row
// strip come out before any pixel of the next (4:2:0 MCUs are 16 rows tall,
// 4:4:4 and monochrome MCUs 8), so a ring of NSTRIPS strip buffers is enough:
//   - the write side stores pixels of strip ws at (y % 16) * MAXW + x of slot
//     ws % NSTRIPS, and marks the slot full after width * rows pixels;
//   - the read side sends full slots row by row, two bytes per pixel,
//     RGB565 high byte first: the byte order the ESP32 uses for raw RGB565,
//     so the bytes can go straight into esp_downscale (DEPTH24 = 0) or the
//     RX FIFO.
// The RAM holds two pixels per 32-bit word (even x in [15:0]), which maps onto
// 1K x 36 block RAMs: NSTRIPS * 16 * MAXW / 2 words (MAXW 320: 2.5 RAMB36 per
// strip).  core_jpeg sends each 8-pixel block row left to right, so pixel x+1
// (odd) always follows pixel x (even): the even one waits in a register and
// the pair is written as one word.  The image width must be even.
// NSTRIPS = 2 lets the decoder fill one strip while the other drains (no
// decoder stalls).  NSTRIPS = 1 halves the RAM; the decoder then waits about
// 2 * width * 16 clocks per strip while it drains.
// RGB565 is the top 5/6/5 bits (truncation), as the training data's
// to_rgb565() and the RXPIX888 register do.
// SPDX-License-Identifier: MIT

`default_nettype none

module jpeg_raster #(
    parameter int MAXW    = 320,	// widest image (pixels, even)
    parameter int NSTRIPS = 2		// 1 or 2 strip buffers
) (
    input  wire         i_clk,
    input  wire         i_rst,
    input  wire         i_start,	// new image: forget everything (one cycle)

    // from jpeg_core
    input  wire         i_px_valid,
    output wire         o_px_accept,
    input  wire  [15:0] i_width,
    input  wire  [15:0] i_height,
    input  wire  [15:0] i_x,
    input  wire  [15:0] i_y,
    input  wire  [7:0]  i_r,
    input  wire  [7:0]  i_g,
    input  wire  [7:0]  i_b,

    // raster RGB565 bytes, high byte first
    output wire         o_valid,
    input  wire         i_ready,
    output wire  [7:0]  o_byte,

    output logic        o_done,		// every row of the image sent
    output logic        o_error		// pixel outside MAXW / width, odd width, or out of strip order
);

    localparam int ROWW  = MAXW / 2;			// words per row
    localparam int SLOTW = 16 * ROWW;			// words per strip
    localparam int DEPTH = NSTRIPS * SLOTW;
    localparam int AW    = $clog2(DEPTH);
    localparam int SW    = (NSTRIPS > 1) ? $clog2(NSTRIPS) : 1;

    // Built from 1K x 32 banks (one RAMB36 each): inferred as one 5K-deep
    // array, Vivado splits it into power-of-two pieces and uses 8 RAMB36.
    // (Needs DEPTH > 1024: true for MAXW >= 160 with one strip.)
    localparam int NB = (DEPTH + 1023) / 1024;

    logic [NSTRIPS-1:0] full;		// slot holds a complete strip not yet read

    //--------------------------------------------------------------------------
    // write side
    //--------------------------------------------------------------------------
    logic [11:0]   ws;			// strip being written
    logic [SW-1:0] ws_slot;
    logic [12:0]   wcount;		// pixels of strip ws written so far
    logic [12:0]   wtarget;		// pixels in strip ws (registered, see below)
    logic [15:0]   rows_left_w;		// image rows from strip ws down
    logic [15:0]   even_px;		// pixel x (even) waiting for pixel x+1
    logic [15:0]   even_x, even_y;

    // Strip size: changes only when a strip ends, so it is computed in two
    // register stages from rows_left_w (no multiply in the per-pixel path).
    // Strips are far longer than the two cycles it takes to settle.
    logic [4:0]    wrows_q;
    always_ff @(posedge i_clk) begin
        wrows_q <= (rows_left_w >= 16) ? 5'd16 : rows_left_w[4:0];
        wtarget <= 13'(i_width[8:0] * wrows_q);
    end

    // Back-pressure: the decoder waits while the slot it must write is
    // still full (not yet read out).
    wire wslot_free = !full[ws_slot];
    assign o_px_accept = wslot_free;
    wire wr = i_px_valid && wslot_free;
    wire [AW-1:0] waddr = AW'(ws_slot * SLOTW + i_y[3:0] * ROWW + i_x[15:1]);
    wire [15:0] wdata = {i_r[7:3], i_g[7:2], i_b[7:3]};
    // RGB888 -> RGB565 by truncation; strip_written = this is the strip's last pixel.
    wire strip_written = wr && (wcount + 13'd1 == wtarget);

    always_ff @(posedge i_clk) begin
        if (wr && !i_x[0]) begin
            even_px <= wdata;
            even_x  <= i_x;
            even_y  <= i_y;
        end
    end

    always_ff @(posedge i_clk) begin
        if (i_rst || i_start) begin
            ws          <= '0;
            ws_slot     <= '0;
            wcount      <= '0;
            rows_left_w <= 16'hFFFF;	// loaded from i_height with the first pixel
            o_error     <= 1'b0;
        end
        else if (wr) begin
            if (ws == 0 && wcount == 0)
                rows_left_w <= i_height;
            // Sanity checks: inside the image, even width, the current strip,
            // and each odd pixel right after its even partner.
            if (i_x >= MAXW || i_x >= i_width || i_width[0] || i_y[15:4] != ws ||
                (i_x[0] && (even_x != i_x - 16'd1 || even_y != i_y)))
                o_error <= 1'b1;
            if (strip_written) begin
                wcount      <= '0;
                ws          <= ws + 1'b1;
                ws_slot     <= (NSTRIPS == 1 || ws_slot == SW'(NSTRIPS - 1)) ? '0 : ws_slot + 1'b1;
                rows_left_w <= ((ws == 0 && wcount == 0) ? i_height : rows_left_w) - 16'd16;
            end
            else
                wcount <= wcount + 1'b1;
        end
    end

    //--------------------------------------------------------------------------
    // read side: the BRAM output holds a word (two pixels) until the next
    // read, so one read per word (issued while the previous word's last byte
    // goes out) gives one byte per clock.
    //--------------------------------------------------------------------------
    logic [SW-1:0] rs_slot;
    logic [15:0]   rows_left_r;		// image rows not yet read, from strip rs down
    logic [4:0]    rrow;		// row within the strip
    logic [7:0]    rx;			// next word of the row to read
    logic [AW-1:0] raddr;
    logic          q_valid;		// q holds a word
    logic [1:0]    byte_sel;		// next byte of q: 0 px0 high, 1 px0 low, 2 px1 high, 3 px1 low
    logic [31:0]   q;
    logic          started;		// height known

    wire [4:0] rrows = (rows_left_r >= 16) ? 5'd16 : rows_left_r[4:0];
    wire fire     = o_valid && i_ready;
    wire can_read = started && full[rs_slot];
    // issue: read the next word now (nothing held, or the held word's last
    // byte is leaving this clock).
    wire issue    = can_read && (!q_valid || (fire && byte_sel == 2'd3));
    wire last_wd  = (rx == i_width[8:1] - 8'd1);
    wire last_row = (rrow == rrows - 5'd1);

    assign o_valid = q_valid;
    assign o_byte  = q[8 * (byte_sel ^ 2'd1) +: 8];	// 1, 0, 3, 2: high byte first

    // one RAMB36 per bank; q = the output of the bank read last (it holds
    // until that bank's next read)
    logic [31:0]   bank_q [NB];
    logic [AW-11:0] rbank;
    for (genvar b = 0; b < NB; b++) begin : g_bank
        (* ram_style = "block" *) logic [31:0] bmem [0:1023];
        always_ff @(posedge i_clk) begin
            if (wr && i_x[0] && waddr[AW-1:10] == (AW-10)'(b))
                bmem[waddr[9:0]] <= {wdata, even_px};
            if (issue && raddr[AW-1:10] == (AW-10)'(b))
                bank_q[b] <= bmem[raddr[9:0]];
        end
    end
    always_ff @(posedge i_clk)
        if (issue) rbank <= raddr[AW-1:10];
    assign q = bank_q[rbank];

    always_ff @(posedge i_clk) begin
        if (i_rst || i_start) begin
            full        <= '0;
            rs_slot     <= '0;
            rows_left_r <= '0;
            rrow        <= '0;
            rx          <= '0;
            raddr       <= '0;
            q_valid     <= 1'b0;
            byte_sel    <= '0;
            started     <= 1'b0;
            o_done      <= 1'b0;
        end
        else begin
            if (wr && !started) begin
                started     <= 1'b1;
                rows_left_r <= i_height;
            end

            if (fire)
                byte_sel <= byte_sel + 2'd1;
            if (issue)
                q_valid <= 1'b1;
            else if (fire && byte_sel == 2'd3)
                q_valid <= 1'b0;

            if (issue) begin
                if (!last_wd) begin
                    rx    <= rx + 1'b1;
                    raddr <= raddr + 1'b1;
                end
                // End of a row: skip the unused part of the MAXW-wide row.
                else if (!last_row) begin
                    rx    <= '0;
                    rrow  <= rrow + 1'b1;
                    raddr <= raddr + AW'(ROWW) - AW'(i_width[8:1]) + 1'b1;
                end
                else begin
                    // last read of this strip: q keeps the word, so the
                    // writer may refill the slot now
                    rx          <= '0;
                    rrow        <= '0;
                    rs_slot     <= (NSTRIPS == 1 || rs_slot == SW'(NSTRIPS - 1)) ? '0 : rs_slot + 1'b1;
                    raddr       <= (NSTRIPS == 1 || rs_slot == SW'(NSTRIPS - 1)) ? '0 : AW'((rs_slot + 1) * SLOTW);
                    rows_left_r <= rows_left_r - 16'(rrows);
                end
            end

            // the slot flags (write sets, read clears; never the same slot
            // in the same cycle: the writer only fills a free slot)
            for (int s = 0; s < NSTRIPS; s++) begin
                if (strip_written && ws_slot == SW'(s)) full[s] <= 1'b1;
                if (issue && last_wd && last_row && rs_slot == SW'(s)) full[s] <= 1'b0;
            end

            if (started && rows_left_r == 0 && !q_valid)
                o_done <= 1'b1;
        end
    end

endmodule

`default_nettype wire
