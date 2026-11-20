/**
 * @file	esp_spi_slave.sv
 * @brief	SPI mode-0 slave byte engine (ESP32 is the bus master)
 *
 * @date	20-Nov-2026
 * @version	1.1
 *
 * @detail
 * Oversamples the master's SCLK / CS# / MOSI with the system clock (no logic
 * runs on SCLK), so the whole peripheral stays in one clock domain.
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
 *   - MISO changes 20-30 ns after each falling edge (2-FF synchronizer plus
 *     one register).  Each bit is therefore valid at the master from
 *     T/2 + 30 ns before the rising edge it is sampled on until T/2 + 20 ns
 *     after it.  At 10 MHz the master may sample anywhere from 20 ns before
 *     to 70 ns after its rising edge; at 20 MHz from 5 ns to 45 ns after.
 *
 *     Version 1.0 changed MISO right after the rising edge instead, which
 *     needs the master to sample exactly on its rising edge.  The ESP32-S3
 *     samples later than that, so every bit read was shifted by one
 *     (A5 12 10 .. read as 4A 24 20 ..).
 *   - CS# must be high for >= 3 i_clk periods between transactions.
 */
 // SPDX-License-Identifier: MIT

`default_nettype wire

module esp_spi_slave (
    input  logic       i_clk,
    input  logic       i_rst,

    // SPI pins (asynchronous to i_clk)
    input  logic       i_sclk,
    input  logic       i_cs_n,
    input  logic       i_mosi,
    output logic       o_miso,

    // byte interface
    input  logic [7:0] i_tx_byte,	// next byte to send (sampled on o_tx_load)
    output logic       o_cs_active,	// synchronized CS# is low
    output logic       o_start,		// CS# fell (transaction start)
    output logic       o_end,		// CS# rose (transaction end)
    output logic       o_frag,		// CS# rose in the middle of a byte
    output logic       o_tx_load,	// i_tx_byte taken into the shifter
    output logic       o_tx_commit,	// master clocked the first bit of the loaded byte
    output logic       o_rx_valid,	// o_rx_byte holds a received byte
    output logic [7:0] o_rx_byte
);

    //--------------------------------------------------------------------------
    // Synchronizers - all three pins get the same latency so their relative
    // timing is preserved.
    //--------------------------------------------------------------------------
    (* ASYNC_REG = "TRUE" *) logic [1:0] sclk_sync;
    (* ASYNC_REG = "TRUE" *) logic [1:0] cs_sync;
    (* ASYNC_REG = "TRUE" *) logic [1:0] mosi_sync;

    logic sclk_s, cs_n_s, mosi_s;
    logic sclk_d, cs_n_d;

    always_ff @(posedge i_clk) begin
        if (i_rst) begin
            sclk_sync <= 2'b00;
            cs_sync   <= 2'b11;
            mosi_sync <= 2'b00;
            sclk_d    <= 1'b0;
            cs_n_d    <= 1'b1;
        end
        else begin
            sclk_sync <= {sclk_sync[0], i_sclk};
            cs_sync   <= {cs_sync[0],   i_cs_n};
            mosi_sync <= {mosi_sync[0], i_mosi};
            sclk_d    <= sclk_s;
            cs_n_d    <= cs_n_s;
        end
    end

    assign sclk_s = sclk_sync[1];
    assign cs_n_s = cs_sync[1];
    assign mosi_s = mosi_sync[1];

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

    assign o_cs_active = !cs_n_s;
    assign o_start     = !cs_n_s &&  cs_n_d;
    assign o_end       =  cs_n_s && !cs_n_d;
    assign o_frag      = o_end && (bit_cnt != 3'd0);
    assign rise        = !cs_n_s &&  sclk_s && !sclk_d;
    assign fall        = !cs_n_s && !sclk_s &&  sclk_d && !o_start;

    // A rising edge in the same cycle as the start strobe counts as bit 7.
    assign bit_base    = o_start ? 3'd0 : bit_cnt;

    assign o_rx_valid  = rise && (bit_base == 3'd7);
    assign o_rx_byte   = {rx_sh, mosi_s};
    assign o_tx_load   = o_start || (fall && need_load);
    assign o_tx_commit = rise && (o_start || first_bit);

    assign o_miso      = tx_sh[7];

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
        end
        else if (cs_n_s) begin
            // idle: keep the first byte of the next transaction on MISO
            bit_cnt   <= '0;
            tx_sh     <= i_tx_byte;
            need_load <= 1'b0;
            first_bit <= 1'b1;
        end
        else begin
            if (o_start) begin
                bit_cnt   <= '0;	// byte 0 was preloaded while idle
                need_load <= 1'b0;
                first_bit <= 1'b1;
            end

            // sample MOSI on the rising edge
            if (rise) begin
                rx_sh     <= {rx_sh[5:0], mosi_s};
                bit_cnt   <= bit_base + 3'd1;	// wraps 7 -> 0
                first_bit <= 1'b0;
                if (bit_base == 3'd7)
                    need_load <= 1'b1;
            end

            // change MISO on the falling edge
            if (fall) begin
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
