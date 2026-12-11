/**
 * @file	lcd_spi_engine.sv
 * @brief	SPI transmit engine for an ST7796S (4-wire serial, write-only)
 *
 * @date	06-Dec-2026
 * @version	2.2
 *
 * @detail
 * Pops entries from the LCD transmit FIFO and shifts them out using SPI mode 0
 * (SCLK idles low, panel samples MOSI on the rising edge, MSB first).
 *
 * FIFO entry format (36 bits):
 *   [35:34] type   : 2'b00 = CMD   (8 bits,  DC = 0)
 *                    2'b01 = DATA8 (8 bits,  DC = 1)
 *                    2'b10 = PIXEL (16 bits, DC = 1), sent COUNT times
 *                    2'b11 = reserved (treated as PIXEL)
 *   [33:16] count  : number of times the word is sent (0 = entry is skipped).
 *                    CMD/DATA8 entries are always pushed with count = 1.
 *   [15:0]  data   : CMD/DATA8 use [7:0]; PIXEL uses [15:0] (RGB565)
 *
 * SCLK frequency (i_clk = 100 MHz):
 *   f(i_clk) / (2 * (i_clkdiv + 1)): 0 = 50 MHz (the fastest), 1 = 25 MHz,
 *   3 = 12.5 MHz
 *   (The ST7796S datasheet rates serial writes far slower; many modules run
 *    much faster, but start slow when bringing up hardware.)
 *   The rate is taken when a CS# burst starts.
 *
 * v2.0 (lcd_speedup): no gaps between words: the next FIFO entry is
 *   prefetched while the current one shifts out, so a RAMWR burst is one
 *   continuous bit stream (16 SCLKs per pixel; the v1.0 engine needed 34
 *   clocks per pixel at 50 MHz).  A 320x320 frame takes 32.8 ms at 50 MHz.
 *   All four pins leave through a register in the IOB (an ODDR with the same
 *   level on both halves), so they have the same, placement-independent
 *   clock-to-pad delay.  Every output is one i_clk later than the engine
 *   state; the pins keep their relative timing.
 *
 * v2.2: the 100 and 66.7 MHz modes of v2.0/v2.1 are gone (anything above
 *   50 MHz turned the panel on its jumper wires white).  i_clkdiv values
 *   0xFD..0xFF are now ordinary dividers (~196 kHz).
 *
 * CS# is asserted before the first SCLK edge and held low for as long as the
 * FIFO keeps supplying entries, so a whole RAMWR burst goes out under a single
 * CS# assertion.  When the FIFO runs dry CS# is held low for TAIL clocks after
 * the last SCLK falls (an entry arriving meanwhile continues the burst), then
 * kept high for GAP clocks before the next burst.  When DC changes between
 * two entries SCLK pauses: DC changes one clock after SCLK fell and at least
 * two clocks before it rises again.
 *
 *   (H = i_clkdiv + 1 clocks)
 *   CS# -> SCLK      >= H clocks (the first bit's low half)
 *   SCLK -> CS# up   max(H, 2) clocks
 *   CS# high (GAP)   max(H, 4) clocks
 *   DC change        3 clocks without SCLK
 */
 // SPDX-License-Identifier: MIT

