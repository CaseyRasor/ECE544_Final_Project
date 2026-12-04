/**
 * @file	ov5640_model.sv
 * @brief	Behavioural OV5640 model for tb_wb_camera: DVP timing + SCCB slave
 *
 * @detail
 * DVP: once streaming (register 0x3008 written with bit 6 = 0, or `streaming`
 * set by the testbench), sends frames of W x H RGB565 pixels, high byte first,
 * with its own PCLK (PCLK_NS, asynchronous to the FPGA clock).  D, HREF and
 * VSYNC change on the falling PCLK edge (rising if data_on_rising), VSYNC is
 * high for the first VS_LINES lines of each frame (low if vs_active_low), HREF
 * is high during the 2*W data bytes of a line (low if href_active_low).
 * Pixel (x, y) of frame f is pix(x, y, f); pixel (0, 0) holds f itself so a
 * checker can tell which frame it is looking at.
 *
 * SCCB: 7-bit address 0x3C (0x78 / 0x79), 16-bit register addresses, writes
 * auto-increment, reads return regs[ptr].  0x300A/0x300B read 0x56/0x40.
 * RESETB low clears the registers and stops streaming.
 */
`timescale 1ns / 1ps

module ov5640_model #(
    parameter real PCLK_NS = 81.0		// ~12.3 MHz, not a multiple of the 10 ns FPGA clock
) (
    input  logic       xclk,
    input  logic       resetb,
    input  logic       pwdn,
    input  wire        sioc,
    inout  wire        siod,
    output logic       pclk,
    output logic       vsync,
    output logic       href,
    output logic [7:0] d
);

    // ---------------- runtime configuration (set by the testbench) ----------------
    int  W = 320, H = 320;
    int  HBLANK   = 760;	// PCLK cycles per line after the data bytes
    int  VBLANK   = 20;		// blank lines before the data lines
    int  VS_LINES = 2;
    bit  vs_active_low   = 0;
    bit  href_active_low = 0;
    bit  data_on_rising  = 0;
    bit  swap_bytes      = 0;	// send the low byte first
    int  short_line      = -1;	// this data line is 2 pixels short (size error test)
    bit  streaming       = 0;
    int  frame           = 0;	// number of the frame being sent
    real pclk_ns         = PCLK_NS;

    function automatic logic [15:0] pix(input int x, input int y, input int f);
        logic [15:0] h;
        if (x == 0 && y == 0) return 16'(f);
        h = 16'(x * 73 + y * 151 + f * 2731);
        return h ^ (h >> 7) ^ 16'((y << 9) ^ x);
    endfunction

    // ---------------- registers ----------------
    logic [7:0] regs [logic [15:0]];
    task automatic reg_reset();
        regs.delete();
        regs[16'h300A] = 8'h56;
        regs[16'h300B] = 8'h40;
        regs[16'h3008] = 8'h42;		// software standby after reset
    endtask
    initial reg_reset();

    always @(negedge resetb) begin
        reg_reset();
        streaming = 0;
    end

    // ---------------- DVP output ----------------
    initial begin
        pclk = 0; vsync = 0; href = 0; d = 0;
        forever begin
            if (!streaming || !resetb || pwdn) begin
                vsync = vs_active_low;
                href  = href_active_low;
                #(pclk_ns / 2.0) pclk = !pclk;
                continue;
            end
            for (int line = 0; line < VBLANK + H; line++) begin
                int y = line - VBLANK;
                int nbytes = 2 * W - ((y == short_line) ? 4 : 0);
                for (int c = 0; c < 2 * W + HBLANK; c++) begin
                    logic [15:0] p;
                    logic        act;
                    // launch edge
                    #(pclk_ns / 2.0) pclk = data_on_rising ? 1'b1 : 1'b0;
                    act   = (y >= 0) && (c < nbytes);
                    vsync = (line < VS_LINES) ^ vs_active_low;
                    href  = act ^ href_active_low;
                    p     = (y >= 0) ? pix(c / 2, y, frame) : 16'h0;
                    if (!act) d = 8'h00;
                    else if ((c % 2 == 0) ^ swap_bytes) d = p[15:8];
                    else d = p[7:0];
                    // sampling edge
                    #(pclk_ns / 2.0) pclk = data_on_rising ? 1'b0 : 1'b1;
                end
            end
            frame++;
        end
    end

    // ---------------- SCCB slave ----------------
    logic sda_low = 0;
    assign siod = sda_low ? 1'b0 : 1'bz;

    bit         active = 0, rd_mode = 0, addr_ok = 0, master_nack = 0;
    bit         scl_rose = 0;		// a data clock has risen since the last fall
    int         bitn = 0, byten = 0;
    logic [7:0] sh, txb;
    logic [15:0] ptr;
    int         writes = 0, reads = 0;

    always @(negedge siod) if (sioc === 1'b1) begin	// START
        active = 1; bitn = 0; byten = 0; rd_mode = 0; addr_ok = 0; sda_low = 0; master_nack = 0;
        scl_rose = 0;
    end
    always @(posedge siod) if (sioc === 1'b1 && active) begin	// STOP
        active = 0; sda_low = 0;
    end

    always @(posedge sioc) if (active) begin
        scl_rose = 1;
        if (bitn < 8 && !(rd_mode && byten > 0))
            sh = {sh[6:0], (siod === 1'b0) ? 1'b0 : 1'b1};
        if (bitn == 8 && rd_mode && byten > 0)
            master_nack = (siod !== 1'b0);		// the master's ACK bit after a read byte
    end

    // the fall that ends the START condition is not a bit
    always @(negedge sioc) if (active && scl_rose) begin
        scl_rose = 0;
        bitn++;
        if (bitn < 8) begin
            if (rd_mode && byten > 0) sda_low = !txb[7 - bitn];
        end
        else if (bitn == 8) begin
            if (byten == 0) begin
                addr_ok = (sh[7:1] == 7'h3C);
                rd_mode = sh[0];
                sda_low = addr_ok;			// ACK our address
            end
            else if (!rd_mode) begin
                sda_low = addr_ok;
                if (addr_ok) begin
                    if (byten == 1) ptr[15:8] = sh;
                    else if (byten == 2) ptr[7:0] = sh;
                    else begin
                        regs[ptr] = sh;
                        writes++;
                        if (ptr == 16'h3008) streaming = !sh[6] && !sh[7];
                        ptr++;
                    end
                end
            end
            else begin
                sda_low = 0;				// master ACK/NACKs the read byte
            end
        end
        else begin					// ACK bit finished
            bitn = 0;
            byten++;
            sda_low = 0;
            if (rd_mode && addr_ok && !master_nack) begin
                txb = regs.exists(ptr) ? regs[ptr] : 8'h00;
                reads++;
                ptr++;
                sda_low = !txb[7];
            end
        end
    end

endmodule
