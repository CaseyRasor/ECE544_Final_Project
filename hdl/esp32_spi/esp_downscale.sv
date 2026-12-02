/**
 * @file	esp_downscale.sv
 * @brief	320x320 -> 64x64 box-average downscaler for the ESP32 image stream
 *
 * @date	02-Dec-2026
 * @version	1.0
 *
 * @detail
 * Watches the image bytes as they enter the SPI link's RX FIFO and produces
 * the CNN input directly: every 5x5 block of the 320x320 image becomes one
 * RGB888 pixel of a 64x64 image, written out as 32-bit words (first byte in
 * [7:0]) in ascending order, 3072 words per image.  The result is bit-exact
 * with the MicroBlaze version (downscale_row() in
 * sw/apps/test_mbwb_esp_image_freertos.c):
 *
 *   RGB565 input  (2 bytes per pixel, high byte first): channels expanded to
 *                 8 bits as (v << 3) | (v >> 2) and (g << 2) | (g >> 4)
 *   RGB888 input  (3 bytes per pixel, R G B)
 *   output        (sum of 25 values + 12) / 25 per channel
 *
 * Restart with i_start (one cycle) before the image's first byte.  After
 * 320 rows further bytes are ignored and o_done is set.
 *
 * Resources: the 64 per-column block sums (3 x 13 bits) are a distributed
 * (LUT) RAM; no block RAM.  The divide by 25 is a multiply by 5243 and a
 * shift by 17 (exact for sums up to 6375).
 *
 * Rate: one image byte every >= 4 clocks.  Bytes arrive every 10 clocks or
 * more (quad SPI at 20 MHz).  A block of 5 pixels finishes every >= 40
 * clocks; its output takes 3 clocks.
 */
 // SPDX-License-Identifier: MIT

