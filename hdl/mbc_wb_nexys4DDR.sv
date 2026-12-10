/**
 * @file	mbc_wb_nexys4DDR.sv
 * @brief	Top level for the Microblaze Classic + wishbone SoC targeted for Nexys4 DDR board
 *
 * @author	Roy Kravitz (roy.kravitz@pdx.edu) and ChatGPT
 * @copyright Copyright (c) 2026 Roy Kravitz
 * @license MIT
 *
 * @date	15-July-2026
 * @version	1.0
 *
 * @detail
 * This is the top level module that instantiates the embedded system (embsys) and the wishbone bus subystem and connects the signals 
 * to the FPGA pins on the Nexys4 DDR board.
 *
 * Program memory is the board's 128 MB DDR2 (MIG in the block design, 0x8800_0000, cached by
 * the MicroBlaze I/D caches); the 32 KB local BRAM holds only the reset/interrupt vectors.
 * clk_wiz_0 makes the 100 MHz system clock, the MIG's 200 MHz system/reference clock,
 * the 50 MHz AXI Quad SPI ext_spi_clk and the 150 MHz CNN clock (clk_out4, wb_cnn_cdc).
 * The DDR2 pin locations and I/O standards come from the MIG's own constraints, so the
 * ddr2_* ports are not in the board XDC.
 *
 * QSPI flash (S25FL128S, the FPGA's configuration flash): AXI Quad SPI at 0x44A0_0000 in
 * the block design, quad mode, SCK = 50 MHz / 2 = 25 MHz.  SCK is the configuration clock
 * pin (CCLK), which the IP drives through its internal STARTUPE2, so it has no port here.
 * The bootloader in local BRAM uses it to copy the application from flash to DDR2.
 *
 * OV5640 camera (Waveshare OV5640 Camera Board (B), wb_camera in region 6) on Pmods
 * JA (D0-D7) and JB (VSYNC, HREF, SIOC, SIOD, RESET, PWDN, XCLK, PCLK).  SIOC, SIOD
 * and RESET are open drain (pulled up on the camera board); PWDN and XCLK are driven.
 */
 // SPDX-License-Identifier: MIT
 
