/**
 * @file	esp_spi_slave.sv
 * @brief	SPI mode-0 slave byte engine (ESP32 is the bus master)
 *
 * @date	06-Dec-2026
 * @version	2.1
 *
 * @detail
 * Oversamples the master's SCLK / CS# / MOSI with the system clock, so all
 * of the protocol logic stays in one clock domain.  The only exception is the
 * MISO output flip-flop (v1.2), which is clocked by the SCLK pin itself.
 *
 * Mode 0, MSB first: SCLK idles low, data is sampled on the rising edge and
 * changed on the falling edge.
 *
 *   - RX: on each detected rising edge MOSI is shifted in; after 8 bits
 *     o_rx_valid pulses with the byte.
 *   - TX: while CS# is high the shifter is continuously loaded from
 *     i_tx_byte, so bit 7 of the first byte is on MISO before the first edge.
 *     MISO advances on each detected falling edge; on the falling edge after
 *     the 8th bit the next byte is taken from i_tx_byte (o_tx_load pulses).
 *   - o_tx_commit pulses on the first rising edge of each loaded byte, i.e.
 *     once the master has actually started reading it.  A byte loaded just
 *     before CS# goes high is never committed, so the owner of i_tx_byte can
 *     use commit (not load) to decide when a byte has been consumed.
 *
 * All strobes are combinational and valid for one i_clk cycle.  i_tx_byte is
 * sampled in the cycle o_tx_load is high.
 *
 * Timing (i_clk = 100 MHz, T = SCLK period):
 *   - SCLK high and low times must each be >= 2 i_clk periods (20 ns), so
 *     SCLK <= 25 MHz.
 *   - MISO is launched by a flip-flop clocked on the falling SCLK edge, so it
 *     changes only the pad/routing delay (a few ns) after that edge.  Each
 *     bit is valid at the master for nearly a whole SCLK period around the
 *     rising edge it is sampled on, at any SCLK rate up to 25 MHz.  The
 *     system-clock logic prepares that flip-flop's input (miso_next) one bit
 *     ahead: it is updated 20-30 ns after a falling edge and must be stable
 *     before the next one, which needs T > 30 ns plus routing (fine at 25 MHz).
 *
 *     Version 1.1 changed MISO from the system clock 20-30 ns after each
 *     falling edge.  That left the ESP32-S3 (which samples close to its
 *     rising edge) no margin at 20 MHz: every header read failed.  Version
 *     1.0 changed MISO right after the rising edge, which was too early.
 *   - CS# must be high for >= 3 i_clk periods between transactions.
 *
 * Quad receive (v2.0): if the first bit of a transaction (bit 7 of byte 0,
 * the command byte) is 1, the transaction is a quad write.  Byte 0 still
 * arrives on MOSI alone; after it, every rising edge carries four bits,
 * {IO3, IO2, IO1, IO0} = {i_io3, i_io2, MISO pin, MOSI}, high nibble first,
 * so a byte takes two clocks.  This is the ESP32's QIO half-duplex data
 * phase.  o_miso_oe goes low (MISO released) as soon as that first bit is
 * seen, well before the master starts driving IO1 after byte 0, and stays low
 * until CS# rises.  IO1..IO3 use the same synchronizers as MOSI.  Quad needs
 * the same SCLK high/low times as single-line mode (SCLK <= 25 MHz).
 *
 * Quad read (v2.1): a command byte with bits 7 and 1 set (QUAD | READ) and
 * D = bits [6:3] is a quad read, the ESP32's half-duplex QIO read: the
 * command on MOSI, D dummy clocks (D < 2 counts as 2), then data on all four
 * lines, driven by the
 * FPGA, high nibble first, {IO3, IO2, IO1, IO0}.  Counting the falling edges
 * after the command's last rising edge from 1, the FPGA drives the four lines
 * from fall D (one clock or more after the ESP32 releases IO0) and puts the first data nibble out on fall D + 1, so the ESP32 samples it
 * on the first rising edge after the dummy clocks.  A byte is loaded on the
 * fall of its high nibble (o_tx_load), and taken as consumed at once
 * (o_tx_commit in the same cycle): a byte then lasts only two clocks, too
 * short for the commit-on-first-edge handshake, and a quad read never stops
 * early (the ESP32 reads what the header offered).  The four outputs are
 * flip-flops on the falling SCLK edge, as MISO; their inputs (qnib_next) are
 * prepared after the previous fall, so the system-clock budget is the same
 * as for MISO (SCLK <= 25 MHz).
 */
 // SPDX-License-Identifier: MIT