`default_nettype wire

module esp_downscale (
    input  logic        i_clk,
    input  logic        i_rst,

    input  logic        i_start,	// restart (one cycle)
    input  logic        i_enable,	// process bytes
    input  logic        i_depth24,	// 1: RGB888, 0: RGB565

    input  logic        i_valid,	// one image byte
    input  logic [7:0]  i_byte,

    output logic        o_we,		// one 32-bit CNN input word
    output logic [31:0] o_word,
    output logic [11:0] o_count,	// words written since i_start (0..3072)
    output logic        o_done		// all 320 rows seen
);

    localparam int IMG_W = 320;
    localparam int IMG_H = 320;
    localparam int BLK   = 5;
    localparam int OUT_W = IMG_W / BLK;		// 64

    //--------------------------------------------------------------------------
    // 1. bytes -> pixels (8-bit channels)
    //--------------------------------------------------------------------------
    logic [1:0]  byte_idx;
    logic [7:0]  b0, b1;
    logic        px_valid;
    logic [7:0]  px_r, px_g, px_b;
    logic        active;

    assign active = i_enable && !o_done;

    always_ff @(posedge i_clk) begin
        px_valid <= 1'b0;
        if (i_rst || i_start) begin
            byte_idx <= '0;
        end
        else if (i_valid && active) begin
            if (!i_depth24) begin
                if (byte_idx == 2'd0) begin
                    b0       <= i_byte;
                    byte_idx <= 2'd1;
                end
                else begin
                    // {b0, i_byte} = RRRRRGGG GGGBBBBB
                    px_r     <= {b0[7:3], b0[7:5]};
                    px_g     <= {b0[2:0], i_byte[7:5], b0[2:1]};
                    px_b     <= {i_byte[4:0], i_byte[4:2]};
                    px_valid <= 1'b1;
                    byte_idx <= 2'd0;
                end
            end
            else begin
                case (byte_idx)
                    2'd0:    begin b0 <= i_byte; byte_idx <= 2'd1; end
                    2'd1:    begin b1 <= i_byte; byte_idx <= 2'd2; end
                    default: begin
                        px_r     <= b0;
                        px_g     <= b1;
                        px_b     <= i_byte;
                        px_valid <= 1'b1;
                        byte_idx <= 2'd0;
                    end
                endcase
            end
        end
    end

    //--------------------------------------------------------------------------
    // 2. pixels -> 5-pixel block sums (registers), position counters
    //--------------------------------------------------------------------------
    logic [2:0]  sub;			// pixel within the block, 0..4
    logic [5:0]  bx;			// block column, 0..63
    logic [2:0]  ysub;			// row within the block row, 0..4
    logic [8:0]  y;				// image row, 0..319
    logic [10:0] sr, sg, sb;	// sums of up to 5 pixels (<= 1275)

    logic        blk_valid;
    logic [10:0] blk_r, blk_g, blk_b;
    logic [5:0]  blk_bx;
    logic        blk_first;		// first row of a block row: replace, not add
    logic        blk_last;		// last row of a block row: output

    always_ff @(posedge i_clk) begin
        blk_valid <= 1'b0;
        if (i_rst || i_start) begin
            sub    <= '0;
            bx     <= '0;
            ysub   <= '0;
            y      <= '0;
            sr     <= '0;
            sg     <= '0;
            sb     <= '0;
            o_done <= 1'b0;
        end
        else if (px_valid) begin
            if (sub == 3'(BLK - 1)) begin
                blk_valid <= 1'b1;
                blk_r     <= sr + 11'(px_r);
                blk_g     <= sg + 11'(px_g);
                blk_b     <= sb + 11'(px_b);
                blk_bx    <= bx;
                blk_first <= (ysub == 3'd0);
                blk_last  <= (ysub == 3'(BLK - 1));
                sr        <= '0;
                sg        <= '0;
                sb        <= '0;
                sub       <= '0;
                if (bx == 6'(OUT_W - 1)) begin
                    bx   <= '0;
                    ysub <= (ysub == 3'(BLK - 1)) ? 3'd0 : ysub + 3'd1;
                    if (y == 9'(IMG_H - 1))
                        o_done <= 1'b1;
                    y    <= y + 9'd1;
                end
                else
                    bx <= bx + 6'd1;
            end
            else begin
                sr  <= sr + 11'(px_r);
                sg  <= sg + 11'(px_g);
                sb  <= sb + 11'(px_b);
                sub <= sub + 3'd1;
            end
        end
    end

    //--------------------------------------------------------------------------
    // 3. column sums over 5 rows (distributed RAM, read-modify-write)
    //--------------------------------------------------------------------------
    (* ram_style = "distributed" *) logic [38:0] col_sum [0:OUT_W-1];	// {r, g, b} x 13 bits

    logic [38:0] col_q;
    logic [12:0] tot_r, tot_g, tot_b;
    logic        tot_valid;
    logic [12:0] fin_r, fin_g, fin_b;

    assign col_q = col_sum[blk_bx];
    assign tot_r = (blk_first ? 13'd0 : col_q[38:26]) + 13'(blk_r);
    assign tot_g = (blk_first ? 13'd0 : col_q[25:13]) + 13'(blk_g);
    assign tot_b = (blk_first ? 13'd0 : col_q[12:0])  + 13'(blk_b);

    always_ff @(posedge i_clk) begin
        if (blk_valid)
            col_sum[blk_bx] <= {tot_r, tot_g, tot_b};
    end

    always_ff @(posedge i_clk) begin
        tot_valid <= 1'b0;
        if (i_rst || i_start)
            tot_valid <= 1'b0;
        else if (blk_valid && blk_last) begin
            tot_valid <= 1'b1;
            fin_r     <= tot_r + 13'd12;
            fin_g     <= tot_g + 13'd12;
            fin_b     <= tot_b + 13'd12;
        end
    end

    //--------------------------------------------------------------------------
    // 4. divide by 25: (sum + 12) * 5243 >> 17
    //--------------------------------------------------------------------------
    logic        avg_valid;
    logic [25:0] prod_r, prod_g, prod_b;

    always_ff @(posedge i_clk) begin
        avg_valid <= 1'b0;
        if (i_rst || i_start)
            avg_valid <= 1'b0;
        else if (tot_valid) begin
            avg_valid <= 1'b1;
            prod_r    <= fin_r * 26'd5243;
            prod_g    <= fin_g * 26'd5243;
            prod_b    <= fin_b * 26'd5243;
        end
    end

    //--------------------------------------------------------------------------
    // 5. three output bytes -> 32-bit words, first byte in [7:0]
    //--------------------------------------------------------------------------
    logic [23:0] out_sh;		// bytes still to emit, next in [7:0]
    logic [1:0]  out_left;
    logic [1:0]  pack_idx;
    logic [23:0] pack;

    always_ff @(posedge i_clk) begin
        o_we <= 1'b0;
        if (i_rst || i_start) begin
            out_left <= '0;
            pack_idx <= '0;
            o_count  <= '0;
        end
        else begin
            if (avg_valid) begin
                out_sh   <= {prod_b[24:17], prod_g[24:17], prod_r[24:17]};
                out_left <= 2'd3;
            end
            else if (out_left != 2'd0) begin
                out_sh   <= {8'h00, out_sh[23:8]};
                out_left <= out_left - 2'd1;
                if (pack_idx == 2'd3) begin
                    o_word   <= {out_sh[7:0], pack};
                    o_we     <= 1'b1;
                    o_count  <= o_count + 12'd1;
                    pack_idx <= 2'd0;
                end
                else begin
                    pack[8*pack_idx +: 8] <= out_sh[7:0];
                    pack_idx              <= pack_idx + 2'd1;
                end
            end
        end
    end

endmodule: esp_downscale

`default_nettype wire