module mbc_wb_nexys4DDR (
    input  wire        CLK100MHZ,

    // Buttons and switches
    input wire 		CPU_RESETN,
    input wire		BTNC,
    input wire		BTNU,
    input wire		BTNL,
    input wire		BTNR,
    input wire		BTND,
    input  wire [15:0] 	SW,
    
    // LEDs
    output wire [15:0]	LED,

    // RGB LEDs
    output wire 	LED16_B,
    output wire 	LED16_G,
    output wire 	LED16_R,
    
    output wire 	LED17_B,
    output wire 	LED17_G,
    output wire 	LED17_R,

    // 7‑segment display
    output wire		CA,
    output wire		CB,
    output wire		CC,
    output wire		CD,
    output wire		CE,
    output wire		CF,
    output wire		CG,
    output wire		DP,   
    output wire [0:7]   AN,

    // ST7796S SPI LCD (Pmod header JC)
    output wire		LCD_SCLK,
    output wire		LCD_MOSI,
    output wire		LCD_CS_N,
    output wire		LCD_DC,
    output wire		LCD_RST_N,
    output wire		LCD_BL,

    // ESP32 SPI link (Pmod header JD, the ESP32 is the SPI master)
    input  wire		ESP_SCLK,	// ESP32 SCLK -> FPGA
    input  wire		ESP_CS_N,	// ESP32 CS#  -> FPGA
    inout  wire		ESP_MOSI,	// ESP32 MOSI -> FPGA (quad IO0; FPGA drives it in a quad read)
    inout  wire		ESP_MISO,	// FPGA -> ESP32 MISO (quad IO1: ESP32 -> FPGA in a quad write)
    inout  wire		ESP_IO2,	// quad IO2 (ESP32 WP), both directions
    inout  wire		ESP_IO3,	// quad IO3 (ESP32 HD), both directions
    output wire		ESP_ATTN,	// FPGA -> ESP32 attention request

    // OV5640 camera (Pmod headers JA and JB)
    input  wire		CAM_PCLK,	// pixel clock (sampled, not used as a clock)
    input  wire		CAM_VSYNC,
    input  wire		CAM_HREF,
    input  wire [7:0]	CAM_D,		// board D0-D7 = sensor Y2-Y9
    output wire		CAM_XCLK,	// camera master clock (no oscillator on the board)
    output wire		CAM_PWDN,	// high = power down
    inout  wire		CAM_RESETN,	// open drain, 4.7k pull-up + RC on the board
    inout  wire		CAM_SIOC,	// SCCB clock, open drain, 4.7k pull-up on the board
    inout  wire		CAM_SIOD,	// SCCB data, open drain, 4.7k pull-up on the board

    // UART
    output wire        UART_RXD_OUT,
    input  wire        UART_TXD_IN,

    // Quad SPI configuration flash (SCK = CCLK, via STARTUPE2 inside the AXI Quad SPI)
    inout  wire [3:0]	QSPI_DQ,
    inout  wire		QSPI_CSN,

    // DDR2 SDRAM (128 MB, on-board) - pins set by the MIG constraints
    output wire [12:0]	ddr2_addr,
    output wire [2:0]	ddr2_ba,
    output wire		ddr2_ras_n,
    output wire		ddr2_cas_n,
    output wire		ddr2_we_n,
    output wire [0:0]	ddr2_ck_p,
    output wire [0:0]	ddr2_ck_n,
    output wire [0:0]	ddr2_cke,
    output wire [0:0]	ddr2_cs_n,
    output wire [1:0]	ddr2_dm,
    output wire [0:0]	ddr2_odt,
    inout  wire [15:0]	ddr2_dq,
    inout  wire [1:0]	ddr2_dqs_p,
    inout  wire [1:0]	ddr2_dqs_n
);

    // ------------------------------------------------------------
    // Clock and Reset logic - active‑low reset)
    // ------------------------------------------------------------
    wire sysclk;		// 100MHz in this configuration
    wire ddr2_clk;		// 200MHz MIG system + reference clock
    wire spi_clk;		// 50MHz AXI Quad SPI ext_spi_clk (flash SCK = 25MHz)
    wire cnn_clk;		// 150MHz CNN accelerator clock (wb_cnn_cdc)
    wire locked;		// PLL locked from clock generator (covers all four clocks)
    wire m_wb_reset;	// Wishbone bus reset from AXI/Wishbone bus bridge 

    // The system stays in reset until the board button is released and the
    // clock generator has locked.
    wire sysreset_n = CPU_RESETN & locked;
    wire wb_reset = ~sysreset_n | m_wb_reset;	// Wishbone bus reset is asserted high
      
    // ------------------------------------------------------------
    // System Clock
    // ------------------------------------------------------------  
    clk_wiz_0 u_clkgen
   (
    .clk_out1(sysclk),		// 100MHz for CPU, AXI, and WB
    .clk_out2(ddr2_clk),	// 200MHz for the MIG (DDR2)
    .clk_out3(spi_clk),		// 50MHz for the AXI Quad SPI (QSPI flash)
    .clk_out4(cnn_clk),		// 150MHz for the CNN accelerator
    .resetn(CPU_RESETN),
    .locked(locked),
    .clk_in1(CLK100MHZ)
    );
    
    // ------------------------------------------------------------
    // wb_subsystem debug port (if needed) - Normally left unconnected
    // -----------------------------------------------------------
    wire [31:0] wb_debug;
    
 
    /*********** debug/bring-up options **********/
    // test LEDs, switches, buttons totally in hardware
    //assign LED = {SW[15:5], (SW[4:0] & BTNS)};
    
    // UartLite debug - use LED[15] to show UART_RXD_Out
    //assign LED = {UART_RXD_OUT, LED[14:0]};
    
    // ------------------------------------------------------------
    // Swizzle for the 5 pushbuttons on the Nexys A7 (Nexys4 DDR) board
    wire [4:0] btns_raw;
    assign btns_raw = {BTNC, BTNU, BTND, BTNL, BTNR};
    
    // ------------------------------------------------------------
    // Swizzle for the RGB LEDs to match constraints file
    // -----------------------------------------------------------
    wire [2:0] RGB0_raw, RGB1_raw;

    // rgbled periphral outputs: {RED, GREEN, BLUE};
    assign {LED16_R, LED16_G, LED16_B} = {RGB0_raw[2], RGB0_raw[1], RGB0_raw[0]};
    assign {LED17_R, LED17_G, LED17_B} = {RGB1_raw[2], RGB1_raw[1], RGB1_raw[0]};


    // ------------------------------------------------------------
    // Swizzle for Nexys4 DDR single 8-digit display 7-segment display 
    // ------------------------------------------------------------   
    wire [6:0] seg_raw;   // g..a
    wire       dp_raw;    // decimal point
    wire [7:0] an_raw;    // 8 anodes for 8 digits
    wire       esp_miso_out, esp_miso_oe;	// ESP_MISO tri-state (quad SPI)
    wire       esp_io0_out, esp_io2_out, esp_io3_out, esp_qoe;	// quad read: IO0/IO2/IO3
    wire       cam_reset_low, cam_sioc_low, cam_siod_low;	// camera open-drain pins
    
    // 7‑segment raw signals from wb_subsystem
    // an_raw[7:4] → D0_AN (upper display) or upper digits for Nexys4 DDR
    // an_raw[3:0] → D1_AN (lower display) or lower digits for Nexys4 DDR
    
    // Anodes, AN[7] - leftmost digit, AN[0] rightmost digit
    assign {AN[7], AN[6], AN[5], AN[4]} = {an_raw[7], an_raw[6], an_raw[5], an_raw[4]};
    assign {AN[3], AN[2], AN[1], AN[0]} = {an_raw[3], an_raw[2], an_raw[1], an_raw[0]};
    
    // Segment pattern: wb_sevenseg:  (g..a),  constraints: (g..a)
    assign {CG, CF, CE, CD, CC, CB, CA} = seg_raw;
    assign DP = dp_raw;


    // ------------------------------------------------------------
    // Wishbone bus signals between axilit2wbsp bridge and our
    // wb_subsystem
    // ------------------------------------------------------------
    wire m_wb_cyc, m_wb_stb, m_wb_we, m_wb_ack, m_wb_err;
    wire [25:0] m_wb_adr; // word addressed
    wire [31:0] m_wb_dat_w, m_wb_dat_r;
    wire [3:0]  m_wb_sel;
    wire m_wb_stall;  // backpressure while a peripheral request awaits ACK (wb_mux)
    wire wb_irq0, wb_irq1, wb_irq2, wb_irq3;
    // No bus errors: unmapped regions are ACKed by the wb_err slave instead.
    assign m_wb_err = 1'b0;
    
    // turn the word_aligned wb address into the byte aligned address the wb peripherals expect
    logic [31:0] wb_byte_addr;
    assign wb_byte_addr = {4'b0000, m_wb_adr, 2'b00};


    // ------------------------------------------------------------
    // QSPI flash tri-state buffers.  The block design is instantiated directly
    // (not through its wrapper), so its SPI interface arrives as separate
    // _i/_o/_t signals; _t = 1 means high impedance (IOBUF convention).
    // ------------------------------------------------------------
    wire [3:0] qspi_io_i, qspi_io_o, qspi_io_t;
    wire       qspi_ss_i, qspi_ss_o, qspi_ss_t;

    genvar q;
    generate
        for (q = 0; q < 4; q++) begin : g_qspi_dq
            IOBUF u_qspi_dq_buf (.I(qspi_io_o[q]), .O(qspi_io_i[q]), .T(qspi_io_t[q]), .IO(QSPI_DQ[q]));
        end
    endgenerate
    IOBUF u_qspi_csn_buf (.I(qspi_ss_o), .O(qspi_ss_i), .T(qspi_ss_t), .IO(QSPI_CSN));


    // ------------------------------------------------------------
    // Instantiate the embedded system (embsys)
    // ------------------------------------------------------------        
    mbc_wb_embsys u_embsys (
        // system clock and reset
        .sysclk(sysclk),
        .sysreset_n(sysreset_n),	// also the MIG's sys_rst (active low)

        // DDR2 (MIG): 200MHz clock in, memory pins out
        .ddr2_clk_i(ddr2_clk),
        .ddr2_sdram_addr(ddr2_addr),
        .ddr2_sdram_ba(ddr2_ba),
        .ddr2_sdram_ras_n(ddr2_ras_n),
        .ddr2_sdram_cas_n(ddr2_cas_n),
        .ddr2_sdram_we_n(ddr2_we_n),
        .ddr2_sdram_ck_p(ddr2_ck_p),
        .ddr2_sdram_ck_n(ddr2_ck_n),
        .ddr2_sdram_cke(ddr2_cke),
        .ddr2_sdram_cs_n(ddr2_cs_n),
        .ddr2_sdram_dm(ddr2_dm),
        .ddr2_sdram_odt(ddr2_odt),
        .ddr2_sdram_dq(ddr2_dq),
        .ddr2_sdram_dqs_p(ddr2_dqs_p),
        .ddr2_sdram_dqs_n(ddr2_dqs_n),

        // UARTLite connections
        .usb_uart_rxd(UART_TXD_IN),	    // FT2232 output, FPGA input
        .usb_uart_txd(UART_RXD_OUT),	// FT2232 input, FPGA output

        // AXI Quad SPI (QSPI flash): 50MHz ext_spi_clk, data/CS through the IOBUFs above
        .spi_clk(spi_clk),
        .qspi_flash_io0_i(qspi_io_i[0]), .qspi_flash_io0_o(qspi_io_o[0]), .qspi_flash_io0_t(qspi_io_t[0]),
        .qspi_flash_io1_i(qspi_io_i[1]), .qspi_flash_io1_o(qspi_io_o[1]), .qspi_flash_io1_t(qspi_io_t[1]),
        .qspi_flash_io2_i(qspi_io_i[2]), .qspi_flash_io2_o(qspi_io_o[2]), .qspi_flash_io2_t(qspi_io_t[2]),
        .qspi_flash_io3_i(qspi_io_i[3]), .qspi_flash_io3_o(qspi_io_o[3]), .qspi_flash_io3_t(qspi_io_t[3]),
        .qspi_flash_ss_i(qspi_ss_i), .qspi_flash_ss_o(qspi_ss_o), .qspi_flash_ss_t(qspi_ss_t),

        // Wishbone bus connections
        .m_wb_ack_0(m_wb_ack),
        .m_wb_adr_0(m_wb_adr),
        .m_wb_cyc_0(m_wb_cyc),
        .m_wb_dat_r_0(m_wb_dat_r),
        .m_wb_dat_w_0(m_wb_dat_w),
        .m_wb_err_0(m_wb_err),
        .m_wb_reset_0(m_wb_reset),
        .m_wb_sel_0(m_wb_sel),
        .m_wb_stall_0(m_wb_stall),
        .m_wb_stb_0(m_wb_stb),
        .m_wb_we_0(m_wb_we),
        
        // Wishbone interrupt inputs to embedded system Interrupt controller
        .wb_irq0(wb_irq0),
        .wb_irq1(wb_irq1),
        .wb_irq2(wb_irq2),
        .wb_irq3(wb_irq3)	// CNN -> INTC input 6 (level-high)
     );
    
       
    // ------------------------------------------------------------
    // Instantiate the interface to all WB peripherals
    // ------------------------------------------------------------

    wb_subsystem u_wb_subsystem (
    	// clock and reset for the wishbone bus peripherals
    	.i_clk(sysclk),
    	.i_reset(wb_reset),	
    	.i_cnn_clk(cnn_clk),

    	// Wishbone master interface (from axil2wbsp)
    	.i_wb_cyc(m_wb_cyc),
    	.i_wb_stb(m_wb_stb),
    	.i_wb_we(m_wb_we),
    	.i_wb_addr(wb_byte_addr),
    	.i_wb_data(m_wb_dat_w),
    	.i_wb_sel(m_wb_sel),  
	.o_wb_ack(m_wb_ack),
	.o_wb_stall(m_wb_stall),
    	.o_wb_data(m_wb_dat_r),

    	// Optional IRQs from peripherals
    	.o_irq0(wb_irq0),
    	.o_irq1(wb_irq1),
    	.o_irq2(wb_irq2),
    	.o_irq3(wb_irq3),

    	// Board I/O - Buttons switches, leds, RGB LEDs
    	.btns(btns_raw),
    	.sw(SW),
    	.leds(LED),
    	.rgb1RGB(RGB0_raw),
    	.rgb2RGB(RGB1_raw),

	// 7 segment display controller outputs
    	.AN(an_raw),
    	.DP(dp_raw),
    	.Digits_Bits(seg_raw),

	// ST7796S LCD outputs
	.LCD_SCLK(LCD_SCLK),
	.LCD_MOSI(LCD_MOSI),
	.LCD_CS_N(LCD_CS_N),
	.LCD_DC(LCD_DC),
	.LCD_RST_N(LCD_RST_N),
	.LCD_BL(LCD_BL),

	// ESP32 SPI link
	.ESP_SCLK(ESP_SCLK),
	.ESP_CS_N(ESP_CS_N),
	.ESP_MOSI(ESP_MOSI),
	.ESP_MISO(esp_miso_out),
	.ESP_MISO_OE(esp_miso_oe),
	.ESP_IO1(ESP_MISO),
	.ESP_IO2(ESP_IO2),
	.ESP_IO3(ESP_IO3),
	.ESP_IO0_OUT(esp_io0_out),
	.ESP_IO2_OUT(esp_io2_out),
	.ESP_IO3_OUT(esp_io3_out),
	.ESP_QOE(esp_qoe),
	.ESP_ATTN(ESP_ATTN),

	// OV5640 camera
	.CAM_PCLK(CAM_PCLK),
	.CAM_VSYNC(CAM_VSYNC),
	.CAM_HREF(CAM_HREF),
	.CAM_D(CAM_D),
	.CAM_XCLK(CAM_XCLK),
	.CAM_PWDN(CAM_PWDN),
	.CAM_RESET_LOW(cam_reset_low),
	.CAM_SIOC_LOW(cam_sioc_low),
	.CAM_SIOD_LOW(cam_siod_low),
	.CAM_SIOD(CAM_SIOD),

    	// debug outputs
    	.wb_debug()		// normally unconnected
   );      

    // ESP32 MISO is bidirectional: the FPGA drives it, except during a quad
    // write, when it is the ESP32's IO1 data line (wb_esp_spi v2.0).
    assign ESP_MISO = esp_miso_oe ? esp_miso_out : 1'bz;
    // IO0 (MOSI), IO2 and IO3 are driven only in a quad read's data phase
    // (wb_esp_spi v2.4); the rest of the time the ESP32 drives them.
    assign ESP_MOSI = esp_qoe ? esp_io0_out : 1'bz;
    assign ESP_IO2  = esp_qoe ? esp_io2_out : 1'bz;
    assign ESP_IO3  = esp_qoe ? esp_io3_out : 1'bz;

    // Camera open-drain lines: pull low or release to the camera board's pull-ups.
    assign CAM_RESETN = cam_reset_low ? 1'b0 : 1'bz;
    assign CAM_SIOC   = cam_sioc_low  ? 1'b0 : 1'bz;
    assign CAM_SIOD   = cam_siod_low  ? 1'b0 : 1'bz;

endmodule: mbc_wb_nexys4DDR