`default_nettype wire

module lcd_spi_engine (
    input  logic        i_clk,
    input  logic        i_rst,
    input  logic        i_abort,	// synchronous abort (used w/ FIFO flush)

    input  logic [7:0]  i_clkdiv,	// half-period = i_clkdiv + 1 clocks (0 = 50 MHz)

    // FIFO read interface (registered-read FIFO)
    input  logic        i_fifo_empty,
    output logic        o_fifo_rd,
    input  logic [35:0] i_fifo_dout,

    // serial interface (drive the pins directly: one ODDR each)
    output logic        o_sclk,
    output logic        o_mosi,
    output logic        o_cs_n,
    output logic        o_dc,

    // status
    output logic        o_busy		// asserted while a transfer is in progress
);

    localparam logic [1:0] T_CMD     = 2'b00;
    localparam int         TAIL_MIN  = 2;	// CS# low after the last bit
    localparam int         GAP_MIN   = 4;	// CS# high between bursts
    localparam int         DC_GAP    = 3;	// clocks without SCLK when DC changes

    typedef enum logic [2:0] {
        S_IDLE,		// CS# high, waiting for an entry
        S_RUN,		// clocking bits out
        S_DCGAP,	// DC changes between two entries, no SCLK
        S_TAIL,		// CS# still low after the last bit
        S_GAP		// CS# high before the next burst
    } state_t;

    state_t state;

    //--------------------------------------------------------------------------
    // Prefetch: one entry waits in nxt while the current one shifts out.
    //--------------------------------------------------------------------------
    logic        rd_inflight;		// FIFO read issued, data valid this cycle
    logic        nxt_valid;
    logic [35:0] nxt;
    logic        take;			// the shifter takes nxt this cycle

    assign o_fifo_rd = !i_abort && !nxt_valid && !rd_inflight && !i_fifo_empty;

    logic        n_dc, n_pix;
    logic [17:0] n_count;
    logic [15:0] n_data;
    assign n_dc    = (nxt[35:34] != T_CMD);
    assign n_pix   = nxt[35];			// 2'b10 / 2'b11
    assign n_count = nxt[33:16];
    assign n_data  = nxt[15:0];

    //--------------------------------------------------------------------------
    // Shifter
    //--------------------------------------------------------------------------
    logic [8:0]  half;			// H = clocks per SCLK half-period
    logic [9:0]  pc;			// position in the bit period (0 .. 2H-1; SCLK high for pc >= H)
    logic [8:0]  cnt;			// DCGAP / TAIL / GAP timer

    logic [15:0] shreg;
    logic [3:0]  bits_left;		// bits after the current one
    logic [15:0] word;			// saved word for PIXEL repeats
    logic        is_pix;
    logic [17:0] rep_left;		// words remaining including current one
    logic        cs_n_r, dc_r, dc_next;

    logic        bit_end;		// the current bit's period ends this cycle
    assign bit_end = (state == S_RUN) && (pc == {half, 1'b0} - 10'd1);

    logic        word_end;		// ... and it was the word's last bit
    assign word_end = bit_end && (bits_left == 4'd0) && !(is_pix && rep_left > 18'd1);

    // take the waiting entry at the end of a word, in TAIL, or to start a burst
    assign take = nxt_valid && (word_end || (state == S_TAIL) || (state == S_IDLE));

    always_ff @(posedge i_clk) begin
        if (i_rst || i_abort) begin
            state       <= S_IDLE;
            rd_inflight <= 1'b0;
            nxt_valid   <= 1'b0;
            nxt         <= '0;
            half        <= 9'd1;
            pc          <= '0;
            cnt         <= '0;
            shreg       <= '0;
            bits_left   <= '0;
            word        <= '0;
            is_pix      <= 1'b0;
            rep_left    <= '0;
            cs_n_r      <= 1'b1;
            dc_r        <= 1'b1;
            dc_next     <= 1'b1;
        end
        else begin
            // ---- prefetch ----
            rd_inflight <= o_fifo_rd;
            if (rd_inflight && (i_fifo_dout[33:16] != 18'd0)) begin	// zero-count entries vanish
                nxt       <= i_fifo_dout;
                nxt_valid <= 1'b1;
            end
            else if (take) begin
                nxt_valid <= 1'b0;
            end

            // ---- bit period ----
            if (state == S_RUN)
                pc <= bit_end ? 10'd0 : pc + 10'd1;
            else
                pc <= '0;

            // ---- within a word ----
            if (bit_end && !word_end) begin
                if (bits_left != 4'd0) begin
                    shreg     <= {shreg[14:0], 1'b0};
                    bits_left <= bits_left - 4'd1;
                end
                else begin				// repeat the same pixel (hardware fill)
                    shreg     <= word;
                    bits_left <= 4'd15;
                    rep_left  <= rep_left - 18'd1;
                end
            end

            // ---- load the next entry ----
            // MOSI is always shreg[15], so an 8-bit CMD/DATA8 byte is loaded
            // into the top half and only 8 bits are shifted.
            if (take) begin
                shreg     <= n_pix ? n_data : {n_data[7:0], 8'h00};
                bits_left <= n_pix ? 4'd15 : 4'd7;
                word      <= n_data;
                is_pix    <= n_pix;
                rep_left  <= n_count;
            end

            // ---- burst control ----
            case (state)
                S_IDLE: begin
                    if (take) begin
                        cs_n_r <= 1'b0;
                        dc_r   <= n_dc;
                        half   <= {1'b0, i_clkdiv} + 9'd1;
                        state  <= S_RUN;		// the first low half is the setup
                    end
                end

                S_RUN, S_TAIL: begin
                    if (take) begin
                        if (n_dc != dc_r) begin
                            dc_next <= n_dc;
                            cnt     <= 9'(DC_GAP - 1);
                            state   <= S_DCGAP;
                        end
                        else begin
                            state   <= S_RUN;
                        end
                    end
                    else if (state == S_RUN) begin
                        if (word_end) begin
                            cnt   <= (half < 9'(TAIL_MIN)) ? 9'(TAIL_MIN - 1) : half - 9'd1;
                            state <= S_TAIL;
                        end
                    end
                    else if (cnt == '0) begin		// S_TAIL ran out
                        cs_n_r <= 1'b1;
                        cnt    <= (half < 9'(GAP_MIN)) ? 9'(GAP_MIN - 1) : half - 9'd1;
                        state  <= S_GAP;
                    end
                    else begin
                        cnt <= cnt - 9'd1;
                    end
                end

                S_DCGAP: begin
                    // SCLK has been low for a clock: change DC now, then wait
                    if (cnt == 9'(DC_GAP - 1)) dc_r <= dc_next;
                    if (cnt == '0) state <= S_RUN;
                    else           cnt   <= cnt - 9'd1;
                end

                S_GAP: begin
                    if (cnt == '0) state <= S_IDLE;
                    else           cnt   <= cnt - 9'd1;
                end

                default: state <= S_IDLE;
            endcase
        end
    end

    assign o_busy = (state != S_IDLE) || nxt_valid || rd_inflight;

    //--------------------------------------------------------------------------
    // Pins: an ODDR each, the same level in both halves (one clock of latency
    // for all four).  SCLK is high in the second half of the bit period
    // (pc >= H).
    //--------------------------------------------------------------------------
    logic sck_lvl;
    assign sck_lvl = (state == S_RUN) && (pc >= {1'b0, half});

    ODDR #(.DDR_CLK_EDGE("SAME_EDGE"), .INIT(1'b0), .SRTYPE("SYNC")) u_lcd_sck_oddr (
        .Q(o_sclk), .C(i_clk), .CE(1'b1), .D1(sck_lvl), .D2(sck_lvl), .R(i_rst), .S(1'b0));
    ODDR #(.DDR_CLK_EDGE("SAME_EDGE"), .INIT(1'b0), .SRTYPE("SYNC")) u_lcd_mosi_oddr (
        .Q(o_mosi), .C(i_clk), .CE(1'b1), .D1(shreg[15]), .D2(shreg[15]), .R(i_rst), .S(1'b0));
    ODDR #(.DDR_CLK_EDGE("SAME_EDGE"), .INIT(1'b1), .SRTYPE("SYNC")) u_lcd_dc_oddr (
        .Q(o_dc), .C(i_clk), .CE(1'b1), .D1(dc_r), .D2(dc_r), .R(1'b0), .S(i_rst));
    ODDR #(.DDR_CLK_EDGE("SAME_EDGE"), .INIT(1'b1), .SRTYPE("SYNC")) u_lcd_cs_oddr (
        .Q(o_cs_n), .C(i_clk), .CE(1'b1), .D1(cs_n_r), .D2(cs_n_r), .R(1'b0), .S(i_rst));

endmodule: lcd_spi_engine
