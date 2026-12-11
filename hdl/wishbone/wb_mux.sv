/**
 * @file	wb_mux.sv
 * @brief	Wishbone bus mux: up to 8 x 64 KB regions, with an error device
 *
 * @author	Roy Kravitz (roy.kravitz@pdx.edu) and CoPilot
 * @date	28-Apr-2026
 * @version	3.0
 *
 * @detail
 * Creates/multiplexes signals for the custom Wishbone peripherals and a wb_err
 * peripheral, which generates an ACK for any region that has no device.  The
 * wb_err peripheral is needed because the WB bus will hang on an access that
 * isn't ACK/NAK'd.
 *
 * i_wb_addr[18:16] select one of 8 regions.  Each peripheral has a 64 KB MMIO
 * register/data space, although a typical peripheral uses only a few
 * registers.  Region map (offsets from the axlite2wbsp base address):
 *
 *   region  offset    device
 *     0     0x00000   slave 0  - board I/O (LEDs, switches, buttons, RGB LEDs)
 *     1     0x10000   slave 1  - seven-segment display
 *     2     0x20000   wb_err   - no device (kept for address compatibility)
 *     3     0x30000   slave 3  - ST7796S SPI LCD
 *     4     0x40000   slave 4  - ESP32 SPI link
 *     5     0x50000   slave 5  - MobileNet CNN (RTL in Verilog-MobileNet)
 *     6     0x60000   slave 6  - OV5640 camera (wb_camera)
 *     7     0x70000   wb_err   - free
 *
 * The axlite2wbsp address segment in the block design must cover all regions
 * that are used: 256K reaches regions 0-3, 512K reaches regions 0-7.
 *
 * Request retention / STALL:
 * The axlite2wbsp bridge can move its address (and data/sel/we) on to the
 * next request after STB, before the addressed slave has ACKed.  Decoding the
 * live address would then route the ACK and read data from the wrong region.
 * So the mux latches each accepted request and replays it to the slaves until
 * the ACK, and drives o_wb_stall while it waits so the bridge holds off its
 * next request.  The slaves see a single-cycle STB per request, as before.
 *
 * To add a device in a free region: add an o_sN_* / i_sN_* port group, drive
 * its cyc/stb from (region == N), and add region N to the ACK and data muxes.
 *
 * This module is intended to work w/ axi2wbsp
 * (https://github.com/ZipCPU/wb2axip/blob/master/rtl/axim2wbsp.v)
 */

