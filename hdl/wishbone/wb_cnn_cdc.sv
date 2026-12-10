/**
 * @file	wb_cnn_cdc.sv
 * @brief	Runs wb_cnn (the MobileNet accelerator) on its own clock
 *
 * @date	02-Dec-2026
 * @version	1.0
 *
 * @detail
 * The CNN runs on i_cnn_clk (150 MHz from clk_wiz_0 clk_out4); the Wishbone
 * bus, the ESP32 link's downscaler and the interrupt controller run on i_clk
 * (100 MHz).  The clocks are treated as unrelated, and every crossing is here:
 *
 *  o Wishbone: one access at a time, toggle handshake.  The bus side latches
 *    the request (as wb_mux presents it: one-clock STB, CYC held until ACK)
 *    and flips req_tgl; the CNN side sees the flip through two flip-flops,
 *    runs the access on wb_cnn and flips ack_tgl with the read data held
 *    stable.  About 9 bus clocks per access plus wb_cnn's own (8 clocks for a
 *    PARAM_DATA read).  A request that arrives while one is in flight (only
 *    possible if the master dropped CYC) is queued, so the toggles never get
 *    out of step.  The ACK is dropped if the master gave up the cycle.
 *  o Image stream (i_px_we/i_px_word from esp_downscale): a 2-entry queue and
 *    a toggle handshake.  Each word arrives on the CNN side as a one-clock
 *    i_px_we.  The downscaler makes a word every ~100 bus clocks at most;
 *    a crossing takes ~6.
 *  o IRQ: level, two flip-flops.  It changes on the CNN side before the ACK
 *    of the access that changed it, so it has settled when the CPU sees ACK.
 *  o Reset: i_reset is synchronized into the CNN domain (assert and release).
 *
 * Toggle handshake in short: the sender holds its data registers steady and
 * inverts a single "toggle" bit.  Only that one bit crosses through a
 * two-flop synchronizer; the receiver notices "toggle != last seen", copies
 * the (by now long-stable) data registers, and answers with its own toggle.
 * Multi-bit data therefore never has to be synchronized bit by bit.
 *
 * The XDC limits the paths between the two clocks with set_max_delay
 * -datapath_only; the synchronizer flip-flops are ASYNC_REG.
 */

