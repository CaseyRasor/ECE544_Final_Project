// JPEG bytes in, raster RGB565 bytes out: core_jpeg + jpeg_raster behind a
// byte interface, for the ESP32 link's JPEG mode.
//
// Input:  the JPEG file, one byte per handshake (i_valid / o_ready).  Mark the
//         final byte with i_last (software knows the payload length).
// Output: 320x320 (any size up to MAXW wide) as RGB565, high byte first, in
//         raster order: the same bytes the ESP32 sends for a raw RGB565 image,
//         so they can go straight into esp_downscale (DEPTH24 = 0) and/or the
//         RX FIFO.
//
// Works around four core_jpeg (commit bb03cce) problems without changing it:
//   1. inport_last makes jpeg_input accept a word after its first byte, which
//      can drop the image's closing FF D9.  last is never used; the final word
//      is padded with 00 bytes, which the core ignores after EOI.
//   2. jpeg_input decodes markers from the data bus without checking
//      inport_valid, so a stale word could fake one (e.g. FF D8).  The bus is
//      all zero whenever it is not valid (FF 00 is not a marker).
//   3. With SUPPORT_WRITABLE_DHT=1, jpeg_dht keeps Huffman state from the
//      previous image (symbol RAM pointer, empty code lengths).  The core is
//      reset by i_start, at the beginning of every image.
//   4. The core could decode a phantom block row below the image when EOI came
//      late (fixed in jpeg_mcu_id.v: it now stops at the frame height).  The
//      core may then leave the last few input bytes (e.g. FF D9) unread, so
//      once every row is out (o_done) the rest of the input is accepted and
//      dropped: the sender always gets to the end of its file.
//
// Supported input: baseline JPEG, 8-bit, YCbCr 4:2:0 or 4:4:4 or grayscale,
// no restart markers (browser canvas JPEGs).  Anything else decodes to
// garbage or never finishes, so software should time out on o_done.
// SPDX-License-Identifier: MIT

`default_nettype none

module jpeg_rx #(
    parameter int MAXW                 = 320,
    parameter int NSTRIPS              = 2,	// jpeg_raster strip buffers (1 or 2)
    parameter int SUPPORT_WRITABLE_DHT = 1	// Huffman tables from the image (browsers
						// may use optimized tables); 0: standard only
) (
    input  wire         i_clk,
    input  wire         i_rst,
    input  wire         i_start,	// new image (one cycle): resets everything

    input  wire         i_valid,
    output wire         o_ready,
    input  wire  [7:0]  i_byte,
    input  wire         i_last,		// with the final JPEG byte

    output wire         o_valid,
    input  wire         i_ready,
    output wire  [7:0]  o_byte,

    output wire         o_done,		// every pixel row sent
    output wire         o_error,	// unexpected pixel position (bad image)
    output wire  [15:0] o_width,	// from the image header (0 until known)
    output wire  [15:0] o_height
);

    // core reset: global reset or a new image (workaround 3)
    (* max_fanout = 64 *) logic core_rst;	// drives ~6k flip-flops: let synthesis replicate it
    always_ff @(posedge i_clk) core_rst <= i_rst || i_start;

    //--------------------------------------------------------------------------
    // bytes -> 32-bit words, first byte in [7:0] (workarounds 1 and 2)
    //--------------------------------------------------------------------------
    logic [31:0] word;
    logic [1:0]  nbytes;		// bytes already in `word`
    logic        word_full;		// `word` is offered to the core
    wire         word_accept;

    // after o_done: sink the rest of the file (see note 4 above)
    assign o_ready = (!word_full || o_done) && !core_rst && !i_start;

    always_ff @(posedge i_clk) begin
        if (i_rst || i_start) begin
            word      <= '0;
            nbytes    <= '0;
            word_full <= 1'b0;
        end
        else begin
            if (word_full && word_accept) begin
                word_full <= 1'b0;
                word      <= '0;
            end
            if (i_valid && o_ready && !o_done) begin
                word[8*nbytes +: 8] <= i_byte;
                nbytes              <= nbytes + 2'd1;
                if (nbytes == 2'd3 || i_last) begin
                    word_full <= 1'b1;		// unused bytes stay 00
                    nbytes    <= '0;
                end
            end
        end
    end

    //--------------------------------------------------------------------------
    // decoder and strip buffer
    //--------------------------------------------------------------------------
    wire        px_valid, px_accept, idle;
    wire [15:0] px_x, px_y;
    wire [7:0]  px_r, px_g, px_b;

    jpeg_core #(.SUPPORT_WRITABLE_DHT(SUPPORT_WRITABLE_DHT)) u_core (
        .clk_i             (i_clk),
        .rst_i             (core_rst),
        .inport_valid_i    (word_full),
        .inport_data_i     (word_full ? word : 32'h0),
        .inport_strb_i     (4'hF),
        .inport_last_i     (1'b0),
        .outport_accept_i  (px_accept),
        .inport_accept_o   (word_accept),
        .outport_valid_o   (px_valid),
        .outport_width_o   (o_width),
        .outport_height_o  (o_height),
        .outport_pixel_x_o (px_x),
        .outport_pixel_y_o (px_y),
        .outport_pixel_r_o (px_r),
        .outport_pixel_g_o (px_g),
        .outport_pixel_b_o (px_b),
        .idle_o            (idle)
    );

    jpeg_raster #(.MAXW(MAXW), .NSTRIPS(NSTRIPS)) u_raster (
        .i_clk      (i_clk),
        .i_rst      (i_rst),
        .i_start    (i_start),
        .i_px_valid (px_valid),
        .o_px_accept(px_accept),
        .i_width    (o_width),
        .i_height   (o_height),
        .i_x        (px_x),
        .i_y        (px_y),
        .i_r        (px_r),
        .i_g        (px_g),
        .i_b        (px_b),
        .o_valid    (o_valid),
        .i_ready    (i_ready),
        .o_byte     (o_byte),
        .o_done     (o_done),
        .o_error    (o_error)
    );

endmodule

`default_nettype wire