`default_nettype wire

module wb_mux #(
    parameter int DW = 32,
    parameter int AW = 32
)(
    input  logic            i_clk,
    input  logic            i_reset,

    // Wishbone master input from axilite2wbsp AXI to Wishbone Bus bridge
    input  logic            i_wb_cyc,
    input  logic            i_wb_stb,
    input  logic            i_wb_we,
    input  logic [AW-1:0]   i_wb_addr,
    input  logic [DW-1:0]   i_wb_data,
    input  logic [DW/8-1:0] i_wb_sel,

    // Slave 0 (board I/O)
    output logic            o_s0_cyc,
    output logic            o_s0_stb,
    output logic            o_s0_we,
    output logic [AW-1:0]   o_s0_addr,
    output logic [DW-1:0]   o_s0_data,
    output logic [DW/8-1:0] o_s0_sel,
    input  logic            i_s0_ack,
    input  logic [DW-1:0]   i_s0_data,

    // Slave 1 (Seven-seg)
    output logic            o_s1_cyc,
    output logic            o_s1_stb,
    output logic            o_s1_we,
    output logic [AW-1:0]   o_s1_addr,
    output logic [DW-1:0]   o_s1_data,
    output logic [DW/8-1:0] o_s1_sel,
    input  logic            i_s1_ack,
    input  logic [DW-1:0]   i_s1_data,

    // Error slave (region 2 and every unused region)
    output logic            o_err_cyc,
    output logic            o_err_stb,
    output logic            o_err_we,
    output logic [AW-1:0]   o_err_addr,
    output logic [DW-1:0]   o_err_data,
    output logic [DW/8-1:0] o_err_sel,
    input  logic            i_err_ack,
    input  logic [DW-1:0]   i_err_data,

    // Slave 3 (ST7796S LCD)
    output logic            o_s3_cyc,
    output logic            o_s3_stb,
    output logic            o_s3_we,
    output logic [AW-1:0]   o_s3_addr,
    output logic [DW-1:0]   o_s3_data,
    output logic [DW/8-1:0] o_s3_sel,
    input  logic            i_s3_ack,
    input  logic [DW-1:0]   i_s3_data,

    // Slave 4 (ESP32 SPI link)
    output logic            o_s4_cyc,
    output logic            o_s4_stb,
    output logic            o_s4_we,
    output logic [AW-1:0]   o_s4_addr,
    output logic [DW-1:0]   o_s4_data,
    output logic [DW/8-1:0] o_s4_sel,
    input  logic            i_s4_ack,
    input  logic [DW-1:0]   i_s4_data,

    // Slave 5 (MobileNet CNN)
    output logic            o_s5_cyc,
    output logic            o_s5_stb,
    output logic            o_s5_we,
    output logic [AW-1:0]   o_s5_addr,
    output logic [DW-1:0]   o_s5_data,
    output logic [DW/8-1:0] o_s5_sel,
    input  logic            i_s5_ack,
    input  logic [DW-1:0]   i_s5_data,

    // Slave 6 (OV5640 camera)
    output logic            o_s6_cyc,
    output logic            o_s6_stb,
    output logic            o_s6_we,
    output logic [AW-1:0]   o_s6_addr,
    output logic [DW-1:0]   o_s6_data,
    output logic [DW/8-1:0] o_s6_sel,
    input  logic            i_s6_ack,
    input  logic [DW-1:0]   i_s6_data,

    // Muxed output to master
    output logic            o_wb_ack,
    output logic            o_wb_stall,	// high while a request waits for its ACK
    output logic [DW-1:0]   o_wb_data
);

    // Region numbers of the real devices; regions 2 and 7 fall through to wb_err.
    localparam logic [2:0] R_S0 = 3'd0;
    localparam logic [2:0] R_S1 = 3'd1;
    localparam logic [2:0] R_S3 = 3'd3;
    localparam logic [2:0] R_S4 = 3'd4;
    localparam logic [2:0] R_S5 = 3'd5;
    localparam logic [2:0] R_S6 = 3'd6;

    // Retain one accepted request until its ACK (see header) and stall the
    // bridge meanwhile.  bus_* is what the slaves and the decoder see.
    logic            pending;	// a request was accepted and is waiting for its ACK
    logic [AW-1:0]   held_addr, bus_addr;
    logic [DW-1:0]   held_data, bus_data;
    logic [DW/8-1:0] held_sel,  bus_sel;
    logic            held_we,   bus_we;
    logic            bus_stb, slave_ack;

    always_ff @(posedge i_clk) begin
        if (i_reset || !i_wb_cyc) begin
            pending <= 1'b0;
        end else if (pending) begin
            if (slave_ack) pending <= 1'b0;
        end else if (i_wb_stb) begin
            pending   <= !slave_ack;	// a same-cycle ACK needs no hold
            held_addr <= i_wb_addr;
            held_data <= i_wb_data;
            held_sel  <= i_wb_sel;
            held_we   <= i_wb_we;
        end
    end

    assign o_wb_stall = pending;
    assign bus_addr   = pending ? held_addr : i_wb_addr;
    assign bus_data   = pending ? held_data : i_wb_data;
    assign bus_sel    = pending ? held_sel  : i_wb_sel;
    assign bus_we     = pending ? held_we   : i_wb_we;
    assign bus_stb    = i_wb_cyc && i_wb_stb && !pending && !i_reset;
    assign o_wb_ack   = i_wb_cyc && slave_ack;

    // Decode 64 KB regions using address bits [18:16] of the retained request
    logic [2:0] region;
    logic       sel_s0, sel_s1, sel_s3, sel_s4, sel_s5, sel_s6, sel_err;

    assign region  = bus_addr[18:16];
    assign sel_s0  = (region == R_S0);
    assign sel_s1  = (region == R_S1);
    assign sel_s3  = (region == R_S3);
    assign sel_s4  = (region == R_S4);
    assign sel_s5  = (region == R_S5);
    assign sel_s6  = (region == R_S6);
    assign sel_err = !(sel_s0 || sel_s1 || sel_s3 || sel_s4 || sel_s5 || sel_s6);

    // Drive all slave address/data lines
    assign o_s0_addr  = bus_addr;
    assign o_s1_addr  = bus_addr;
    assign o_err_addr = bus_addr;
    assign o_s3_addr  = bus_addr;
    assign o_s4_addr  = bus_addr;
    assign o_s5_addr  = bus_addr;
    assign o_s6_addr  = bus_addr;

    assign o_s0_data  = bus_data;
    assign o_s1_data  = bus_data;
    assign o_err_data = bus_data;
    assign o_s3_data  = bus_data;
    assign o_s4_data  = bus_data;
    assign o_s5_data  = bus_data;
    assign o_s6_data  = bus_data;

    assign o_s0_sel   = bus_sel;
    assign o_s1_sel   = bus_sel;
    assign o_err_sel  = bus_sel;
    assign o_s3_sel   = bus_sel;
    assign o_s4_sel   = bus_sel;
    assign o_s5_sel   = bus_sel;
    assign o_s6_sel   = bus_sel;

    // Generate cyc/stb/we per slave: only the addressed slave sees CYC/STB;
    // all slaves share the address, data, sel and we lines.
    assign o_s0_cyc  = i_wb_cyc && sel_s0;
    assign o_s0_stb  = bus_stb && sel_s0;
    assign o_s0_we   = bus_we;

    assign o_s1_cyc  = i_wb_cyc && sel_s1;
    assign o_s1_stb  = bus_stb && sel_s1;
    assign o_s1_we   = bus_we;

    assign o_err_cyc = i_wb_cyc && sel_err;
    assign o_err_stb = bus_stb && sel_err;
    assign o_err_we  = bus_we;

    assign o_s3_cyc  = i_wb_cyc && sel_s3;
    assign o_s3_stb  = bus_stb && sel_s3;
    assign o_s3_we   = bus_we;

    assign o_s4_cyc  = i_wb_cyc && sel_s4;
    assign o_s4_stb  = bus_stb && sel_s4;
    assign o_s4_we   = bus_we;

    assign o_s5_cyc  = i_wb_cyc && sel_s5;
    assign o_s5_stb  = bus_stb && sel_s5;
    assign o_s5_we   = bus_we;

    assign o_s6_cyc  = i_wb_cyc && sel_s6;
    assign o_s6_stb  = bus_stb && sel_s6;
    assign o_s6_we   = bus_we;

    // ACK mux: return the ACK of the slave the (held) address selects
    always_comb begin
        case (region)
            R_S0:    slave_ack = i_s0_ack;
            R_S1:    slave_ack = i_s1_ack;
            R_S3:    slave_ack = i_s3_ack;
            R_S4:    slave_ack = i_s4_ack;
            R_S5:    slave_ack = i_s5_ack;
            R_S6:    slave_ack = i_s6_ack;
            default: slave_ack = i_err_ack;
        endcase
    end

    // Data mux
    always_comb begin
        case (region)
            R_S0:    o_wb_data = i_s0_data;
            R_S1:    o_wb_data = i_s1_data;
            R_S3:    o_wb_data = i_s3_data;
            R_S4:    o_wb_data = i_s4_data;
            R_S5:    o_wb_data = i_s5_data;
            R_S6:    o_wb_data = i_s6_data;
            default: o_wb_data = i_err_data;
        endcase
    end

endmodule : wb_mux