`default_nettype wire

module wb_cnn_cdc (
    input  wire        i_clk,		// bus clock
    input  wire        i_reset,		// bus-domain reset (active high)
    input  wire        i_cnn_clk,	// CNN clock

    input  wire        i_wb_cyc,
    input  wire        i_wb_stb,
    input  wire        i_wb_we,
    input  wire [31:0] i_wb_addr,
    input  wire [31:0] i_wb_data,
    input  wire [3:0]  i_wb_sel,
    output reg         o_wb_ack,
    output reg  [31:0] o_wb_data,

    output wire        o_irq,

    input  wire        i_px_we,		// bus domain
    input  wire [31:0] i_px_word
);
    // ------------------------------------------------------------------
    // CNN-domain reset
    // ------------------------------------------------------------------
    (* ASYNC_REG = "TRUE" *) reg [1:0] c_rst_sync = 2'b11;
    always @(posedge i_cnn_clk) c_rst_sync <= {c_rst_sync[0], i_reset};
    wire c_reset = c_rst_sync[1];

    // ------------------------------------------------------------------
    // Bus side
    // ------------------------------------------------------------------
    reg        b_req_tgl;		// flips once per request
    reg        b_busy;		// a request is in flight
    reg        b_q_v;		// queued request
    // r_*: the request handed to the CNN side (stable while b_busy);
    // q_*: one request waiting behind it.
    reg        r_we,  q_we;
    reg [31:0] r_addr, r_data, q_addr, q_data;
    reg [3:0]  r_sel, q_sel;
    reg [31:0] c_rdata;		// CNN side: read data, stable after ack_tgl flips
    reg        c_ack_tgl;
    (* ASYNC_REG = "TRUE" *) reg [1:0] b_ack_sync;
    reg        b_ack_seen;		// last ack toggle value acted on
    wire       b_ack_new = b_ack_sync[1] != b_ack_seen;

    always @(posedge i_clk) begin
        o_wb_ack <= 1'b0;
        b_ack_sync <= {b_ack_sync[0], c_ack_tgl};
        if (i_reset) begin
            b_req_tgl  <= 1'b0;
            b_busy     <= 1'b0;
            b_q_v      <= 1'b0;
            b_ack_seen <= b_ack_sync[1];
        end else begin
            if (b_ack_new) begin
                b_ack_seen <= b_ack_sync[1];
                o_wb_ack   <= i_wb_cyc;
                o_wb_data  <= c_rdata;
                b_busy     <= 1'b0;
            end
            if (!b_busy && b_q_v) begin		// start the queued request
                r_we <= q_we; r_addr <= q_addr; r_data <= q_data; r_sel <= q_sel;
                b_q_v     <= 1'b0;
                b_busy    <= 1'b1;
                b_req_tgl <= ~b_req_tgl;
            end
            // (later assignments win: a new request queues behind those)
            if (i_wb_cyc && i_wb_stb) begin
                if (!b_busy && !b_q_v) begin
                    r_we <= i_wb_we; r_addr <= i_wb_addr; r_data <= i_wb_data; r_sel <= i_wb_sel;
                    b_busy    <= 1'b1;
                    b_req_tgl <= ~b_req_tgl;
                end else begin
                    q_we <= i_wb_we; q_addr <= i_wb_addr; q_data <= i_wb_data; q_sel <= i_wb_sel;
                    b_q_v <= 1'b1;
                end
            end
        end
    end

    // ------------------------------------------------------------------
    // CNN side: replay the request on wb_cnn
    // ------------------------------------------------------------------
    (* ASYNC_REG = "TRUE" *) reg [1:0] c_req_sync;
    reg        c_req_seen;
    // The replayed Wishbone request: CYC held until ACK, STB for one clock.
    reg        c_cyc, c_stb, c_we;
    reg [31:0] c_addr, c_data;
    reg [3:0]  c_sel;
    wire       c_ack;
    wire [31:0] c_dat_o;

    always @(posedge i_cnn_clk) begin
        c_req_sync <= {c_req_sync[0], b_req_tgl};
        c_stb <= 1'b0;
        if (c_reset) begin
            c_cyc      <= 1'b0;
            c_ack_tgl  <= 1'b0;
            c_req_seen <= c_req_sync[1];
        end else if (!c_cyc) begin
            if (c_req_sync[1] != c_req_seen) begin
                c_req_seen <= c_req_sync[1];
                // r_* have been stable since before b_req_tgl flipped
                c_we <= r_we; c_addr <= r_addr; c_data <= r_data; c_sel <= r_sel;
                c_cyc <= 1'b1;
                c_stb <= 1'b1;
            end
        end else if (c_ack) begin
            c_rdata   <= c_dat_o;
            c_cyc     <= 1'b0;
            c_ack_tgl <= ~c_ack_tgl;
        end
    end

    // ------------------------------------------------------------------
    // Image stream: 2-entry queue on the bus side, toggle handshake
    // ------------------------------------------------------------------
    // b_px_word is in flight (b_px_busy) until the CNN side's ack toggle
    // returns; b_px_q holds one more word that arrives meanwhile.
    reg        b_px_tgl, b_px_busy, b_px_q_v;
    reg [31:0] b_px_word, b_px_q;
    reg        c_px_ack_tgl;
    (* ASYNC_REG = "TRUE" *) reg [1:0] b_px_ack_sync;
    reg        b_px_ack_seen;
    always @(posedge i_clk) begin
        b_px_ack_sync <= {b_px_ack_sync[0], c_px_ack_tgl};
        if (i_reset) begin
            b_px_tgl      <= 1'b0;
            b_px_busy     <= 1'b0;
            b_px_q_v      <= 1'b0;
            b_px_ack_seen <= b_px_ack_sync[1];
        end else begin
            if (b_px_ack_sync[1] != b_px_ack_seen) begin
                b_px_ack_seen <= b_px_ack_sync[1];
                b_px_busy     <= 1'b0;
            end
            if (!b_px_busy && b_px_q_v) begin
                b_px_word <= b_px_q;
                b_px_q_v  <= 1'b0;
                b_px_busy <= 1'b1;
                b_px_tgl  <= ~b_px_tgl;
            end
            if (i_px_we) begin
                if (!b_px_busy && !b_px_q_v) begin
                    b_px_word <= i_px_word;
                    b_px_busy <= 1'b1;
                    b_px_tgl  <= ~b_px_tgl;
                end else begin
                    b_px_q   <= i_px_word;
                    b_px_q_v <= 1'b1;
`ifndef SYNTHESIS
                    if (b_px_q_v && b_px_busy) $error("wb_cnn_cdc: image stream overrun");
`endif
                end
            end
        end
    end

    (* ASYNC_REG = "TRUE" *) reg [1:0] c_px_sync;
    reg        c_px_seen;
    reg        c_px_we;
    reg [31:0] c_px_word;
    always @(posedge i_cnn_clk) begin
        c_px_sync <= {c_px_sync[0], b_px_tgl};
        c_px_we   <= 1'b0;
        if (c_reset) begin
            c_px_seen    <= c_px_sync[1];
            c_px_ack_tgl <= 1'b0;
        end else if (c_px_sync[1] != c_px_seen) begin
            c_px_seen    <= c_px_sync[1];
            c_px_word    <= b_px_word;
            c_px_we      <= 1'b1;
            c_px_ack_tgl <= ~c_px_ack_tgl;
        end
    end

    // ------------------------------------------------------------------
    // IRQ
    // ------------------------------------------------------------------
    wire c_irq;
    (* ASYNC_REG = "TRUE" *) reg [1:0] b_irq_sync;
    always @(posedge i_clk) b_irq_sync <= {b_irq_sync[0], c_irq};
    assign o_irq = b_irq_sync[1];

    // ------------------------------------------------------------------
    // The accelerator
    // ------------------------------------------------------------------
    wb_cnn u_cnn (
	.i_clk(i_cnn_clk),
	.i_reset(c_reset),
	.i_wb_cyc(c_cyc),
	.i_wb_stb(c_stb),
	.i_wb_we(c_we),
	.i_wb_addr(c_addr),
	.i_wb_data(c_data),
	.i_wb_sel(c_sel),
	.o_wb_ack(c_ack),
	.o_wb_data(c_dat_o),
	.o_irq(c_irq),
	.i_px_we(c_px_we),
	.i_px_word(c_px_word)
    );
endmodule
