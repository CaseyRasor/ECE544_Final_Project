/**
 * @file	cam_dvp_rx.sv
 * @brief	DVP (8-bit parallel camera port) receiver, oversampled by the system clock
 *
 * @date	03-Dec-2026
 * @version	1.0
 *
 * @detail
 * Receives the OV5640's DVP output: PCLK, VSYNC, HREF and D[7:0] (the board's
 * D0-D7 = sensor Y2-Y9).  No camera pin can reach a clock network on the
 * Nexys A7 Pmods (see docs/camera-mode-plan.md), so PCLK is not used as a
 * clock: every input goes through a two-flop synchronizer on i_clk (100 MHz)
 * and a byte is taken when the synchronized PCLK shows its sampling edge.
 * Works for PCLK up to ~15-20 MHz (at least 3 i_clk cycles high and low).
 *
 * The OV5640 changes D, HREF and VSYNC on the PCLK edge opposite to the
 * sampling edge, so at the sampling edge the data has been stable for half a
 * PCLK period.  All inputs share the same synchronizer depth, so the sample
 * is taken 0-10 ns after the real edge; i_dly (0-3) moves it later by whole
 * i_clk cycles if the board wiring needs it.
 *
 * Bytes are paired into RGB565 pixels within each line (the pair restarts at
 * every line start), first byte = high byte unless i_swap is set.
 *
 * Frame start is one edge of VSYNC (i_vsync_pol picks which); either edge
 * works as long as no line is active while VSYNC is in its pulse, because
 * lines are counted from the frame start.  i_href_pol must be right: it
 * decides which bytes are image data.
 */
 // SPDX-License-Identifier: MIT

