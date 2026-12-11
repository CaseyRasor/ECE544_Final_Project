/**
 * @file	wb_camera.sv
 * @brief	Wishbone peripheral for an OV5640 DVP camera (Waveshare OV5640 Camera Board (B))
 *
 * @date	06-Dec-2026
 * @version	1.1 (hardware JPEG encoder at 0x80)
 *
 * @detail
 * Connects the camera (Pmods JA/JB, see constraints) to the rest of the
 * system without the CPU touching pixels:
 *
 *   camera pins ─► cam_dvp_rx ─┬─► LCD FIFO (wb_lcd ext port): live view / frozen capture
 *   (or cam_testpattern)       ├─► esp_downscale in wb_esp_spi ─► CNN input (capture)
 *                              └─► 4 KB pixel FIFO ─► CAM_PIXDATA (CPU, capture)
 *
 * plus the camera's control lines: XCLK (the board has no oscillator),
 * RESETB, PWDN and an SCCB master (cam_sccb) for the register setup.
 *
 * The camera cannot be paused, so every consumer works frame by frame:
 *   - LIVE view (CAM_LIVE = 1): at each frame start, if the LCD FIFO holds at
 *     most CAM_LCDTHR entries, the frame goes to the LCD as a RAMWR command
 *     (0x2C) and W x H pixels.  Software sets the LCD window once; RAMWR
 *     restarts the panel's write pointer at the window's corner each frame.
 *     Otherwise the frame is skipped (CAM_DROPS[31:16]).  If the LCD FIFO
 *     fills during a frame, the rest of that frame is dropped (LCD_OVF,
 *     CAM_DROPS[15:0]) and the next frame starts clean.
 *   - CAPTURE (write CAM_CAPTURE): the first frame start at which every
 *     requested sink is ready sends one whole frame to the requested sinks:
 *     FIFO (pixel FIFO, cleared first), DS (downscaler -> CNN) and LCD.  A
 *     capture with LCD also clears CAM_LIVE, so the panel keeps showing
 *     exactly the captured (classified) frame.  CAP_DONE is set when line H
 *     ends; SIZE_ERR if a line inside the frame was not W pixels or the frame
 *     ended early.
 * Pixels outside W x H (CAM_SIZE) are never forwarded.
 *
 * Register map (offsets from the base, 32-bit accesses only):
 *   0x00 CAM_CTRL     RW [0] XCLK_EN    drive XCLK (CAM_XCLKDIV)                    (reset 0)
 *                        [1] PWDN       1 = drive PWDN high (power down).  Only if
 *                                       the board's R7 (0R PWDN->GND) is not fitted. (reset 0)
 *                        [2] RESET      1 = pull RESETB low (camera in reset)        (reset 1)
 *                        [4] DS_OWN     the camera feeds the ESP link's downscaler
 *                                       (CNN input) instead of the SPI link
 *                        [5] VSYNC_POL  0: frame starts at VSYNC rising, 1: falling
 *                        [6] HREF_POL   0: HREF high = line data, 1: low
 *                        [7] PCLK_POL   0: sample on PCLK rising, 1: falling
 *                        [9:8] DLY      sample 0-3 clocks after the PCLK edge
 *                        [10] SWAP      1: low byte of each pixel first
 *                        [11] TEST      use the built-in test pattern (CAM_TPCFG),
 *                                       not the camera pins
 *   0x04 CAM_STATUS   RO [0] VSYNC      VSYNC pin level
 *                        [1] HREF       a line is active
 *                        [2] PCLK_OK    PCLK edges seen in the last millisecond
 *                        [3] LCD_FRAME  the current frame is going to the LCD
 *                        [4] CAP_ARMED  a capture waits for a frame start
 *                        [5] CAP_BUSY   a capture frame is in progress
 *                        [6] SCCB_BUSY
 *                        [7] SCCB_NACK  the last SCCB command was not acknowledged
 *                    W1C [16] CAP_DONE  a capture finished (check the error bits)
 *                        [17] LCD_OVF   the LCD FIFO filled during an LCD frame
 *                        [18] FIFO_OVF  the pixel FIFO filled during a capture
 *                        [19] SIZE_ERR  a capture frame was not W x H
 *                        [20] FRAME     a frame started
 *   0x08 CAM_CAPTURE  RW write: arm a capture of the next frame to the sinks
 *                        [0] FIFO, [1] DS, [2] LCD (0 cancels an armed capture)
 *                        read: [2:0] armed sinks, [6:4] sinks of the capture in progress
 *   0x0C CAM_SIZE     RW [11:0] W pixels, [27:16] H lines              (reset 320 x 320)
 *   0x10 CAM_LASTSIZE RO [11:0] pixels in the last line, [27:16] lines in the last frame
 *   0x14 CAM_FRAMES   RO [15:0] frames started, [31:16] whole frames sent to the LCD
 *   0x18 CAM_FTIME    RO clocks (100 MHz) between the last two frame starts
 *   0x1C CAM_LTIME    RO [23:0] clocks between the last two line starts
 *   0x20 CAM_HTIME    RO [23:0] clocks HREF was active in the last line
 *   0x24 CAM_PCLKFREQ RO [15:0] PCLK sampling edges in the last millisecond (= kHz)
 *   0x28 CAM_PIXDATA  RO two RGB565 pixels, first in [15:0] (0 if the FIFO is empty)
 *   0x2C CAM_PIXLEVEL RO [15:0] words in the pixel FIFO, [31:16] FIFO depth in words
 *   0x30 CAM_SCCB     W  start an SCCB access: [31] READ, [23:8] register, [7:0] data
 *                     R  [7:0] data from the last read, [8] BUSY, [9] NACK
 *   0x34 CAM_SCCBCFG  RW [7:0] device ID (write address, 0x78), [31:16] quarter-bit
 *                        divider: SCL = 100 MHz / (4 * (N+1))   (reset 249 = 100 kHz)
 *   0x38 CAM_XCLKDIV  RW [7:0] XCLK = 100 MHz / (2 * (N+1))  (reset 1 = 25 MHz)
 *   0x3C CAM_LCDTHR   RW [15:0] a frame may start on the LCD when its FIFO level <= this (256)
 *   0x40 CAM_TPCFG    RW test pattern: [7:0] PCLK = 100 MHz / (2*(N+1)) (3 = 12.5 MHz),
 *                        [19:8] horizontal blanking in PCLKs (760), [31:24] blank lines (20)
 *   0x44 CAM_ID       RO 32'h4341_4D35 ("CAM5")
 *   0x48 CAM_DROPS    RO [15:0] LCD frames cut short (LCD_OVF), [31:16] frames skipped
 *                        because the LCD FIFO was above CAM_LCDTHR at the frame start
 *   0x4C CAM_LIVE     RW [0] live view to the LCD (cleared by an LCD capture)
 *
 * Hardware JPEG encoder (jpeg_enc.sv; 320 x 320 frames only, YCbCr 4:2:2,
 * Annex K Huffman tables): encodes whole camera frames, independent of the
 * sinks above.  Software writes the file header (SOI DQT SOF0 DHT SOS) and EOI;
 * the encoder delivers the scan.  Frames go into the output FIFO back to back;
 * JPG_LEN gives each frame's length in order (words of a frame: (len+3)/4).
 *   0x80 JPG_CTRL     RW [0] CONT   encode every frame
 *                        [1] ONE    encode the next frame (clears when it starts)
 *                        W  [2] RESET  clear the encoder, its FIFO and the length queue
 *   0x84 JPG_STATUS   RO [0] BUSY      a frame is being encoded
 *                        [1] LEN_AVAIL JPG_LEN holds a frame
 *                    W1C [16] DONE     a frame finished
 *                        [17] BAD      a frame was bad (strip overrun, output FIFO
 *                                      overflow, frame cut short): JPG_LEN[30]
 *                        [18] LEN_OVF  a frame finished while the length queue was full
 *   0x88 JPG_LEN      RO pops the next finished frame: [31] VALID, [30] BAD
 *                        (discard its words), [23:0] bytes of scan data
 *   0x8C JPG_DATA     RO next output word, first byte in [7:0] (0 if JPG_LEVEL = 0)
 *   0x90 JPG_LEVEL    RO [15:0] words waiting, [31:16] output FIFO depth in words
 *   0x94 JPG_QTAB     W  [22:16] entry (zigzag k, +64 for chroma), [15:0] round(65536 / Q)
 *
 * Bus notes: as the other MBC_WB peripherals (request captured on the
 * one-cycle STB, one outstanding access, 32-bit accesses, i_wb_sel ignored).
 */
 // SPDX-License-Identifier: MIT

