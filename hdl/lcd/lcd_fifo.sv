/**
 * @file	lcd_fifo.sv
 * @brief	Single-clock FIFO for the LCD (ST7796S) transmit queue
 *
 * @date	16-Nov-2026
 * @version	1.0
 *
 * @detail
 * Simple synchronous FIFO intended to infer a single block RAM
 * (512 x 36 = one RAMB18 in 512x36 mode with the default parameters).
 *
 *   - i_wr pushes i_din when not full (writes while full are ignored)
 *   - i_rd pops one entry when not empty; o_dout is valid the cycle AFTER i_rd
 *     (registered read, standard BRAM behaviour - NOT first-word-fall-through)
 *   - i_clr synchronously empties the FIFO
 *   - o_level is the number of entries currently stored (0..DEPTH)
 */
 // SPDX-License-Identifier: MIT

`default_nettype wire

module lcd_fifo #(
    parameter int W  = 36,		// entry width
    parameter int LG = 9		// log2(depth)
) (
    input  logic          i_clk,
    input  logic          i_rst,
    input  logic          i_clr,

    input  logic          i_wr,
    input  logic [W-1:0]  i_din,

    input  logic          i_rd,
    output logic [W-1:0]  o_dout,

    output logic          o_full,
    output logic          o_empty,
    output logic [LG:0]   o_level
);

    (* ram_style = "block" *) logic [W-1:0] mem [0:(1<<LG)-1];

    logic [LG-1:0] wr_ptr, rd_ptr;
    logic [LG:0]   count;

    logic do_wr, do_rd;

    assign o_full  = (count == (LG+1)'(1 << LG));
    assign o_empty = (count == '0);
    assign o_level = count;

    assign do_wr = i_wr && !o_full;
    assign do_rd = i_rd && !o_empty;

    // memory (no reset so it maps to BRAM)
    always_ff @(posedge i_clk) begin
        if (do_wr)
            mem[wr_ptr] <= i_din;
        if (do_rd)
            o_dout <= mem[rd_ptr];
    end

    // pointers and occupancy
    always_ff @(posedge i_clk) begin
        if (i_rst || i_clr) begin
            wr_ptr <= '0;
            rd_ptr <= '0;
            count  <= '0;
        end
        else begin
            if (do_wr) wr_ptr <= wr_ptr + 1'b1;
            if (do_rd) rd_ptr <= rd_ptr + 1'b1;

            case ({do_wr, do_rd})
                2'b10:   count <= count + 1'b1;
                2'b01:   count <= count - 1'b1;
                default: count <= count;
            endcase
        end
    end

endmodule: lcd_fifo


/**
 * @brief	Two-clock FIFO for the LCD transmit queue (wb_lcd v1.3: the SPI
 *		engine runs on its own clock, 100 MHz or 80 MHz)
 *
 * @date	05-Dec-2026
 *
 * @detail
 * Gray-coded pointers with two-flop synchronizers; one RAMB18 (512 x 36).
 *   Write side (i_wclk): i_wr / o_full / o_wlevel as lcd_fifo.  o_wlevel and
 *     o_full are pessimistic for a few clocks after a read (the read pointer
 *     takes ~4 read clocks + 2 write clocks to arrive).
 *   Read side (i_rclk): i_rd / o_dout (valid the cycle after i_rd) / o_empty.
 *   Flush: i_flush (write-clock pulse, ignored while o_flushing) drops every
 *     entry written up to and including that cycle: the read pointer jumps to
 *     the write pointer of that moment.  o_rabort is high for the one read
 *     clock in which that happens (abort the reader then; reads are blocked).
 *     o_flushing stays high until the read side has done it and o_busy is
 *     valid again; o_flush_done pulses for one write clock at the end.
 *   o_busy (write clock): entries in the FIFO, or i_rbusy (the reader is
 *     still working), or a flush in progress.  The read pointer is held back
 *     two read clocks before it crosses, so i_rbusy (which rises as soon as
 *     the read side sees an entry) always arrives first: o_busy never drops
 *     between "FIFO emptied" and "reader busy".
 * Entries written after a flush survive it.
 */
module lcd_afifo #(
    parameter int W  = 36,
    parameter int LG = 9
) (
    input  logic          i_wclk,
    input  logic          i_wrst,		// write-clock reset
    input  logic          i_wr,
    input  logic [W-1:0]  i_din,
    output logic          o_full,
    output logic [LG:0]   o_wlevel,
    input  logic          i_flush,
    output logic          o_flushing,
    output logic          o_flush_done,
    output logic          o_busy,

    input  logic          i_rclk,
    input  logic          i_rrst,		// read-clock reset
    input  logic          i_rd,
    output logic [W-1:0]  o_dout,
    output logic          o_empty,
    output logic          o_rabort,
    input  logic          i_rbusy
);

    localparam int P = LG + 1;			// pointer width (one wrap bit)

    // Gray code: consecutive values differ in exactly one bit, so a pointer
    // sampled by the other clock mid-change reads as either the old or the
    // new value, never as an unrelated one.  b2g / g2b convert to and from
    // ordinary binary.
    function automatic logic [P-1:0] b2g(input logic [P-1:0] b);
        return b ^ (b >> 1);
    endfunction
    function automatic logic [P-1:0] g2b(input logic [P-1:0] g);
        logic [P-1:0] b;
        b[P-1] = g[P-1];
        for (int i = P - 2; i >= 0; i--) b[i] = b[i+1] ^ g[i];
        return b;
    endfunction

    (* ram_style = "block" *) logic [W-1:0] mem [0:(1<<LG)-1];

    // read-side signals (declared first: both sides use some)
    logic [P-1:0] rbin, rgray, rgray_d1, rgray_d2, wbin_r;
    (* ASYNC_REG = "TRUE" *) logic [P-1:0] wgray_s1, wgray_s2;
    (* ASYNC_REG = "TRUE" *) logic         freq_s1, freq_s2;
    logic         fseen, fack, fack_d1, fack_d2, rbusy_r, do_rd;
    logic [P-1:0] ahead;

    //--------------------------------------------------------------------------
    // write side
    //--------------------------------------------------------------------------
    // wbin/wgray: write pointer; rbin_w: read pointer as seen by the write
    // side; fptr: where the read pointer must jump on a flush; freq: flush
    // request toggle.
    logic [P-1:0] wbin, wgray, rbin_w, fptr;
    (* ASYNC_REG = "TRUE" *) logic [P-1:0] rgray_s1, rgray_s2;
    (* ASYNC_REG = "TRUE" *) logic         fack_s1, fack_s2, rbusy_s1, rbusy_s2;
    logic         freq, do_wr;

    assign o_wlevel = wbin - rbin_w;
    assign o_full   = o_wlevel[LG];		// == 2**LG
    assign do_wr    = i_wr && !o_full;

    always_ff @(posedge i_wclk) if (do_wr) mem[wbin[LG-1:0]] <= i_din;

    always_ff @(posedge i_wclk) begin
        if (i_wrst) begin
            wbin <= '0;  wgray <= '0;  rbin_w <= '0;  fptr <= '0;
            rgray_s1 <= '0;  rgray_s2 <= '0;
            fack_s1 <= 1'b0;  fack_s2 <= 1'b0;  rbusy_s1 <= 1'b0;  rbusy_s2 <= 1'b0;
            freq <= 1'b0;  o_flushing <= 1'b0;  o_flush_done <= 1'b0;
        end
        else begin
            rgray_s1 <= rgray_d2;  rgray_s2 <= rgray_s1;
            fack_s1  <= fack;      fack_s2  <= fack_s1;
            rbusy_s1 <= rbusy_r;   rbusy_s2 <= rbusy_s1;

            if (do_wr) begin
                wbin  <= wbin + 1'b1;
                wgray <= b2g(wbin + 1'b1);
            end

            // The read pointer jumps at a flush (many bits change at once),
            // so it is not followed while one is in progress.
            o_flush_done <= 1'b0;
            if (!o_flushing) begin
                rbin_w <= g2b(rgray_s2);
                if (i_flush) begin
                    fptr       <= wbin + P'(do_wr);
                    freq       <= ~freq;
                    o_flushing <= 1'b1;
                end
            end
            else if (fack_s2 == freq) begin
                o_flushing   <= 1'b0;
                o_flush_done <= 1'b1;
                rbin_w       <= g2b(rgray_s2);
            end
        end
    end

    assign o_busy = (wbin != rbin_w) || rbusy_s2 || o_flushing;

    //--------------------------------------------------------------------------
    // read side
    //--------------------------------------------------------------------------

    // Apply a flush once the write pointer has arrived here too (it is at or
    // past fptr; while it still lags, the difference wraps to > 2**LG).
    assign ahead    = wbin_r - fptr;
    assign o_rabort = (freq_s2 != fseen) && (ahead <= P'(1 << LG));
    assign o_empty  = (rbin == wbin_r);
    assign do_rd    = i_rd && !o_empty && !o_rabort;

    always_ff @(posedge i_rclk) if (do_rd) o_dout <= mem[rbin[LG-1:0]];

    always_ff @(posedge i_rclk) begin
        if (i_rrst) begin
            rbin <= '0;  rgray <= '0;  rgray_d1 <= '0;  rgray_d2 <= '0;  wbin_r <= '0;
            wgray_s1 <= '0;  wgray_s2 <= '0;  freq_s1 <= 1'b0;  freq_s2 <= 1'b0;
            fseen <= 1'b0;  fack <= 1'b0;  fack_d1 <= 1'b0;  fack_d2 <= 1'b0;  rbusy_r <= 1'b0;
        end
        else begin
            wgray_s1 <= wgray;  wgray_s2 <= wgray_s1;  wbin_r <= g2b(wgray_s2);
            freq_s1  <= freq;   freq_s2  <= freq_s1;

            if (o_rabort) begin
                rbin  <= fptr;
                rgray <= b2g(fptr);
                fseen <= freq_s2;
            end
            else if (do_rd) begin
                rbin  <= rbin + 1'b1;
                rgray <= b2g(rbin + 1'b1);
            end

            // busy leads the read pointer by two clocks (see the header);
            // the flush ack trails the jumped pointer the same way
            rbusy_r  <= i_rbusy || !o_empty || i_rd;
            rgray_d1 <= rgray;    rgray_d2 <= rgray_d1;
            fack_d1  <= fseen;    fack_d2  <= fack_d1;   fack <= fack_d2;
        end
    end

endmodule: lcd_afifo
