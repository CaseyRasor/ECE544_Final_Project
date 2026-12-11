/**
 * @file	cam_testpattern.sv
 * @brief	Built-in DVP source: a moving colour-bar frame with camera timing
 *
 * @date	03-Dec-2026
 * @version	1.0
 *
 * @detail
 * Generates PCLK, VSYNC, HREF and D[7:0] the way an OV5640 does (data, HREF
 * and VSYNC change on the falling PCLK edge, sampled on the rising edge;
 * VSYNC high for the first two lines of each frame; HREF high = line data;
 * RGB565, high byte first).  wb_camera can feed it to the DVP receiver in
 * place of the camera pins (CAM_CTRL.TEST), so the whole camera path (LCD
 * live view, capture, CNN) can be tested without a camera.
 *
 * Picture (frame number f, column x, line y; i_h = frame height):
 *   y <  i_h-32 : 8 colour bars, 32 pixels wide, moving 2 pixels per frame:
 *                 bar = ((x + 2f) >> 5) & 7 -> white, yellow, cyan, green,
 *                 magenta, red, blue, black
 *   y >= i_h-32 : grey ramp, level = x[8:4] (RGB565 {x[8:4], x[8:3], x[8:4]})
 * pattern_pixel() below is the reference; the testbench uses the same formula.
 *
 * Timing (in PCLK cycles; PCLK = 100 MHz / (2 * (i_div+1))):
 *   line  = 2*i_w data bytes (HREF high) + i_hblank
 *   frame = i_vblank blank lines (VSYNC high in the first two) + i_h data lines
 */
 // SPDX-License-Identifier: MIT

`default_nettype none

module cam_testpattern (
    input  wire logic        i_clk,
    input  wire logic        i_rst,
    input  wire logic        i_en,		// 0: outputs idle low, counters reset

    input  wire logic [7:0]  i_div,		// PCLK half period = i_div+1 clocks
    input  wire logic [11:0] i_w,		// pixels per line
    input  wire logic [11:0] i_h,		// lines per frame
    input  wire logic [11:0] i_hblank,		// PCLK cycles of horizontal blanking
    input  wire logic [7:0]  i_vblank,		// blank lines per frame (>= 3)

    output logic             o_pclk,
    output logic             o_vsync,
    output logic             o_href,
    output logic [7:0]       o_d
);

    function automatic logic [15:0] pattern_pixel(input logic [11:0] x, input logic [11:0] y,
                                                   input logic [11:0] h, input logic [7:0] f);
        logic [11:0] xs;
        logic [15:0] bars [0:7];
        bars[0] = 16'hFFFF; bars[1] = 16'hFFE0; bars[2] = 16'h07FF; bars[3] = 16'h07E0;
        bars[4] = 16'hF81F; bars[5] = 16'hF800; bars[6] = 16'h001F; bars[7] = 16'h0000;
        xs = x + {3'd0, f, 1'b0};
        if (y + 12'd32 >= h)
            return {x[8:4], x[8:3], x[8:4]};
        return bars[xs[7:5]];
    endfunction

    logic [7:0]  div_cnt;	// i_clk cycles into the current PCLK half period
    logic [11:0] bcnt;		// PCLK cycle within the line (0 .. 2*w + hblank - 1)
    logic [11:0] line;		// line within the frame (0 .. vblank + h - 1)
    logic [7:0]  frame;		// frame counter (moves the bars)
    logic [15:0] pix;		// pixel being sent (its low byte goes out second)
    logic [11:0] px;		// pixel index of the next data byte pair
    logic [11:0] line_len;	// PCLK cycles per line
    logic [11:0] act_line;	// image line number (line minus the blank lines)
    logic        data_line;	// this line carries image data

    logic [15:0] next_pix;
    assign next_pix  = pattern_pixel(px, act_line, i_h, frame);
    assign line_len  = {i_w[10:0], 1'b0} + i_hblank;
    assign data_line = (line >= {4'd0, i_vblank});
    assign act_line  = line - {4'd0, i_vblank};

    always_ff @(posedge i_clk) begin
        if (i_rst || !i_en) begin
            div_cnt <= '0;
            o_pclk  <= 1'b0;
            o_vsync <= 1'b0;
            o_href  <= 1'b0;
            o_d     <= '0;
            bcnt    <= '0;
            line    <= '0;
            frame   <= '0;
            px      <= '0;
            pix     <= '0;
        end
        // Toggle PCLK every i_div+1 clocks; all outputs change on its falling edge.
        else if (div_cnt == i_div) begin
            div_cnt <= '0;
            o_pclk  <= !o_pclk;
            if (o_pclk) begin
                // falling edge: present the next byte / sync levels for cycle bcnt
                o_vsync <= (line < 12'd2);
                if (data_line && bcnt < {i_w[10:0], 1'b0}) begin
                    o_href <= 1'b1;
                    if (!bcnt[0]) begin
                        pix <= next_pix;
                        o_d <= next_pix[15:8];
                    end
                    else begin
                        o_d <= pix[7:0];
                        px  <= px + 12'd1;
                    end
                end
                else begin
                    o_href <= 1'b0;
                    o_d    <= '0;
                end

                // Advance the byte / line / frame counters.
                if (bcnt + 12'd1 >= line_len) begin
                    bcnt <= '0;
                    px   <= '0;
                    if (line + 12'd1 >= {4'd0, i_vblank} + i_h) begin
                        line  <= '0;
                        frame <= frame + 8'd1;
                    end
                    else begin
                        line <= line + 12'd1;
                    end
                end
                else begin
                    bcnt <= bcnt + 12'd1;
                end
            end
        end
        else begin
            div_cnt <= div_cnt + 8'd1;
        end
    end

endmodule: cam_testpattern

`default_nettype wire