`default_nettype none

module wb_camera #(
    parameter int PIX_LG = 10		// pixel FIFO depth = 2**PIX_LG words of two pixels (4 KB)
) (
    input  wire logic        i_clk,
    input  wire logic        i_reset,

    // Wishbone slave interface
    input  wire logic        i_wb_cyc,
    input  wire logic        i_wb_stb,
    input  wire logic        i_wb_we,
    input  wire logic [31:0] i_wb_addr,
    input  wire logic [31:0] i_wb_data,
    input  wire logic [3:0]  i_wb_sel,
    output logic [31:0]      o_wb_data,
    output logic             o_wb_ack,

    // camera pins
    input  wire logic        CAM_PCLK,
    input  wire logic        CAM_VSYNC,
    input  wire logic        CAM_HREF,
    input  wire logic [7:0]  CAM_D,
    output logic             CAM_XCLK,
    output logic             CAM_PWDN,		// driven (high = power down)
    output logic             CAM_RESET_LOW,	// 1: pull RESETB low (open drain)
    output logic             CAM_SIOC_LOW,	// 1: pull SIOC low (open drain)
    output logic             CAM_SIOD_LOW,	// 1: pull SIOD low (open drain)
    input  wire logic        CAM_SIOD,		// SIOD pin, read back

    // to the LCD transmit FIFO (wb_lcd external port)
    output logic             o_lcd_wr,
    output logic [35:0]      o_lcd_entry,
    input  wire logic        i_lcd_full,
    input  wire logic [15:0] i_lcd_level,

    // to the image downscaler (wb_esp_spi external input)
    output logic             o_ds_sel,
    output logic             o_ds_valid,
    output logic [7:0]       o_ds_byte
);

    localparam logic [31:0] CAM_ID_VALUE = 32'h4341_4D35;	// "CAM5"

    // Register word indexes (byte offset / 4) for the camera block at 0x00..0x4C
    localparam logic [4:0] R_CTRL     = 5'h00;
    localparam logic [4:0] R_STATUS   = 5'h01;
    localparam logic [4:0] R_CAPTURE  = 5'h02;
    localparam logic [4:0] R_SIZE     = 5'h03;
    localparam logic [4:0] R_LASTSIZE = 5'h04;
    localparam logic [4:0] R_FRAMES   = 5'h05;
    localparam logic [4:0] R_FTIME    = 5'h06;
    localparam logic [4:0] R_LTIME    = 5'h07;
    localparam logic [4:0] R_HTIME    = 5'h08;
    localparam logic [4:0] R_PCLKFREQ = 5'h09;
    localparam logic [4:0] R_PIXDATA  = 5'h0A;
    localparam logic [4:0] R_PIXLEVEL = 5'h0B;
    localparam logic [4:0] R_SCCB     = 5'h0C;
    localparam logic [4:0] R_SCCBCFG  = 5'h0D;
    localparam logic [4:0] R_XCLKDIV  = 5'h0E;
    localparam logic [4:0] R_LCDTHR   = 5'h0F;
    localparam logic [4:0] R_TPCFG    = 5'h10;
    localparam logic [4:0] R_ID       = 5'h11;
    localparam logic [4:0] R_DROPS    = 5'h12;
    localparam logic [4:0] R_LIVE     = 5'h13;
    // JPEG encoder, offset 0x80 + 4 * n
    localparam logic [4:0] J_CTRL     = 5'h00;
    localparam logic [4:0] J_STATUS   = 5'h01;
    localparam logic [4:0] J_LEN      = 5'h02;
    localparam logic [4:0] J_DATA     = 5'h03;
    localparam logic [4:0] J_LEVEL    = 5'h04;
    localparam logic [4:0] J_QTAB     = 5'h05;
    localparam int         JPG_OUT_LG = 10;		// output FIFO 4 KB (one RAMB36)

    // LCD FIFO entry = {type[1:0], repeat count[17:0], data[15:0]} (see wb_lcd):
    // a command byte, or a pixel sent `count` times.  LCD_RAMWR starts a
    // frame's pixel stream at the panel window's corner.
    localparam logic [1:0]  T_CMD   = 2'b00;
    localparam logic [1:0]  T_PIXEL = 2'b10;
    localparam logic [35:0] LCD_RAMWR = {T_CMD, 18'd1, 8'h00, 8'h2C};

    //--------------------------------------------------------------------------
    // Registers
    //--------------------------------------------------------------------------
    // CAM_CTRL fields and the other RW registers, as in the register map
    logic        xclk_en, pwdn, cam_rst, ds_own;
    logic        vs_pol, hr_pol, pc_pol, swap, test;
    logic [1:0]  dly;
    logic        live;
    logic [11:0] img_w, img_h;
    logic [7:0]  sccb_id;
    logic [15:0] sccb_qdiv;
    logic [7:0]  xclk_div;
    logic [15:0] lcd_thr;
    logic [7:0]  tp_div;
    logic [11:0] tp_hblank;
    logic [7:0]  tp_vblank;

    // sticky status
    logic        st_cap_done, st_lcd_ovf, st_fifo_ovf, st_size_err, st_frame;

    // bus decode (the register block is at the end)
    logic [4:0]  wa;
    logic        acc, wr, rd;
    logic [4:0]  clr_bits;		// W1C of CAP_DONE, LCD_OVF, FIFO_OVF, SIZE_ERR, FRAME
    logic        pix_rd_pend;	// CAM_PIXDATA read waiting one clock for the FIFO output
    logic        sccb_start, sccb_read, sccb_busy, sccb_nack;
    logic [15:0] sccb_reg;
    logic [7:0]  sccb_wdata, sccb_rdata;

    //--------------------------------------------------------------------------
    // Test pattern and input select
    //--------------------------------------------------------------------------
    logic       tp_pclk, tp_vsync, tp_href;
    logic [7:0] tp_d;

    cam_testpattern u_tp (
        .i_clk    (i_clk),
        .i_rst    (i_reset),
        .i_en     (test),
        .i_div    (tp_div),
        .i_w      (img_w),
        .i_h      (img_h),
        .i_hblank (tp_hblank),
        .i_vblank (tp_vblank),
        .o_pclk   (tp_pclk),
        .o_vsync  (tp_vsync),
        .o_href   (tp_href),
        .o_d      (tp_d)
    );

    // The test pattern is generated in this clock domain; it goes through the
    // same synchronizers as the pins (harmless, and identical timing).
    logic       in_pclk, in_vsync, in_href;
    logic [7:0] in_d;
    assign in_pclk  = test ? tp_pclk  : CAM_PCLK;
    assign in_vsync = test ? tp_vsync : CAM_VSYNC;
    assign in_href  = test ? tp_href  : CAM_HREF;
    assign in_d     = test ? tp_d     : CAM_D;

    //--------------------------------------------------------------------------
    // DVP receiver
    //--------------------------------------------------------------------------
    logic        rx_fs, rx_ls, rx_le, rx_edge, rx_pv;
    logic [15:0] rx_pix;
    logic [11:0] rx_x, rx_y, rx_last_w, rx_lines;
    logic        rx_vsync, rx_href;

    cam_dvp_rx u_rx (
        .i_clk         (i_clk),
        .i_rst         (i_reset),
        .i_pclk        (in_pclk),
        .i_vsync       (in_vsync),
        .i_href        (in_href),
        .i_d           (in_d),
        .i_vsync_pol   (vs_pol),
        .i_href_pol    (hr_pol),
        .i_pclk_pol    (pc_pol),
        .i_dly         (dly),
        .i_swap        (swap),
        .o_frame_start (rx_fs),
        .o_line_start  (rx_ls),
        .o_line_end    (rx_le),
        .o_pclk_edge   (rx_edge),
        .o_pix_valid   (rx_pv),
        .o_pix         (rx_pix),
        .o_x           (rx_x),
        .o_y           (rx_y),
        .o_vsync       (rx_vsync),
        .o_href        (rx_href),
        .o_last_w      (rx_last_w),
        .o_lines       (rx_lines)
    );

    //--------------------------------------------------------------------------
    // Measurements
    //--------------------------------------------------------------------------
    // Free-running counters, captured at frame / line boundaries; they saturate
    // instead of wrapping so a stopped camera reads as "very long", not small.
    logic [31:0] ftime_cnt, ftime;
    logic [23:0] ltime_cnt, ltime, htime_cnt, htime;
    logic [16:0] ms_cnt;
    logic [15:0] edge_cnt, pclk_khz;
    logic [15:0] frames, lcd_frames, lcd_cut, lcd_skip;
    logic [11:0] last_w, last_h;
    logic [11:0] cur_lines;	// lines finished in the current frame (rx_lines is already 0 at rx_fs)

    always_ff @(posedge i_clk) begin
        if (i_reset) begin
            ftime_cnt <= '0; ftime <= '0;
            ltime_cnt <= '0; ltime <= '0;
            htime_cnt <= '0; htime <= '0;
            ms_cnt    <= '0; edge_cnt <= '0; pclk_khz <= '0;
            frames    <= '0;
            last_w    <= '0; last_h <= '0; cur_lines <= '0;
        end
        else begin
            ftime_cnt <= (ftime_cnt == 32'hFFFF_FFFF) ? ftime_cnt : ftime_cnt + 32'd1;
            ltime_cnt <= (ltime_cnt == 24'hFF_FFFF) ? ltime_cnt : ltime_cnt + 24'd1;
            if (rx_href) htime_cnt <= (htime_cnt == 24'hFF_FFFF) ? htime_cnt : htime_cnt + 24'd1;

            if (rx_fs) begin
                ftime     <= ftime_cnt;
                ftime_cnt <= 32'd1;
                frames    <= frames + 16'd1;
                last_h    <= cur_lines;
                cur_lines <= '0;
            end
            if (rx_ls) begin
                ltime     <= ltime_cnt;
                ltime_cnt <= 24'd1;
                htime_cnt <= 24'd1;
            end
            if (rx_le) begin
                htime     <= htime_cnt;
                last_w    <= rx_last_w;
                if (!rx_fs) cur_lines <= rx_lines;
            end

            // PCLK edges per millisecond
            if (ms_cnt == 17'd99_999) begin
                ms_cnt   <= '0;
                pclk_khz <= edge_cnt + (rx_edge ? 16'd1 : 16'd0);
                edge_cnt <= '0;
            end
            else begin
                ms_cnt <= ms_cnt + 17'd1;
                if (rx_edge && edge_cnt != 16'hFFFF) edge_cnt <= edge_cnt + 16'd1;
            end
        end
    end

    //--------------------------------------------------------------------------
    // Frame routing: LCD, downscaler, pixel FIFO
    //--------------------------------------------------------------------------
    logic        f_lcd, f_ds, f_fifo;	// this frame goes to ...
    logic        f_live;		// f_lcd came from live view (counts whole frames)
    logic        cap_busy;
    logic [2:0]  cap_req, cap_sinks;
    logic        cap_write;		// bus write to CAM_CAPTURE this cycle
    logic [2:0]  cap_wdata;
    logic        live_write, live_wdata;

    // The downscaler takes bytes: each pixel is sent as its high byte, then
    // (next clock) its low byte.  The pixel FIFO takes two pixels per word.
    logic        ds_lo_pend;	// low byte still to send
    logic [7:0]  ds_lo;
    logic        pair_half;		// first pixel of a FIFO pair is in pair_lo
    logic [15:0] pair_lo;

    // pixel FIFO
    logic        pf_wr, pf_rd, pf_clr, pf_full, pf_empty;
    logic [31:0] pf_din, pf_dout;
    logic [PIX_LG:0] pf_level;

    // lcd_ready: the LCD FIFO holds at most CAM_LCDTHR entries; in_win: pixel inside CAM_SIZE; frame_end:
    // line H just finished.
    logic lcd_ready, in_win, frame_end;
    assign lcd_ready = (i_lcd_level <= lcd_thr);
    assign in_win    = (rx_x < img_w) && (rx_y < img_h);
    assign frame_end = rx_le && (rx_lines == img_h);

    always_ff @(posedge i_clk) begin
        o_lcd_wr   <= 1'b0;
        o_ds_valid <= 1'b0;
        pf_wr      <= 1'b0;
        pf_clr     <= 1'b0;

        if (i_reset) begin
            f_lcd       <= 1'b0;
            f_ds        <= 1'b0;
            f_fifo      <= 1'b0;
            f_live      <= 1'b0;
            cap_busy    <= 1'b0;
            cap_req     <= '0;
            cap_sinks   <= '0;
            live        <= 1'b0;
            ds_lo_pend  <= 1'b0;
            pair_half   <= 1'b0;
            lcd_frames  <= '0;
            lcd_cut     <= '0;
            lcd_skip    <= '0;
            st_cap_done <= 1'b0;
            st_lcd_ovf  <= 1'b0;
            st_fifo_ovf <= 1'b0;
            st_size_err <= 1'b0;
            st_frame    <= 1'b0;
            o_lcd_entry <= '0;
            o_ds_byte   <= '0;
            pf_din      <= '0;
        end
        else begin
            // bus writes (W1C of the sticky bits is in the bus block via clr_*)
            if (cap_write)  cap_req <= cap_wdata;
            if (live_write) live    <= live_wdata;
            if (clr_bits[0]) st_cap_done <= 1'b0;
            if (clr_bits[1]) st_lcd_ovf  <= 1'b0;
            if (clr_bits[2]) st_fifo_ovf <= 1'b0;
            if (clr_bits[3]) st_size_err <= 1'b0;
            if (clr_bits[4]) st_frame    <= 1'b0;

            // second byte of a pixel for the downscaler
            if (ds_lo_pend) begin
                o_ds_valid <= 1'b1;
                o_ds_byte  <= ds_lo;
                ds_lo_pend <= 1'b0;
            end

            // ---- pixels ----
            if (rx_pv && in_win) begin
                if (f_lcd) begin
                    if (i_lcd_full) begin
                        st_lcd_ovf <= 1'b1;
                        f_lcd      <= 1'b0;
                        lcd_cut    <= lcd_cut + 16'd1;
                    end
                    else begin
                        o_lcd_wr    <= 1'b1;
                        o_lcd_entry <= {T_PIXEL, 18'd1, rx_pix};
                    end
                end
                if (f_ds) begin
                    o_ds_valid <= 1'b1;
                    o_ds_byte  <= rx_pix[15:8];
                    ds_lo      <= rx_pix[7:0];
                    ds_lo_pend <= 1'b1;
                end
                if (f_fifo) begin
                    if (!pair_half) begin
                        pair_lo   <= rx_pix;
                        pair_half <= 1'b1;
                    end
                    else begin
                        pair_half <= 1'b0;
                        if (pf_full) begin
                            st_fifo_ovf <= 1'b1;
                            f_fifo      <= 1'b0;
                        end
                        else begin
                            pf_wr  <= 1'b1;
                            pf_din <= {rx_pix, pair_lo};
                        end
                    end
                end
            end

            // ---- line end: size check and frame end ----
            if (rx_le && cap_busy && rx_lines <= img_h && rx_last_w != img_w)
                st_size_err <= 1'b1;
            if (frame_end) begin
                if (f_lcd && f_live) lcd_frames <= lcd_frames + 16'd1;
                f_lcd  <= 1'b0;
                f_ds   <= 1'b0;
                f_fifo <= 1'b0;
                f_live <= 1'b0;
                if (cap_busy) begin
                    cap_busy    <= 1'b0;
                    st_cap_done <= 1'b1;
                end
            end

            // ---- frame start: pick this frame's sinks ----
            if (rx_fs) begin
                st_frame <= 1'b1;
                if (cap_busy && !frame_end) begin	// the previous capture frame ended early
                    cap_busy    <= 1'b0;
                    st_cap_done <= 1'b1;
                    st_size_err <= 1'b1;
                end
                f_lcd     <= 1'b0;
                f_ds      <= 1'b0;
                f_fifo    <= 1'b0;
                f_live    <= 1'b0;
                pair_half <= 1'b0;
                // An armed capture starts now unless an LCD capture must wait
                // for the LCD FIFO; live view continues on frames that are not
                // captured to the LCD.
                if (cap_req != 3'd0 && !cap_write && (!cap_req[2] || lcd_ready)) begin
                    cap_busy  <= 1'b1;
                    cap_sinks <= cap_req;
                    cap_req   <= '0;
                    f_fifo    <= cap_req[0];
                    f_ds      <= cap_req[1];
                    pf_clr    <= cap_req[0];
                    if (cap_req[2]) begin
                        live        <= 1'b0;	// freeze on the captured frame
                        f_lcd       <= 1'b1;
                        o_lcd_wr    <= 1'b1;
                        o_lcd_entry <= LCD_RAMWR;
                    end
                    else if (live && lcd_ready) begin
                        f_lcd       <= 1'b1;
                        f_live      <= 1'b1;
                        o_lcd_wr    <= 1'b1;
                        o_lcd_entry <= LCD_RAMWR;
                    end
                    else if (live) begin
                        lcd_skip <= lcd_skip + 16'd1;
                    end
                end
                else if (live) begin
                    if (lcd_ready) begin
                        f_lcd       <= 1'b1;
                        f_live      <= 1'b1;
                        o_lcd_wr    <= 1'b1;
                        o_lcd_entry <= LCD_RAMWR;
                    end
                    else begin
                        lcd_skip <= lcd_skip + 16'd1;
                    end
                end
            end

            // live view switched off: stop sending at once (entry boundary)
            if (live_write && !live_wdata && f_live) begin
                f_lcd  <= 1'b0;
                f_live <= 1'b0;
            end
        end
    end

    // CAM_CTRL.DS_OWN selects the camera (instead of the SPI link) as the
    // downscaler's byte source inside wb_esp_spi.
    assign o_ds_sel = ds_own;

    //--------------------------------------------------------------------------
    // Pixel FIFO (one RAMB36 at PIX_LG = 10)
    //--------------------------------------------------------------------------
    lcd_fifo #(
        .W  (32),
        .LG (PIX_LG)
    ) u_pix_fifo (
        .i_clk   (i_clk),
        .i_rst   (i_reset),
        .i_clr   (pf_clr),
        .i_wr    (pf_wr),
        .i_din   (pf_din),
        .i_rd    (pf_rd),
        .o_dout  (pf_dout),
        .o_full  (pf_full),
        .o_empty (pf_empty),
        .o_level (pf_level)
    );

    //--------------------------------------------------------------------------
    // SCCB master
    //--------------------------------------------------------------------------
    cam_sccb u_sccb (
        .i_clk     (i_clk),
        .i_rst     (i_reset),
        .i_qdiv    (sccb_qdiv),
        .i_id      (sccb_id),
        .i_start   (sccb_start),
        .i_read    (sccb_read),
        .i_reg     (sccb_reg),
        .i_wdata   (sccb_wdata),
        .o_busy    (sccb_busy),
        .o_nack    (sccb_nack),
        .o_rdata   (sccb_rdata),
        .o_scl_low (CAM_SIOC_LOW),
        .o_sda_low (CAM_SIOD_LOW),
        .i_sda     (CAM_SIOD)
    );

    //--------------------------------------------------------------------------
    // XCLK: 100 MHz / (2 * (xclk_div+1)), from a flip-flop
    //--------------------------------------------------------------------------
    logic [7:0] xclk_cnt;
    always_ff @(posedge i_clk) begin
        if (i_reset || !xclk_en) begin
            xclk_cnt <= '0;
            CAM_XCLK <= 1'b0;
        end
        else if (xclk_cnt >= xclk_div) begin
            xclk_cnt <= '0;
            CAM_XCLK <= !CAM_XCLK;
        end
        else begin
            xclk_cnt <= xclk_cnt + 8'd1;
        end
    end

    assign CAM_PWDN      = pwdn;
    assign CAM_RESET_LOW = cam_rst;

    //--------------------------------------------------------------------------
    // Wishbone registers
    //--------------------------------------------------------------------------
    // JPEG encoder signals
    logic        jacc, jd_pend, jd_rd, lq_pop;
    logic        jpg_cont, jpg_one, jpg_rst, jpg_en;
    logic        jst_done, jst_bad, jst_lovf;
    logic [2:0]  lq_n;
    logic [24:0] lq [0:3];		// {bad, bytes}: lengths of finished frames, oldest in [0]
    logic [31:0] jenc_data;
    logic        jenc_valid, jenc_busy, jenc_done, jenc_bad;
    logic [JPG_OUT_LG+1:0] jenc_level;
    logic [23:0] jenc_len;

    // Decode: bits [15:7] pick the camera block (0) or the JPEG block (1,
    // i.e. offsets 0x80..); [6:2] is the register word.
    assign wa = i_wb_addr[6:2];
    assign acc = i_wb_cyc && i_wb_stb && (i_wb_addr[15:7] == 9'd0);
    assign jacc = i_wb_cyc && i_wb_stb && (i_wb_addr[15:7] == 9'd1);
    assign wr  = i_wb_cyc && i_wb_stb && i_wb_we;
    assign rd  = i_wb_cyc && i_wb_stb && !i_wb_we;

    assign cap_write  = wr && acc && (wa == R_CAPTURE);
    assign cap_wdata  = i_wb_data[2:0];
    assign live_write = wr && acc && (wa == R_LIVE);
    assign live_wdata = i_wb_data[0];
    assign clr_bits   = (wr && acc && (wa == R_STATUS)) ? i_wb_data[20:16] : 5'd0;
    assign pf_rd      = rd && acc && (wa == R_PIXDATA) && !pf_empty;

    always_ff @(posedge i_clk) begin
        sccb_start <= 1'b0;
        if (i_reset) begin
            o_wb_ack    <= 1'b0;
            o_wb_data   <= '0;
            pix_rd_pend <= 1'b0;
            jd_pend     <= 1'b0;
            xclk_en     <= 1'b0;
            pwdn        <= 1'b0;
            cam_rst     <= 1'b1;
            ds_own      <= 1'b0;
            vs_pol      <= 1'b0;
            hr_pol      <= 1'b0;
            pc_pol      <= 1'b0;
            dly         <= 2'd0;
            swap        <= 1'b0;
            test        <= 1'b0;
            img_w       <= 12'd320;
            img_h       <= 12'd320;
            sccb_id     <= 8'h78;
            sccb_qdiv   <= 16'd249;
            xclk_div    <= 8'd1;
            lcd_thr     <= 16'd256;
            tp_div      <= 8'd3;
            tp_hblank   <= 12'd760;
            tp_vblank   <= 8'd20;
            sccb_read   <= 1'b0;
            sccb_reg    <= '0;
            sccb_wdata  <= '0;
        end
        else begin
            o_wb_ack <= 1'b0;

            if (pix_rd_pend) begin
                // the FIFO's registered output is valid now
                pix_rd_pend <= 1'b0;
                o_wb_ack    <= 1'b1;
                o_wb_data   <= pf_dout;
            end
            else if (jd_pend) begin
                // JPG_DATA: the next word reaches the output stage
                if (jenc_valid) begin
                    jd_pend   <= 1'b0;
                    o_wb_ack  <= 1'b1;
                    o_wb_data <= jenc_data;
                end
            end
            else if (i_wb_cyc && i_wb_stb) begin
                if (jacc) begin
                    // JPEG encoder registers (writes: see the JPEG block below)
                    o_wb_ack  <= 1'b1;
                    o_wb_data <= '0;
                    if (!i_wb_we) begin
                        case (wa)
                            J_CTRL:   o_wb_data <= {30'h0, jpg_one, jpg_cont};
                            J_STATUS: o_wb_data <= {13'h0, jst_lovf, jst_bad, jst_done,
                                                    14'h0, (lq_n != 3'd0), jenc_busy};
                            J_LEN:    o_wb_data <= (lq_n != 3'd0) ? {1'b1, lq[0][24], 6'h0, lq[0][23:0]} : 32'h0;
                            J_DATA: begin
                                if (jenc_valid)
                                    o_wb_data <= jenc_data;		// jd_rd pops it
                                else if (jenc_level != '0) begin
                                    o_wb_ack <= 1'b0;			// coming from the FIFO
                                    jd_pend  <= 1'b1;
                                end
                            end
                            J_LEVEL:  o_wb_data <= {16'(1 << JPG_OUT_LG), 16'(jenc_level)};
                            default:  o_wb_data <= '0;
                        endcase
                    end
                end
                else if (!acc) begin
                    o_wb_ack  <= 1'b1;
                    o_wb_data <= '0;
                end
                else if (i_wb_we) begin
                    o_wb_ack <= 1'b1;
                    case (wa)
                        R_CTRL: begin
                            xclk_en <= i_wb_data[0];
                            pwdn    <= i_wb_data[1];
                            cam_rst <= i_wb_data[2];
                            ds_own  <= i_wb_data[4];
                            vs_pol  <= i_wb_data[5];
                            hr_pol  <= i_wb_data[6];
                            pc_pol  <= i_wb_data[7];
                            dly     <= i_wb_data[9:8];
                            swap    <= i_wb_data[10];
                            test    <= i_wb_data[11];
                        end
                        R_SIZE: begin
                            img_w <= i_wb_data[11:0];
                            img_h <= i_wb_data[27:16];
                        end
                        R_SCCB: begin
                            if (!sccb_busy) begin
                                sccb_start <= 1'b1;
                                sccb_read  <= i_wb_data[31];
                                sccb_reg   <= i_wb_data[23:8];
                                sccb_wdata <= i_wb_data[7:0];
                            end
                        end
                        R_SCCBCFG: begin
                            sccb_id   <= i_wb_data[7:0];
                            sccb_qdiv <= i_wb_data[31:16];
                        end
                        R_XCLKDIV: xclk_div <= i_wb_data[7:0];
                        R_LCDTHR:  lcd_thr  <= i_wb_data[15:0];
                        R_TPCFG: begin
                            tp_div    <= i_wb_data[7:0];
                            tp_hblank <= i_wb_data[19:8];
                            tp_vblank <= i_wb_data[31:24];
                        end
                        default: ;	// STATUS (W1C), CAPTURE and LIVE are handled above
                    endcase
                end
                else if (wa == R_PIXDATA) begin
                    if (pf_empty) begin
                        o_wb_ack  <= 1'b1;
                        o_wb_data <= '0;
                    end
                    else begin
                        pix_rd_pend <= 1'b1;	// pf_rd pops this cycle
                    end
                end
                else begin
                    o_wb_ack <= 1'b1;
                    case (wa)
                        R_CTRL:     o_wb_data <= {20'h0, test, swap, dly, pc_pol, hr_pol, vs_pol,
                                                  ds_own, 1'b0, cam_rst, pwdn, xclk_en};
                        R_STATUS:   o_wb_data <= {11'h0, st_frame, st_size_err, st_fifo_ovf,
                                                  st_lcd_ovf, st_cap_done, 8'h0,
                                                  sccb_nack, sccb_busy, cap_busy, (cap_req != 3'd0),
                                                  f_lcd, (pclk_khz != 16'd0), rx_href, rx_vsync};
                        R_CAPTURE:  o_wb_data <= {25'h0, cap_busy ? cap_sinks : 3'd0, 1'b0, cap_req};
                        R_SIZE:     o_wb_data <= {4'h0, img_h, 4'h0, img_w};
                        R_LASTSIZE: o_wb_data <= {4'h0, last_h, 4'h0, last_w};
                        R_FRAMES:   o_wb_data <= {lcd_frames, frames};
                        R_FTIME:    o_wb_data <= ftime;
                        R_LTIME:    o_wb_data <= {8'h0, ltime};
                        R_HTIME:    o_wb_data <= {8'h0, htime};
                        R_PCLKFREQ: o_wb_data <= {16'h0, pclk_khz};
                        R_PIXLEVEL: o_wb_data <= {16'(1 << PIX_LG), 16'(pf_level)};
                        R_SCCB:     o_wb_data <= {22'h0, sccb_nack, sccb_busy || sccb_start, sccb_rdata};
                        R_SCCBCFG:  o_wb_data <= {sccb_qdiv, 8'h0, sccb_id};
                        R_XCLKDIV:  o_wb_data <= {24'h0, xclk_div};
                        R_LCDTHR:   o_wb_data <= {16'h0, lcd_thr};
                        R_TPCFG:    o_wb_data <= {tp_vblank, 4'h0, tp_hblank, tp_div};
                        R_ID:       o_wb_data <= CAM_ID_VALUE;
                        R_DROPS:    o_wb_data <= {lcd_skip, lcd_cut};
                        R_LIVE:     o_wb_data <= {31'h0, live};
                        default:    o_wb_data <= '0;
                    endcase
                end
            end
        end
    end

    //--------------------------------------------------------------------------
    // JPEG encoder
    //--------------------------------------------------------------------------
    logic jwr;
    assign jwr = wr && jacc;
    // Pop the encoder's output word when a JPG_DATA read takes it; pop the
    // length queue when JPG_LEN is read.
    assign jd_rd  = jd_pend ? jenc_valid : (rd && jacc && (wa == J_DATA) && jenc_valid && !pix_rd_pend);
    assign lq_pop = rd && jacc && (wa == J_LEN) && (lq_n != 3'd0) && !pix_rd_pend && !jd_pend;

    always_ff @(posedge i_clk) begin
        jpg_rst <= 1'b0;
        if (i_reset) begin
            jpg_cont <= 1'b0;
            jpg_one  <= 1'b0;
            jst_done <= 1'b0;
            jst_bad  <= 1'b0;
            jst_lovf <= 1'b0;
            lq_n     <= '0;
        end
        else begin
            if (jwr && wa == J_CTRL) begin
                jpg_cont <= i_wb_data[0];
                jpg_one  <= i_wb_data[1];
                jpg_rst  <= i_wb_data[2];
            end
            else if (rx_fs && jpg_en)
                jpg_one <= 1'b0;		// the encoder takes this frame
            if (jwr && wa == J_STATUS) begin
                if (i_wb_data[16]) jst_done <= 1'b0;
                if (i_wb_data[17]) jst_bad  <= 1'b0;
                if (i_wb_data[18]) jst_lovf <= 1'b0;
            end
            // length queue (4 frames)
            if (jpg_rst) lq_n <= '0;
            else begin
                logic [2:0] n;
                n = lq_n;
                if (lq_pop) begin
                    lq[0] <= lq[1]; lq[1] <= lq[2]; lq[2] <= lq[3];
                    n = n - 3'd1;
                end
                if (jenc_done) begin
                    jst_done <= 1'b1;
                    if (jenc_bad) jst_bad <= 1'b1;
                    if (n == 3'd4) jst_lovf <= 1'b1;
                    else begin
                        lq[n[1:0]] <= {jenc_bad, jenc_len};
                        n = n + 3'd1;
                    end
                end
                lq_n <= n;
            end
        end
    end

    // only whole 320 x 320 frames are encoded
    assign jpg_en = (jpg_cont || jpg_one) && (img_w == 12'd320) && (img_h == 12'd320);

    jpeg_enc #(
        .W      (320),
        .H      (320),
        .OUT_LG (JPG_OUT_LG)
    ) u_jpeg (
        .i_clk         (i_clk),
        .i_rst         (i_reset || jpg_rst),
        .i_enable      (jpg_en),
        .i_frame_start (rx_fs),
        .i_pix_valid   (rx_pv && in_win),
        .i_pix         (rx_pix),
        .i_x           (rx_x),
        .i_y           (rx_y),
        .i_q_we        (jwr && wa == J_QTAB),
        .i_q_addr      (i_wb_data[22:16]),
        .i_q_data      (i_wb_data[15:0]),
        .i_rd          (jd_rd),
        .o_rd_data     (jenc_data),
        .o_rd_valid    (jenc_valid),
        .o_level       (jenc_level),
        .o_busy        (jenc_busy),
        .o_done        (jenc_done),
        .o_bad         (jenc_bad),
        .o_len         (jenc_len)
    );

    // unused (keeps lint quiet about the deliberately ignored inputs)
    logic unused_ok;
    assign unused_ok = &{1'b0, i_wb_sel, rx_y[0]};

endmodule: wb_camera

`default_nettype wire