`default_nettype none

module cam_dvp_rx (
    input  wire logic        i_clk,
    input  wire logic        i_rst,

    // camera pins (asynchronous to i_clk)
    input  wire logic        i_pclk,
    input  wire logic        i_vsync,
    input  wire logic        i_href,
    input  wire logic [7:0]  i_d,

    // configuration (change only while no frame is being used)
    input  wire logic        i_vsync_pol,	// 0: frame starts on VSYNC rising, 1: on falling
    input  wire logic        i_href_pol,	// 0: HREF high = line data, 1: HREF low = line data
    input  wire logic        i_pclk_pol,	// 0: sample on PCLK rising, 1: on falling
    input  wire logic [1:0]  i_dly,		// sample 0-3 extra i_clk cycles after the edge
    input  wire logic        i_swap,		// 0: first byte is the high byte

    // events (one i_clk cycle)
    output logic             o_frame_start,	// VSYNC edge: new frame, line counter reset
    output logic             o_line_start,	// HREF became active
    output logic             o_line_end,	// HREF became inactive (o_last_w, o_lines updated)
    output logic             o_pclk_edge,	// a PCLK sampling edge (for the frequency meter)

    // pixel stream
    output logic             o_pix_valid,
    output logic [15:0]      o_pix,		// RGB565
    output logic [11:0]      o_x,		// column of o_pix within its line
    output logic [11:0]      o_y,		// line of o_pix within its frame

    // state
    output logic             o_vsync,		// synchronized VSYNC (pin level)
    output logic             o_href,		// synchronized HREF, active = 1
    output logic [11:0]      o_last_w,		// pixels in the last finished line
    output logic [11:0]      o_lines		// lines finished since the frame start
);

    //--------------------------------------------------------------------------
    // Synchronizers (2 flops) and a short history for the edge / delay taps
    //--------------------------------------------------------------------------
    (* ASYNC_REG = "TRUE" *) logic [1:0] pclk_s, vs_s, hr_s;
    (* ASYNC_REG = "TRUE" *) logic [7:0] d_s0, d_s1;
    logic       pclk_d;			// pclk_s[1] one cycle later
    logic [7:0] d_hist [0:3];		// d_hist[k] = d_s1 k cycles ago
    logic [3:0] edge_hist;		// edge_hist[k] = edge k cycles ago
    logic       vs_d, href_d;

    always_ff @(posedge i_clk) begin
        pclk_s <= {pclk_s[0], i_pclk};
        vs_s   <= {vs_s[0],   i_vsync};
        hr_s   <= {hr_s[0],   i_href};
        d_s0   <= i_d;
        d_s1   <= d_s0;
        pclk_d <= pclk_s[1];
    end

    // sampling edge of the synchronized PCLK
    logic pclk_edge;
    assign pclk_edge = i_pclk_pol ? (pclk_d && !pclk_s[1]) : (!pclk_d && pclk_s[1]);

    always_ff @(posedge i_clk) begin
        edge_hist <= {edge_hist[2:0], pclk_edge};
        d_hist[0] <= d_s1;
        d_hist[1] <= d_hist[0];
        d_hist[2] <= d_hist[1];
        d_hist[3] <= d_hist[2];
    end

    // tap 0 = this cycle's edge with this cycle's data; taps 1-3 delay the
    // edge and the data together, so the byte is always the one present
    // i_dly cycles after the edge.
    logic       take;
    logic [7:0] byte_in;
    always_comb begin
        case (i_dly)
            2'd0:    begin take = pclk_edge;    byte_in = d_s1;      end
            2'd1:    begin take = edge_hist[0]; byte_in = d_hist[0]; end
            2'd2:    begin take = edge_hist[1]; byte_in = d_hist[1]; end
            default: begin take = edge_hist[2]; byte_in = d_hist[2]; end
        endcase
    end

    //--------------------------------------------------------------------------
    // Frame / line framing
    //--------------------------------------------------------------------------
    // href_act: HREF in its active level (after the polarity setting)
    logic href_act, vs_now;
    assign href_act = hr_s[1] ^ i_href_pol;
    assign vs_now   = vs_s[1];
    assign o_vsync  = vs_now;
    assign o_href   = href_act;
    assign o_pclk_edge = pclk_edge;

    logic frame_start, line_start, line_end;
    assign frame_start = i_vsync_pol ? (vs_d && !vs_now) : (!vs_d && vs_now);
    assign line_start  = href_act && !href_d;
    assign line_end    = !href_act && href_d;

    logic        phase;			// 1: holding the first byte of a pixel
    logic [7:0]  first;
    logic [11:0] x, y;		// next pixel's column, current line

    always_ff @(posedge i_clk) begin
        o_frame_start <= 1'b0;
        o_line_start  <= 1'b0;
        o_line_end    <= 1'b0;
        o_pix_valid   <= 1'b0;

        if (i_rst) begin
            vs_d     <= 1'b0;
            href_d   <= 1'b0;
            phase    <= 1'b0;
            x        <= '0;
            y        <= '0;
            o_lines  <= '0;
            o_last_w <= '0;
            o_x      <= '0;
            o_y      <= '0;
            o_pix    <= '0;
        end
        else begin
            vs_d   <= vs_now;
            href_d <= href_act;

            if (frame_start) begin
                o_frame_start <= 1'b1;
                y       <= '0;
                o_lines <= '0;
            end

            if (line_start) begin
                o_line_start <= 1'b1;
                phase <= 1'b0;
                x     <= '0;
            end
            else if (line_end) begin
                o_line_end <= 1'b1;
                o_last_w   <= x;
                if (!frame_start) begin
                    y       <= y + 12'd1;
                    o_lines <= y + 12'd1;
                end
            end
            // A sampled byte inside a line: two bytes make one pixel.
            else if (take && href_act) begin
                if (!phase) begin
                    first <= byte_in;
                    phase <= 1'b1;
                end
                else begin
                    phase       <= 1'b0;
                    o_pix_valid <= 1'b1;
                    o_pix       <= i_swap ? {byte_in, first} : {first, byte_in};
                    o_x         <= x;
                    o_y         <= y;
                    x           <= x + 12'd1;
                end
            end
        end
    end

endmodule: cam_dvp_rx

`default_nettype wire