`default_nettype wire

module esp_spi_slave (
    input  logic       i_clk,
    input  logic       i_rst,

    // SPI pins (asynchronous to i_clk)
    input  logic       i_sclk,
    input  logic       i_cs_n,
    input  logic       i_mosi,		// IO0
    input  logic       i_io1,		// MISO pin read back (quad data)
    input  logic       i_io2,
    input  logic       i_io3,
    output logic       o_miso,
    output logic       o_miso_oe,	// 0: MISO released (quad transaction)
    output logic       o_io0,		// quad read: FPGA drives IO0 (MOSI pin) ...
    output logic       o_io2,
    output logic       o_io3,
    output logic       o_qoe,		// ... and IO2, IO3 while this is high

    // byte interface
    input  logic [7:0] i_tx_byte,	// next byte to send (sampled on o_tx_load)
    output logic       o_cs_active,	// synchronized CS# is low
    output logic       o_start,		// CS# fell (transaction start)
    output logic       o_end,		// CS# rose (transaction end)
    output logic       o_frag,		// CS# rose in the middle of a byte
    output logic       o_tx_load,	// i_tx_byte taken into the shifter
    output logic       o_tx_commit,	// master clocked the first bit of the loaded byte
    output logic       o_rx_valid,	// o_rx_byte holds a received byte
    output logic [7:0] o_rx_byte,
    output logic       o_quad,		// this transaction is a quad write
    output logic       o_qread		// this transaction is a quad read (after its command byte)
);

    //--------------------------------------------------------------------------
    // Synchronizers - all three pins get the same latency so their relative
    // timing is preserved.
    //--------------------------------------------------------------------------
    (* ASYNC_REG = "TRUE" *) logic [1:0] sclk_sync;
    (* ASYNC_REG = "TRUE" *) logic [1:0] cs_sync;
    (* ASYNC_REG = "TRUE" *) logic [1:0] mosi_sync;
    (* ASYNC_REG = "TRUE" *) logic [1:0] io1_sync, io2_sync, io3_sync;

    logic sclk_s, cs_n_s, mosi_s;
    logic [3:0] nib_s;
    logic sclk_d, cs_n_d;

    always_ff @(posedge i_clk) begin
        if (i_rst) begin
            sclk_sync <= 2'b00;
            cs_sync   <= 2'b11;
            mosi_sync <= 2'b00;
            io1_sync  <= 2'b00;
            io2_sync  <= 2'b00;
            io3_sync  <= 2'b00;
            sclk_d    <= 1'b0;
            cs_n_d    <= 1'b1;
        end
        else begin
            sclk_sync <= {sclk_sync[0], i_sclk};
            cs_sync   <= {cs_sync[0],   i_cs_n};
            mosi_sync <= {mosi_sync[0], i_mosi};
            io1_sync  <= {io1_sync[0],  i_io1};
            io2_sync  <= {io2_sync[0],  i_io2};
            io3_sync  <= {io3_sync[0],  i_io3};
            sclk_d    <= sclk_s;
            cs_n_d    <= cs_n_s;
        end
    end

    assign sclk_s = sclk_sync[1];
    assign cs_n_s = cs_sync[1];
    assign mosi_s = mosi_sync[1];
    assign nib_s  = {io3_sync[1], io2_sync[1], io1_sync[1], mosi_sync[1]};

    //--------------------------------------------------------------------------
    // Edge strobes
    //--------------------------------------------------------------------------
    logic       rise, fall;
    logic [2:0] bit_cnt;		// bits received in the current byte
    logic [2:0] bit_base;		// bit_cnt, or 0 at the start of a transaction
    logic [6:0] rx_sh;
    logic [7:0] tx_sh;
    logic       need_load;		// byte finished: load the next one on the falling edge
    logic       first_bit;		// next rising edge is bit 7 of a loaded byte
    logic       cmd_byte;		// receiving byte 0 (the command byte)
    logic       quad;			// quad transaction: MISO released (until a quad read drives it)
    logic       quad_data;		// quad write past byte 0: 4 bits per edge
    logic       qread;			// quad read, set when its command byte is in
    logic [3:0] qdummy;			// D from the command
    logic [4:0] qfall;			// falls since the command (saturates)
    logic       qhi;			// quad read data: the next fall loads a byte (high nibble)
    logic       qload;			// quad read: this fall loads a byte
    logic [7:0] cmd_in;			// the command byte as it completes

    assign o_cs_active = !cs_n_s;
    assign o_start     = !cs_n_s &&  cs_n_d;
    assign o_end       =  cs_n_s && !cs_n_d;
    assign o_frag      = o_end && (bit_cnt != 3'd0);
    assign rise        = !cs_n_s &&  sclk_s && !sclk_d;
    assign fall        = !cs_n_s && !sclk_s &&  sclk_d && !o_start;

    // A rising edge in the same cycle as the start strobe counts as bit 7.
    assign bit_base    = o_start ? 3'd0 : bit_cnt;

    assign quad_data   = quad && !cmd_byte && !qread;
    assign o_quad      = quad && !qread;
    assign o_qread     = qread;
    assign o_rx_valid  = rise && !qread && (quad_data ? (bit_base == 3'd4) : (bit_base == 3'd7));
    assign o_rx_byte   = quad_data ? {rx_sh[3:0], nib_s} : {rx_sh, mosi_s};
    assign cmd_in      = {rx_sh, mosi_s};
    // quad read: from fall D+1 on, every other fall loads the next byte
    assign qload       = fall && qread && qhi && (qfall >= 5'(qdummy));
    assign o_tx_load   = o_start || (fall && need_load) || qload;
    assign o_tx_commit = (rise && (o_start || first_bit)) || qload;

    //--------------------------------------------------------------------------
    // MISO.  miso_next is what the NEXT falling edge must put on MISO; it is
    // worked out (system clock) right after each detected falling edge, from
    // the state that edge left behind:
    //   - that edge loaded a byte (need_load): the next edge shifts to its bit 6
    //   - it followed the byte's 7th rising edge: the next edge loads the next
    //     byte, so show bit 7 of i_tx_byte (tx_idx already points at it, and
    //     the byte the owner offers does not change until it is loaded)
    //   - otherwise the next edge shifts once more: tx_sh[5]
    // miso_q copies it on the real falling edge.  Until the first falling edge
    // of a transaction, MISO comes from tx_sh[7] (bit 7 of the preloaded byte,
    // stable since CS# was high).
    //--------------------------------------------------------------------------
    logic miso_next;
    logic miso_q, miso_run;

    always_ff @(posedge i_clk) begin
        if (i_rst || cs_n_s)
            miso_next <= i_tx_byte[6];
        else if (fall) begin
            if (need_load)
                miso_next <= i_tx_byte[6];
            else if (bit_cnt == 3'd7)
                miso_next <= i_tx_byte[7];
            else
                miso_next <= tx_sh[5];
        end
    end

    always_ff @(negedge i_sclk or posedge i_cs_n) begin
        if (i_cs_n) begin
            miso_q   <= 1'b0;
            miso_run <= 1'b0;
        end
        else begin
            miso_q   <= miso_next;
            miso_run <= 1'b1;
        end
    end

    //--------------------------------------------------------------------------
    // Quad read outputs.  qnib_next / qoe_next are what the NEXT falling edge
    // puts on IO3..IO0 and whether the FPGA drives them then; worked out after
    // each fall (fall k prepares fall k+1, see the header), as miso_next.
    //--------------------------------------------------------------------------
    logic [3:0] qnib_next, qnib_q;
    logic       qoe_next, qoe_q;

    always_ff @(posedge i_clk) begin
        if (i_rst || cs_n_s || !qread) begin
            qnib_next <= i_tx_byte[7:4];
            qoe_next  <= 1'b0;
        end
        else if (fall) begin
            // this was fall qfall+1; prepare fall qfall+2
            // (6 bits: qfall saturates at 31, so +2 must not wrap)
            qoe_next <= ({1'b0, qfall} + 6'd2) >= {2'b00, qdummy};
            if (qload)
                qnib_next <= i_tx_byte[3:0];	// low nibble of the byte loaded now
            else
                qnib_next <= i_tx_byte[7:4];	// high nibble of the next byte (or a dummy)
        end
    end

    always_ff @(negedge i_sclk or posedge i_cs_n) begin
        if (i_cs_n) begin
            qnib_q <= 4'h0;
            qoe_q  <= 1'b0;
        end
        else begin
            qnib_q <= qnib_next;
            qoe_q  <= qoe_next;
        end
    end

    assign o_miso    = qoe_q ? qnib_q[1] : (miso_run ? miso_q : tx_sh[7]);
    assign o_miso_oe = qoe_q || !quad;
    assign o_io0     = qnib_q[0];
    assign o_io2     = qnib_q[2];
    assign o_io3     = qnib_q[3];
    assign o_qoe     = qoe_q;

    //--------------------------------------------------------------------------
    // Shifters
    //--------------------------------------------------------------------------
    always_ff @(posedge i_clk) begin
        if (i_rst) begin
            bit_cnt   <= '0;
            rx_sh     <= '0;
            tx_sh     <= '0;
            need_load <= 1'b0;
            first_bit <= 1'b1;
            cmd_byte  <= 1'b1;
            quad      <= 1'b0;
            qread     <= 1'b0;
            qdummy    <= '0;
            qfall     <= '0;
            qhi       <= 1'b1;
        end
        else if (cs_n_s) begin
            // idle: keep the first byte of the next transaction on MISO
            bit_cnt   <= '0;
            tx_sh     <= i_tx_byte;
            need_load <= 1'b0;
            first_bit <= 1'b1;
            cmd_byte  <= 1'b1;
            quad      <= 1'b0;
            qread     <= 1'b0;
            qfall     <= '0;
            qhi       <= 1'b1;
        end
        else begin
            if (o_start) begin
                bit_cnt   <= '0;	// byte 0 was preloaded while idle
                need_load <= 1'b0;
                first_bit <= 1'b1;
            end

            // sample MOSI (or all four lines) on the rising edge
            if (rise) begin
                first_bit <= 1'b0;
                if (quad_data) begin
                    // no TX in a quad write: need_load is never set
                    rx_sh   <= {3'b000, nib_s};
                    bit_cnt <= bit_base + 3'd4;	// 0, 4, 0, ...
                end
                else begin
                    rx_sh   <= {rx_sh[5:0], mosi_s};
                    bit_cnt <= bit_base + 3'd1;	// wraps 7 -> 0
                    if (bit_base == 3'd7) begin
                        cmd_byte  <= 1'b0;
                        // a quad read's bytes are loaded by qload instead
                        if (cmd_byte && cmd_in[7] && cmd_in[1]) begin
                            qread  <= 1'b1;
                            // fall 1 comes half a clock after this edge, too soon
                            // to prepare it: at least 2 dummy clocks
                            qdummy <= (cmd_in[6:3] < 4'd2) ? 4'd2 : cmd_in[6:3];
                            qfall  <= '0;
                            qhi    <= 1'b1;
                        end
                        else if (!qread)
                            need_load <= 1'b1;
                    end
                    // first bit of the transaction = command bit 7 (QUAD)
                    if (cmd_byte && (bit_base == 3'd0) && mosi_s)
                        quad <= 1'b1;
                end
            end

            // quad read: count falls; bytes alternate high / low nibble
            if (fall && qread) begin
                if (qfall != 5'h1F)
                    qfall <= qfall + 5'd1;
                if (qfall >= 5'(qdummy))
                    qhi <= !qhi;
            end

            // change MISO on the falling edge
            if (fall && !qread) begin
                if (need_load) begin
                    tx_sh     <= i_tx_byte;		// next byte, bit 7 on MISO now
                    need_load <= 1'b0;
                    first_bit <= 1'b1;
                end
                else
                    tx_sh <= {tx_sh[6:0], 1'b0};
            end
        end
    end

endmodule: esp_spi_slave
