// Streaming 320x320 to 128x128 area resize, with RGB565/RGB888 unpacking.
// Overlap weights use half-pixel units on both axes and round once by /25.
// The 128 RGB accumulators use distributed RAM. Output bytes are packed RGB
// in ascending order, first byte in bits [7:0]. No input frame buffer is needed.
// SPDX-License-Identifier: MIT
//
// How the 5:2 area resize works
// ------------------------------
// 320/128 = 2.5, so each output pixel covers 2.5 x 2.5 source pixels.
// Counting in half-pixel units, every group of 5 source pixels makes 2
// outputs: output A = 2*p0 + 2*p1 + 1*p2, output B = 1*p2 + 2*p3 + 2*p4
// (p2 straddles both).  Doing this along x and then along y gives weights
// summing to 5 x 5 = 25, so out = round(sum / 25).
//
// Pipeline (one stage per section below):
//   1. bytes -> 8-bit R,G,B pixel        (RGB565 expanded by bit replication)
//   2. horizontal: 5 pixels -> 2 column sums, per row
//   3. vertical:   accumulate column sums over 5 rows -> 2 output rows
//   4. divide by 25
//   5. pack R,G,B bytes into 32-bit words for the CNN image RAM
// The source sends pixels in raster order, one byte at a time, far slower
// than this clock, so each stage finishes long before the next pixel comes.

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
    output logic [13:0] o_count,	// words written since i_start (0..12288)
    output logic        o_done		// all 320 rows seen
);

    //--------------------------------------------------------------------------
    // 1. bytes -> pixels (8-bit channels)
    //--------------------------------------------------------------------------
    logic [1:0]  byte_idx;		// which byte of the current pixel comes next
    logic [7:0]  b0, b1;		// earlier bytes of the current pixel
    logic        px_valid;
    logic [7:0]  px_r, px_g, px_b;
    logic        active;

    // Bytes are ignored when disabled or after the last row.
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
                    // {b0, i_byte} = RRRRRGGG GGGBBBBB (big-endian RGB565).
                    // Widen to 8 bits by repeating the top bits in the
                    // low bits, so 0 -> 0 and full scale -> 255.
                    px_r     <= {b0[7:3], b0[7:5]};
                    px_g     <= {b0[2:0], i_byte[7:5], b0[2:1]};
                    px_b     <= {i_byte[4:0], i_byte[4:2]};
                    px_valid <= 1'b1;
                    byte_idx <= 2'd0;
                end
            end
            else begin
                // RGB888: three bytes R, G, B.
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
    // 2. horizontal sums (weights in half-pixel units, see header)
    //--------------------------------------------------------------------------
    // x_phase 0..4 = position within the 5-pixel group.  x_phase 2 finishes
    // output A (+1*p2) and starts B with 1*p2; x_phase 4 finishes B.  Every
    // other phase adds 2*p.  `column` counts output columns 0..127 in the
    // row; after column 127 is finished the next row starts.
    // Each five source pixels produce two horizontal sums with weights
    // (2,2,1) and (1,2,2). The center pixel belongs to both output columns.
    // y_phase is the same 0..4 position for rows; h_phase is the y_phase
    // that travels with each finished horizontal sum to stage 3.
    logic [2:0] x_phase, y_phase, h_phase;
    logic [6:0] column, h_column;
    logic [8:0] row;
    logic h_valid;		// one horizontal sum ready (h_sum, h_column, h_phase)
    logic [10:0] h_acc[3], h_sum[3];	// per channel; max 5*255 = 1275
    wire [7:0] pixel[3] = '{px_r, px_g, px_b};
    always_ff @(posedge i_clk) begin
        h_valid <= 1'b0;
        if (i_rst || i_start) begin
            x_phase <= 0;
            y_phase <= 0;
            column <= 0;
            row <= 0;
            o_done <= 0;
            for (int channel = 0; channel < 3; channel++) h_acc[channel] <= 0;
        end else if (px_valid) begin
            if (x_phase == 2 || x_phase == 4) begin
                h_valid <= 1'b1;
                h_column <= column;
                h_phase <= y_phase;
                column <= column + 1'b1;
                for (int channel = 0; channel < 3; channel++) begin
                    h_sum[channel] <= h_acc[channel] + (x_phase == 2 ? 11'(pixel[channel]) : 11'({pixel[channel], 1'b0}));
                    h_acc[channel] <= x_phase == 2 ? 11'(pixel[channel]) : 11'd0;
                end
            end else begin
                for (int channel = 0; channel < 3; channel++)
                    h_acc[channel] <= h_acc[channel] + 11'({pixel[channel], 1'b0});
            end
            x_phase <= x_phase == 4 ? 3'd0 : x_phase + 1'b1;
            if (x_phase == 4 && column == 127) begin
                y_phase <= y_phase == 4 ? 3'd0 : y_phase + 1'b1;
                row <= row + 1'b1;
                if (row == 319) o_done <= 1'b1;
            end
        end
    end

    //--------------------------------------------------------------------------
    // 3. vertical sums
    //--------------------------------------------------------------------------
    // The same weights apply vertically. Row phase 2 both finishes the
    // first output row and seeds the next. Each incoming row is processed
    // in order, so a single distributed RAM holds the column accumulators.
    // One partial vertical sum per output column: 3 channels x 13 bits.
    // Row phase 0 starts fresh (old contents ignored); phases 2 and 4 emit
    // an output pixel; phase 2 also stores 1*h_sum as the seed of the next
    // output row.
    (* ram_style = "distributed" *) logic [38:0] col_sum [0:127];
    wire [38:0] previous_sum = col_sum[h_column];
    logic [38:0] next_sum;
    wire [12:0] total[3];
    for (genvar channel = 0; channel < 3; channel++) begin : accumulate
        assign total[channel] = (h_phase == 0 ? 13'd0 : previous_sum[channel*13 +: 13]) +
            (h_phase == 2 ? 13'(h_sum[channel]) : 13'({h_sum[channel], 1'b0}));
        assign next_sum[channel*13 +: 13] = h_phase == 2 ? 13'(h_sum[channel]) : total[channel];
    end
    // fin_* = full 25-weight sum + 12 (12 = 25/2, rounds to nearest).
    logic tot_valid;
    logic [12:0] fin_r, fin_g, fin_b;
    always_ff @(posedge i_clk) begin
        tot_valid <= 1'b0;
        if (!i_rst && !i_start && h_valid) begin
            col_sum[h_column] <= next_sum;
            if (h_phase == 2 || h_phase == 4) begin
                tot_valid <= 1'b1;
                fin_r <= total[0] + 13'd12;
                fin_g <= total[1] + 13'd12;
                fin_b <= total[2] + 13'd12;
            end
        end
    end

    //--------------------------------------------------------------------------
    // 4. divide by 25: (sum + 12) * 5243 >> 17
    //    (5243 / 2^17 = 0.04000, i.e. 1/25, exact for the sums possible here;
    //    the shift is done by taking bits [24:17] in stage 5)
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
    logic [1:0]  out_left;		// bytes of out_sh still to emit
    logic [1:0]  pack_idx;		// bytes already in `pack` (0..3)
    logic [23:0] pack;			// first 3 bytes of the word being built

    always_ff @(posedge i_clk) begin
        o_we <= 1'b0;
        if (i_rst || i_start) begin
            out_left <= '0;
            pack_idx <= '0;
            o_count  <= '0;
        end
        else begin
            // A new pixel loads its R,G,B bytes; then one byte per clock is
            // added to the word, and every 4th byte writes the full word.
            // (4 bytes per word, 3 per pixel: words straddle pixels.)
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
                    o_count  <= o_count + 14'd1;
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
