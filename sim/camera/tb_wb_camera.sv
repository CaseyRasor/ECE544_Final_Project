/**
 * @file	tb_wb_camera.sv
 * @brief	Self-checking testbench for wb_camera with wb_lcd and wb_esp_spi
 *
 * @detail
 * DUT: wb_camera (hdl/camera) connected as in wb_subsystem: its LCD port to a
 * real wb_lcd (whose SPI pins are decoded here like the ST7796S would) and its
 * downscaler port to a real wb_esp_spi (JPEG = 0).  The camera is
 * ov5640_model.sv (DVP timing with an asynchronous PCLK + an SCCB slave).
 *
 * Checks:
 *   1  reset values and ID
 *   2  XCLK frequency and divider
 *   3  SCCB: chip ID read, register write/read back, NACK, SCL rate
 *   4  frame measurements (size, PCLK frequency, frame/line time)
 *   5  capture to the pixel FIFO, every pixel checked
 *   6  built-in test pattern, every pixel checked
 *   7  inverted VSYNC/HREF/PCLK polarity and swapped bytes; wrong VSYNC edge
 *   8  short line -> SIZE_ERR
 *   9  full 320x320 capture to the pixel FIFO and the downscaler: CNN words
 *      compared with esp_downscale fed the exact frame
 *  10  live view: whole frames on the LCD, every pixel checked
 *  11  capture DS + LCD while live: live stops, the LCD shows the CNN's frame
 *  12  LCD too slow for the camera: frames cut (LCD_OVF), pixels never misplaced
 *  13  CPU LCD writes work again after live view
 */
`timescale 1ns / 1ps

module tb_wb_camera;

    // ---------------- clock / reset ----------------
    logic clk = 0, rst = 1;
    always #5 clk = ~clk;

    // ---------------- Wishbone master (shared) ----------------
    logic        cyc = 0, stb = 0, we = 0;
    logic [31:0] addr = 0, wdata = 0;
    logic [31:0] rdata;
    logic        ack;
    logic [2:0]  region;
    assign region = addr[18:16];

    localparam logic [31:0] CAM = 32'h0006_0000;
    localparam logic [31:0] LCD = 32'h0003_0000;
    localparam logic [31:0] ESP = 32'h0004_0000;

    logic        cam_ack, lcd_ack, esp_ack;
    logic [31:0] cam_rd, lcd_rd, esp_rd;
    assign ack   = cam_ack | lcd_ack | esp_ack;
    assign rdata = (region == 3'd6) ? cam_rd : (region == 3'd3) ? lcd_rd : esp_rd;

    // ---------------- camera pins ----------------
    logic       cam_xclk, cam_pwdn, cam_rst_low, sioc_low, siod_low;
    wire        sioc, siod;
    logic       pclk, vsync, href;
    logic [7:0] d;
    pullup (sioc);
    pullup (siod);
    assign sioc = sioc_low ? 1'b0 : 1'bz;
    assign siod = siod_low ? 1'b0 : 1'bz;

    ov5640_model cam (
        .xclk(cam_xclk), .resetb(!cam_rst_low), .pwdn(cam_pwdn),
        .sioc(sioc), .siod(siod),
        .pclk(pclk), .vsync(vsync), .href(href), .d(d)
    );

    // ---------------- DUT + LCD + ESP link ----------------
    logic        cam_lcd_wr, lcd_full;
    logic [35:0] cam_lcd_entry;
    logic [15:0] lcd_level;
    logic        ds_sel, ds_valid;
    logic [7:0]  ds_byte;
    logic        ds_we;
    logic [31:0] ds_word;

    wb_camera #(.PIX_LG(10)) dut (
        .i_clk(clk), .i_reset(rst),
        .i_wb_cyc(cyc && region == 3'd6), .i_wb_stb(stb && region == 3'd6), .i_wb_we(we),
        .i_wb_addr(addr), .i_wb_data(wdata), .i_wb_sel(4'hF),
        .o_wb_data(cam_rd), .o_wb_ack(cam_ack),
        .CAM_PCLK(pclk), .CAM_VSYNC(vsync), .CAM_HREF(href), .CAM_D(d),
        .CAM_XCLK(cam_xclk), .CAM_PWDN(cam_pwdn), .CAM_RESET_LOW(cam_rst_low),
        .CAM_SIOC_LOW(sioc_low), .CAM_SIOD_LOW(siod_low), .CAM_SIOD(siod),
        .o_lcd_wr(cam_lcd_wr), .o_lcd_entry(cam_lcd_entry),
        .i_lcd_full(lcd_full), .i_lcd_level(lcd_level),
        .o_ds_sel(ds_sel), .o_ds_valid(ds_valid), .o_ds_byte(ds_byte)
    );

    logic lcd_sclk, lcd_mosi, lcd_cs_n, lcd_dc, lcd_rst_n, lcd_bl, lcd_irq;
    wb_lcd #(.FIFO_LG(9)) lcd (
        .i_clk(clk), .i_reset(rst),
        .i_wb_cyc(cyc && region == 3'd3), .i_wb_stb(stb && region == 3'd3), .i_wb_we(we),
        .i_wb_addr(addr), .i_wb_data(wdata), .i_wb_sel(4'hF),
        .o_wb_data(lcd_rd), .o_wb_ack(lcd_ack),
        .LCD_SCLK(lcd_sclk), .LCD_MOSI(lcd_mosi), .LCD_CS_N(lcd_cs_n), .LCD_DC(lcd_dc),
        .LCD_RST_N(lcd_rst_n), .LCD_BL(lcd_bl), .o_irq(lcd_irq),
        .i_ext_wr(cam_lcd_wr), .i_ext_entry(cam_lcd_entry),
        .o_fifo_full(lcd_full), .o_fifo_level(lcd_level)
    );

    logic esp_miso, esp_miso_oe, esp_attn, esp_irq;
    wb_esp_spi #(.RX_LG(12), .TX_LG(10), .JPEG(0)) esp (
        .i_clk(clk), .i_reset(rst),
        .i_wb_cyc(cyc && region == 3'd4), .i_wb_stb(stb && region == 3'd4), .i_wb_we(we),
        .i_wb_addr(addr), .i_wb_data(wdata), .i_wb_sel(4'hF),
        .o_wb_data(esp_rd), .o_wb_ack(esp_ack),
        .ESP_SCLK(1'b0), .ESP_CS_N(1'b1), .ESP_MOSI(1'b0), .ESP_MISO(esp_miso),
        .ESP_MISO_OE(esp_miso_oe), .ESP_IO1(1'b0), .ESP_IO2(1'b0), .ESP_IO3(1'b0),
        .ESP_ATTN(esp_attn), .o_ds_we(ds_we), .o_ds_word(ds_word),
        .i_ext_ds_sel(ds_sel), .i_ext_ds_valid(ds_valid), .i_ext_ds_byte(ds_byte),
        .o_irq(esp_irq)
    );

    // encoder input of the frame test 14 encodes
    bit          jdump_on = 0;
    logic [15:0] jpix [$];
    always @(posedge clk)
        if (jdump_on && dut.u_jpeg.wr_on && dut.u_jpeg.i_pix_valid && jpix.size() < 320 * 320)
            jpix.push_back(dut.u_jpeg.i_pix);

    // ---------------- register offsets ----------------
    localparam logic [7:0] C_CTRL = 8'h00, C_STATUS = 8'h04, C_CAPTURE = 8'h08, C_SIZE = 8'h0C,
                           C_LASTSIZE = 8'h10, C_FRAMES = 8'h14, C_FTIME = 8'h18, C_LTIME = 8'h1C,
                           C_HTIME = 8'h20, C_PCLKFREQ = 8'h24, C_PIXDATA = 8'h28, C_PIXLEVEL = 8'h2C,
                           C_SCCB = 8'h30, C_SCCBCFG = 8'h34, C_XCLKDIV = 8'h38, C_LCDTHR = 8'h3C,
                           C_TPCFG = 8'h40, C_ID = 8'h44, C_DROPS = 8'h48, C_LIVE = 8'h4C;
    localparam logic [31:0] CTRL_XCLK = 32'h1, CTRL_PWDN = 32'h2, CTRL_RESET = 32'h4,
                            CTRL_DS = 32'h10, CTRL_VSPOL = 32'h20, CTRL_HRPOL = 32'h40,
                            CTRL_PCPOL = 32'h80, CTRL_SWAP = 32'h400, CTRL_TEST = 32'h800;
    localparam logic [31:0] ST_CAP_DONE = 32'h1_0000, ST_LCD_OVF = 32'h2_0000,
                            ST_FIFO_OVF = 32'h4_0000, ST_SIZE_ERR = 32'h8_0000, ST_FRAME = 32'h10_0000;

    int errors = 0;
    `define CHECK(cond, msg) if (!(cond)) begin $error msg; errors++; end

    // ---------------- bus tasks ----------------
    task automatic wb_xfer(input logic w, input logic [31:0] a, input logic [31:0] dat,
                           output logic [31:0] q);
        @(posedge clk);
        cyc <= 1; stb <= 1; we <= w; addr <= a; wdata <= dat;
        @(posedge clk);
        stb <= 0;
        while (!ack) @(posedge clk);
        q = rdata;
        cyc <= 0; we <= 0;
    endtask
    task automatic wr(input logic [31:0] a, input logic [31:0] dat);
        logic [31:0] q; wb_xfer(1, a, dat, q);
    endtask
    task automatic rd(input logic [31:0] a, output logic [31:0] q);
        wb_xfer(0, a, 0, q);
    endtask
    task automatic sccb_cmd(input bit read, input logic [15:0] r, input logic [7:0] v,
                            output logic [7:0] q, output bit nack);
        logic [31:0] s;
        wr(CAM + C_SCCB, {read, 7'h0, r, v});
        do rd(CAM + C_SCCB, s); while (s[8]);
        q = s[7:0];
        nack = s[9];
    endtask

    task automatic wait_status(input logic [31:0] mask, input int timeout_us, output bit ok);
        logic [31:0] s;
        realtime t0 = $realtime;
        ok = 0;
        forever begin
            rd(CAM + C_STATUS, s);
            if ((s & mask) == mask) begin ok = 1; return; end
            if ($realtime - t0 > timeout_us * 1000.0) return;
            repeat (20) @(posedge clk);
        end
    endtask

    // wait for n frame starts (STATUS.FRAME)
    task automatic wait_frames(input int n);
        bit ok;
        for (int i = 0; i < n; i++) begin
            wr(CAM + C_STATUS, ST_FRAME);
            wait_status(ST_FRAME, 200_000, ok);
            `CHECK(ok, ("no frame start"))
        end
    endtask

    // ---------------- downscaler words (DUT) ----------------
    logic [31:0] ds_got [$];
    always @(posedge clk) if (ds_we) ds_got.push_back(ds_word);

    // ---------------- reference downscaler ----------------
    logic        ref_start = 0, ref_valid = 0;
    logic [7:0]  ref_byte = 0;
    logic        ref_we, ref_done;
    logic [31:0] ref_word;
    logic [13:0] ref_count;
    esp_downscale u_ref (
        .i_clk(clk), .i_rst(rst), .i_start(ref_start), .i_enable(1'b1), .i_depth24(1'b0),
        .i_valid(ref_valid), .i_byte(ref_byte), .o_we(ref_we), .o_word(ref_word),
        .o_count(ref_count), .o_done(ref_done)
    );
    logic [31:0] ref_got [$];
    always @(posedge clk) if (ref_we) ref_got.push_back(ref_word);

    task automatic ref_downscale(input int f);
        ref_got.delete();
        @(posedge clk) ref_start <= 1;
        @(posedge clk) ref_start <= 0;
        for (int y = 0; y < 320; y++)
            for (int x = 0; x < 320; x++) begin
                logic [15:0] p = cam.pix(x, y, f);
                @(posedge clk) begin ref_valid <= 1; ref_byte <= p[15:8]; end
                @(posedge clk) begin ref_valid <= 1; ref_byte <= p[7:0]; end
            end
        @(posedge clk) ref_valid <= 0;
        repeat (20) @(posedge clk);
    endtask

    // ---------------- LCD SPI decoder (ST7796S side) ----------------
    int  lcd_bits = 0;
    logic [7:0] lcd_sh;
    int  lcd_w = 320, lcd_h = 320;
    bit  lcd_in_frame = 0, lcd_hi_pend = 0;
    logic [7:0]  lcd_hi;
    int  lcd_npx = 0, lcd_cur_f = 0;
    int  lcd_frames_ok = 0, lcd_frames_bad = 0, lcd_partial = 0, lcd_last_f = -1;
    int  lcd_px_errors = 0, lcd_frame_errors = 0;
    logic [7:0] lcd_last_cmd;
    int  lcd_cmds = 0;

    task automatic lcd_end_frame();
        if (lcd_in_frame && lcd_npx != 0 && lcd_npx < lcd_w * lcd_h) lcd_partial++;
        lcd_in_frame = 0;
    endtask

    task automatic lcd_pixel(input logic [15:0] p);
        if (lcd_npx == 0) begin
            lcd_cur_f = p;
            lcd_frame_errors = 0;
        end
        else begin
            int x = lcd_npx % lcd_w, y = lcd_npx / lcd_w;
            logic [15:0] e = cam.pix(x, y, lcd_cur_f);
            if (p !== e) begin
                if (lcd_px_errors < 5)
                    $display("  LCD pixel %0d,%0d of frame %0d: got %h expected %h", x, y, lcd_cur_f, p, e);
                lcd_px_errors++;
                lcd_frame_errors++;
            end
        end
        lcd_npx++;
        if (lcd_npx == lcd_w * lcd_h) begin
            if (lcd_frame_errors == 0) lcd_frames_ok++; else lcd_frames_bad++;
            lcd_last_f = lcd_cur_f;
            lcd_in_frame = 0;
        end
    endtask

    always @(posedge lcd_cs_n) lcd_bits = 0;
    always @(posedge lcd_sclk) if (!lcd_cs_n) begin
        lcd_sh = {lcd_sh[6:0], lcd_mosi};
        lcd_bits++;
        if (lcd_bits == 8) begin
            lcd_bits = 0;
            if (!lcd_dc) begin
                lcd_cmds++;
                lcd_last_cmd = lcd_sh;
                lcd_end_frame();
                if (lcd_sh == 8'h2C) begin
                    lcd_in_frame = 1;
                    lcd_npx = 0;
                    lcd_hi_pend = 0;
                end
            end
            else if (lcd_in_frame) begin
                if (!lcd_hi_pend) begin
                    lcd_hi = lcd_sh;
                    lcd_hi_pend = 1;
                end
                else begin
                    lcd_hi_pend = 0;
                    lcd_pixel({lcd_hi, lcd_sh});
                end
            end
        end
    end

    // ---------------- capture helpers ----------------
    // Read a captured frame from the pixel FIFO while it arrives; returns the
    // frame number (pixel 0) and the number of mismatching pixels.
    task automatic fifo_capture(input int w, input int h, input bit tp, output int f,
                                output int bad, output logic [31:0] status);
        logic [31:0] q, lvl;
        logic [15:0] px [$];
        bit ok;
        int need = w * h / 2;
        realtime t0 = $realtime;
        px.delete();
        wr(CAM + C_STATUS, 32'h1F_0000);		// clear sticky bits
        wr(CAM + C_CAPTURE, 32'h1);			// FIFO
        while (px.size() < 2 * need) begin
            rd(CAM + C_PIXLEVEL, lvl);
            if (lvl[15:0] != 0) begin
                rd(CAM + C_PIXDATA, q);
                px.push_back(q[15:0]);
                px.push_back(q[31:16]);
            end
            else begin
                rd(CAM + C_STATUS, q);
                if (q[16] && lvl[15:0] == 0) break;	// done and drained
                if ($realtime - t0 > 400_000_000.0) break;
            end
        end
        wait_status(ST_CAP_DONE, 100_000, ok);
        rd(CAM + C_STATUS, status);
        `CHECK(px.size() == 2 * need, ("FIFO capture: %0d pixels, expected %0d", px.size(), 2 * need))
        bad = 0;
        f = -1;
        if (px.size() == 0) return;
        if (!tp) begin
            f = px[0];
            foreach (px[i]) begin
                logic [15:0] e = cam.pix(i % w, i / w, f);
                if (px[i] !== e) begin
                    if (bad < 5) $display("  pixel %0d,%0d: got %h expected %h", i % w, i / w, px[i], e);
                    bad++;
                end
            end
        end
        else begin
            // test pattern: find the frame number that matches
            int best = -1, best_bad = 1 << 30;
            for (int ff = 0; ff < 256; ff++) begin
                int b = 0;
                foreach (px[i]) begin
                    if (px[i] !== u_tp_ref(i % w, i / w, h, ff)) b++;
                    if (b > best_bad) break;
                end
                if (b < best_bad) begin best_bad = b; best = ff; end
                if (b == 0) break;
            end
            f = best;
            bad = best_bad;
        end
    endtask

    // same formula as cam_testpattern.sv pattern_pixel()
    function automatic logic [15:0] u_tp_ref(input int x, input int y, input int h, input int f);
        logic [15:0] bars [8] = '{16'hFFFF, 16'hFFE0, 16'h07FF, 16'h07E0, 16'hF81F, 16'hF800, 16'h001F, 16'h0000};
        logic [11:0] xs = 12'(x + 2 * (f & 8'hFF));
        logic [11:0] xx = 12'(x);
        if (y + 32 >= h) return {xx[8:4], xx[8:3], xx[8:4]};
        return bars[xs[7:5]];
    endfunction

    task automatic set_small_frames();
        cam.W = 64; cam.H = 16; cam.HBLANK = 200; cam.VBLANK = 4;
        wr(CAM + C_SIZE, {4'h0, 12'd16, 4'h0, 12'd64});
    endtask
    task automatic set_full_frames();
        cam.W = 320; cam.H = 320; cam.HBLANK = 760; cam.VBLANK = 6;
        wr(CAM + C_SIZE, {4'h0, 12'd320, 4'h0, 12'd320});
    endtask

    // ---------------- XCLK measurement ----------------
    realtime xclk_last = 0, xclk_period = 0;
    always @(posedge cam_xclk) begin
        if (xclk_last != 0) xclk_period = $realtime - xclk_last;
        xclk_last = $realtime;
    end

    // ---------------- SCL period ----------------
    realtime scl_last = 0, scl_period = 0;
    always @(posedge sioc) begin
        if (scl_last != 0) scl_period = $realtime - scl_last;
        scl_last = $realtime;
    end

    // ---------------- test sequence ----------------
    initial begin
        logic [31:0] q;
        logic [7:0]  v;
        bit          nack, ok;
        int          f, bad;
        logic [31:0] st;
        int          ctrl;

        repeat (10) @(posedge clk);
        rst = 0;
        repeat (10) @(posedge clk);

        // ---- 1. reset values ----
        rd(CAM + C_ID, q);       `CHECK(q == 32'h4341_4D35, ("ID %h", q))
        rd(CAM + C_CTRL, q);     `CHECK(q == CTRL_RESET, ("CTRL reset value %h", q))
        rd(CAM + C_SIZE, q);     `CHECK(q == {4'h0, 12'd320, 4'h0, 12'd320}, ("SIZE %h", q))
        rd(CAM + C_SCCBCFG, q);  `CHECK(q == {16'd249, 8'h0, 8'h78}, ("SCCBCFG %h", q))
        rd(CAM + C_XCLKDIV, q);  `CHECK(q == 32'd1, ("XCLKDIV %h", q))
        rd(CAM + C_LCDTHR, q);   `CHECK(q == 32'd256, ("LCDTHR %h", q))
        rd(CAM + C_TPCFG, q);    `CHECK(q == {8'd20, 4'h0, 12'd760, 8'd3}, ("TPCFG %h", q))
        rd(CAM + C_LIVE, q);     `CHECK(q == 32'd0, ("LIVE %h", q))
        rd(CAM + C_PIXLEVEL, q); `CHECK(q == {16'd1024, 16'd0}, ("PIXLEVEL %h", q))
        `CHECK(cam_rst_low === 1'b1 && cam_pwdn === 1'b0 && cam_xclk === 1'b0, ("reset pin states"))
        `CHECK(sioc === 1'b1 && siod === 1'b1, ("SCCB lines not released"))
        $display("[%0t] 1. reset values done", $time);

        // ---- 2. XCLK ----
        wr(CAM + C_CTRL, CTRL_XCLK | CTRL_RESET);
        repeat (40) @(posedge clk);
        `CHECK(xclk_period > 39.9 && xclk_period < 40.1, ("XCLK period %0.1f ns, expected 40", xclk_period))
        wr(CAM + C_XCLKDIV, 32'd2);
        repeat (60) @(posedge clk);
        `CHECK(xclk_period > 59.9 && xclk_period < 60.1, ("XCLK period %0.1f ns, expected 60", xclk_period))
        wr(CAM + C_XCLKDIV, 32'd1);
        wr(CAM + C_CTRL, CTRL_XCLK);			// release RESETB
        repeat (10) @(posedge clk);
        `CHECK(cam_rst_low === 1'b0, ("RESETB still held"))
        wr(CAM + C_CTRL, CTRL_XCLK | CTRL_PWDN);
        repeat (2) @(posedge clk);
        `CHECK(cam_pwdn === 1'b1, ("PWDN not driven"))
        wr(CAM + C_CTRL, CTRL_XCLK);
        $display("[%0t] 2. XCLK done", $time);

        // ---- 3. SCCB ----
        sccb_cmd(1, 16'h300A, 0, v, nack);
        `CHECK(!nack && v == 8'h56, ("chip ID high %h nack %0d", v, nack))
        `CHECK(scl_period > 9900 && scl_period < 10100, ("SCL period %0.0f ns, expected 10000", scl_period))
        wr(CAM + C_SCCBCFG, {16'd24, 8'h0, 8'h78});	// 1 MHz for the rest of the test
        sccb_cmd(1, 16'h300B, 0, v, nack);
        `CHECK(!nack && v == 8'h40, ("chip ID low %h nack %0d", v, nack))
        sccb_cmd(0, 16'h3103, 8'h11, v, nack);
        `CHECK(!nack, ("write NACKed"))
        `CHECK(cam.regs[16'h3103] == 8'h11, ("model register 0x3103 = %h", cam.regs[16'h3103]))
        sccb_cmd(1, 16'h3103, 0, v, nack);
        `CHECK(!nack && v == 8'h11, ("read back %h", v))
        sccb_cmd(0, 16'h4300, 8'hA5, v, nack);
        sccb_cmd(1, 16'h4300, 0, v, nack);
        `CHECK(v == 8'hA5, ("read back 0x4300 = %h", v))
        wr(CAM + C_SCCBCFG, {16'd24, 8'h0, 8'h42});	// wrong device
        sccb_cmd(1, 16'h300A, 0, v, nack);
        `CHECK(nack, ("no NACK from a missing device"))
        rd(CAM + C_STATUS, q);
        `CHECK(q[7], ("STATUS.SCCB_NACK not set"))
        wr(CAM + C_SCCBCFG, {16'd24, 8'h0, 8'h78});
        $display("[%0t] 3. SCCB done (%0d writes, %0d reads seen by the model)", $time, cam.writes, cam.reads);

        // ---- 4. streaming + measurements (small frames) ----
        set_small_frames();
        sccb_cmd(0, 16'h3008, 8'h02, v, nack);		// wake: the model starts streaming
        `CHECK(cam.streaming, ("model not streaming"))
        wait_frames(3);
        rd(CAM + C_LASTSIZE, q);
        `CHECK(q == {4'h0, 12'd16, 4'h0, 12'd64}, ("LASTSIZE %h", q))
        repeat (110_000) @(posedge clk);			// one PCLK measurement window
        rd(CAM + C_PCLKFREQ, q);
        `CHECK(q > 12_300 && q < 12_400, ("PCLKFREQ %0d kHz, expected 12346", q))
        rd(CAM + C_LTIME, q);
        `CHECK(q > 2650 && q < 2665, ("LTIME %0d, expected 2657", q))
        rd(CAM + C_FTIME, q);
        `CHECK(q > 53_000 && q < 53_200, ("FTIME %0d, expected 53136", q))
        rd(CAM + C_HTIME, q);
        `CHECK(q > 1030 && q < 1045, ("HTIME %0d, expected 1037", q))
        rd(CAM + C_STATUS, q);
        `CHECK(q[2], ("PCLK_OK not set"))
        $display("[%0t] 4. measurements done", $time);

        // ---- 5. FIFO capture ----
        fifo_capture(64, 16, 0, f, bad, st);
        `CHECK(bad == 0, ("%0d pixel errors", bad))
        `CHECK((st & 32'h1F_0000) == (ST_CAP_DONE | ST_FRAME), ("status after capture %h", st))
        $display("[%0t] 5. FIFO capture of frame %0d done", $time, f);

        // ---- 6. test pattern ----
        // 48 lines: 16 lines of moving colour bars, then the 32-line grey ramp
        wr(CAM + C_SIZE, {4'h0, 12'd48, 4'h0, 12'd64});
        wr(CAM + C_TPCFG, {8'd4, 4'h0, 12'd100, 8'd3});
        wr(CAM + C_CTRL, CTRL_XCLK | CTRL_TEST);
        wait_frames(2);
        rd(CAM + C_LASTSIZE, q);
        `CHECK(q == {4'h0, 12'd48, 4'h0, 12'd64}, ("test pattern LASTSIZE %h", q))
        rd(CAM + C_PCLKFREQ, q);
        fifo_capture(64, 48, 1, f, bad, st);
        `CHECK(bad == 0, ("test pattern: %0d pixel errors (best frame %0d)", bad, f))
        `CHECK((st & 32'h0E_0000) == 0, ("test pattern status %h", st))
        wr(CAM + C_CTRL, CTRL_XCLK);
        wr(CAM + C_SIZE, {4'h0, 12'd16, 4'h0, 12'd64});
        $display("[%0t] 6. test pattern (frame %0d) done", $time, f);

        // ---- 7. polarities and byte swap ----
        cam.vs_active_low = 1; cam.href_active_low = 1; cam.data_on_rising = 1; cam.swap_bytes = 1;
        wr(CAM + C_CTRL, CTRL_XCLK | CTRL_VSPOL | CTRL_HRPOL | CTRL_PCPOL | CTRL_SWAP);
        wait_frames(2);
        fifo_capture(64, 16, 0, f, bad, st);
        `CHECK(bad == 0, ("inverted polarities: %0d pixel errors", bad))
        `CHECK((st & 32'h0E_0000) == 0, ("inverted polarities status %h", st))
        // the other VSYNC edge (end of the pulse) still frames correctly
        wr(CAM + C_CTRL, CTRL_XCLK | CTRL_HRPOL | CTRL_PCPOL | CTRL_SWAP);
        wait_frames(2);
        fifo_capture(64, 16, 0, f, bad, st);
        `CHECK(bad == 0, ("other VSYNC edge: %0d pixel errors", bad))
        `CHECK((st & 32'h0E_0000) == 0, ("other VSYNC edge status %h", st))
        cam.vs_active_low = 0; cam.href_active_low = 0; cam.data_on_rising = 0; cam.swap_bytes = 0;
        wr(CAM + C_CTRL, CTRL_XCLK);
        wait_frames(2);
        $display("[%0t] 7. polarity / swap done", $time);

        // ---- 8. short line -> SIZE_ERR ----
        cam.short_line = 5;
        wr(CAM + C_STATUS, 32'h1F_0000);
        wr(CAM + C_CAPTURE, 32'h1);
        wait_status(ST_CAP_DONE, 10_000, ok);
        rd(CAM + C_STATUS, st);
        `CHECK(ok && st[19], ("SIZE_ERR not set (status %h)", st))
        cam.short_line = -1;
        while (1) begin	// drain the FIFO
            rd(CAM + C_PIXLEVEL, q);
            if (q[15:0] == 0) break;
            rd(CAM + C_PIXDATA, q);
        end
        $display("[%0t] 8. size error done", $time);

        // ---- 9. full frame to the pixel FIFO and the downscaler (CNN input) ----
        set_full_frames();
        wait_frames(2);
        wr(CAM + C_CTRL, CTRL_XCLK | CTRL_DS);
        wr(ESP + 32'h40, 32'h1);			// DSCTRL: EN (restart at row 0)
        ds_got.delete();
        wr(CAM + C_STATUS, 32'h1F_0000);
        wr(CAM + C_CAPTURE, 32'h3);			// FIFO + DS
        begin
            logic [15:0] px [$];
            realtime t0 = $realtime;
            while (px.size() < 320 * 320) begin
                rd(CAM + C_PIXLEVEL, q);
                if (q[15:0] != 0) begin
                    rd(CAM + C_PIXDATA, q);
                    px.push_back(q[15:0]);
                    px.push_back(q[31:16]);
                end
                if ($realtime - t0 > 100_000_000.0) break;
            end
            `CHECK(px.size() == 320 * 320, ("full frame: %0d pixels", px.size()))
            f = px[0];
            bad = 0;
            foreach (px[i]) if (px[i] !== cam.pix(i % 320, i / 320, f)) bad++;
            `CHECK(bad == 0, ("full frame: %0d pixel errors", bad))
        end
        wait_status(ST_CAP_DONE, 10_000, ok);
        rd(CAM + C_STATUS, st);
        `CHECK((st & 32'h1F_0000) == (ST_CAP_DONE | ST_FRAME), ("full capture status %h", st))
        rd(ESP + 32'h44, q);
        `CHECK(q == 32'd12288, ("DSCOUNT %0d, expected 12288", q))
        rd(ESP + 32'h40, q);
        `CHECK(q[8], ("downscaler DONE not set (DSCTRL %h)", q))
        ref_downscale(f);
        `CHECK(ds_got.size() == 12288 && ref_got.size() == 12288,
               ("CNN words: DUT %0d, reference %0d", ds_got.size(), ref_got.size()))
        bad = 0;
        foreach (ref_got[i]) if (i < ds_got.size() && ds_got[i] !== ref_got[i]) bad++;
        `CHECK(bad == 0, ("%0d CNN input words differ from the reference", bad))
        $display("[%0t] 9. full capture of frame %0d: 102400 pixels, 12288 CNN words, %0d errors",
                 $time, f, bad);

        // ---- 10. live view ----
        wr(LCD + 32'h08, 32'h0);			// LCD SPI 50 MHz
        wr(LCD + 32'h00, 32'h2);			// out of reset, backlight on
        lcd_w = 320; lcd_h = 320;
        wr(CAM + C_STATUS, 32'h1F_0000);
        wr(CAM + C_LIVE, 32'h1);
        begin
            realtime t0 = $realtime;
            int ok0 = lcd_frames_ok;
            while (lcd_frames_ok < ok0 + 3 && $realtime - t0 < 300_000_000.0)
                repeat (1000) @(posedge clk);
        end
        rd(CAM + C_STATUS, st);
        rd(CAM + C_DROPS, q);
        `CHECK(lcd_frames_ok >= 3 && lcd_frames_bad == 0 && lcd_px_errors == 0,
               ("live view: %0d good frames, %0d bad, %0d pixel errors", lcd_frames_ok, lcd_frames_bad, lcd_px_errors))
        `CHECK(!st[17] && q[15:0] == 0, ("live view overflow: status %h drops %h", st, q))
        `CHECK(lcd_partial == 0, ("%0d partial LCD frames", lcd_partial))
        rd(CAM + C_FRAMES, q);
        `CHECK(q[31:16] >= 3, ("FRAMES lcd count %0d", q[31:16]))
        $display("[%0t] 10. live view: %0d whole frames on the LCD (last %0d), %0d skipped",
                 $time, lcd_frames_ok, lcd_last_f, 0);

        // ---- 11. capture DS + LCD while live: freeze on the classified frame ----
        wr(ESP + 32'h40, 32'h1);
        ds_got.delete();
        wr(CAM + C_STATUS, 32'h1F_0000);
        wr(CAM + C_CAPTURE, 32'h6);			// DS + LCD
        wait_status(ST_CAP_DONE, 200_000, ok);
        `CHECK(ok, ("freeze capture did not finish"))
        rd(CAM + C_LIVE, q);
        `CHECK(q == 0, ("LIVE still on after an LCD capture"))
        rd(CAM + C_STATUS, st);
        `CHECK((st & 32'h0E_0000) == 0, ("freeze capture status %h", st))
        begin
            int n0;
            repeat (60_000) @(posedge clk);		// let the LCD FIFO drain
            n0 = lcd_frames_ok;
            `CHECK(ds_got.size() == 12288, ("freeze: %0d CNN words", ds_got.size()))
            ref_downscale(lcd_last_f);
            bad = 0;
            foreach (ref_got[i]) if (i < ds_got.size() && ds_got[i] !== ref_got[i]) bad++;
            `CHECK(bad == 0, ("freeze: the CNN got a different frame than the LCD (%0d words differ)", bad))
            wait_frames(2);
            `CHECK(lcd_frames_ok == n0 && !lcd_in_frame, ("LCD still updating after the freeze"))
            $display("[%0t] 11. freeze: LCD and CNN both have frame %0d, LCD stopped", $time, lcd_last_f);
        end

        // ---- 12. camera faster than the LCD ----
        cam.HBLANK = 100;				// 60 us lines, LCD needs 109 us
        wait_frames(2);
        begin
            int p0 = lcd_partial, e0 = lcd_px_errors;
            wr(CAM + C_STATUS, 32'h1F_0000);
            wr(CAM + C_LIVE, 32'h1);
            wait_frames(4);
            wr(CAM + C_LIVE, 32'h0);
            repeat (200_000) @(posedge clk);
            rd(CAM + C_STATUS, st);
            rd(CAM + C_DROPS, q);
            `CHECK(st[17] && q[15:0] > 0, ("no LCD overflow reported (status %h drops %h)", st, q))
            `CHECK(lcd_px_errors == e0, ("%0d misplaced pixels after an overflow", lcd_px_errors - e0))
            $display("[%0t] 12. LCD overflow: %0d frames cut, %0d skipped, %0d partial frames seen, no misplaced pixels",
                     $time, q[15:0], q[31:16], lcd_partial - p0);
        end
        cam.HBLANK = 760;

        // ---- 13. CPU LCD writes after live view ----
        begin
            int c0 = lcd_cmds;
            wr(LCD + 32'h10, 32'h2A);			// CASET
            wr(LCD + 32'h14, 32'h00);
            wr(LCD + 32'h14, 32'h00);
            repeat (200) @(posedge clk);
            `CHECK(lcd_cmds == c0 + 1 && lcd_last_cmd == 8'h2A, ("CPU command not seen (%h)", lcd_last_cmd))
        end
        $display("[%0t] 13. CPU LCD access done", $time);

        // ---- 14. hardware JPEG encoder (wb_camera v1.1), read like the CPU ----
        begin
            byte unsigned lq[64] = '{16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55,
                14, 13, 16, 24, 40, 57, 69, 56, 14, 17, 22, 29, 51, 87, 80, 62,
                18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64, 81, 104, 113, 92,
                49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99};
            byte unsigned zz[64] = '{0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
                12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
                35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
                58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};
            logic [31:0] len, lvl;
            logic [7:0]  scan [$];
            int fd, n;
            realtime t0;
            wr(CAM + C_LIVE, 32'h0);
            set_full_frames();
            rd(CAM + 32'h90, q);
            `CHECK(q[31:16] == 16'd1024, ("JPG_LEVEL depth %0d, expected 1024", q[31:16]))
            for (int t = 0; t < 2; t++)
                for (int k = 0; k < 64; k++) begin
                    // quality 50 = the Annex K tables; chroma: 17 18 24 47 / 99
                    int r = zz[k] / 8, c = zz[k] % 8, qv;
                    if (t == 0) qv = lq[zz[k]];
                    else qv = (r < 4 && c < 4) ? ((r + c == 0) ? 17 : (r == 0 && c == 1) || (r == 1 && c == 0) ? 18 :
                              (r == 1 && c == 1) ? 21 : (r == 0 && c == 2) || (r == 2 && c == 0) ? 24 :
                              (r == 1 && c == 2) || (r == 2 && c == 1) ? 26 : (r == 2 && c == 2) ? 56 :
                              (r == 0 && c == 3) || (r == 3 && c == 0) ? 47 : (r == 1 && c == 3) || (r == 3 && c == 1) ? 66 : 99) : 99;
                    wr(CAM + 32'h94, ((t * 64 + k) << 16) | ((65536 + qv / 2) / qv));
                end
            jdump_on = 1;
            wr(CAM + 32'h80, 32'h2);			// ONE
            t0 = $realtime;
            len = 0;
            forever begin
                rd(CAM + 32'h90, lvl);
                if (len == 0) begin
                    rd(CAM + 32'h84, q);
                    if (q[1]) begin rd(CAM + 32'h88, len); rd(CAM + 32'h90, lvl); end
                end
                n = lvl[15:0];
                if (len != 0 && n > (len[23:0] + 3) / 4 - scan.size() / 4) n = (len[23:0] + 3) / 4 - scan.size() / 4;
                for (int i = 0; i < n; i++) begin
                    rd(CAM + 32'h8C, q);
                    for (int b = 0; b < 4; b++) scan.push_back(q[8*b +: 8]);
                end
                if (len != 0 && scan.size() / 4 == (len[23:0] + 3) / 4) break;
                if ($realtime - t0 > 150_000_000.0) break;
            end
            `CHECK(len[31] && !len[30], ("JPG_LEN %h: want VALID, not BAD", len))
            `CHECK(jpix.size() == 320 * 320, ("encoder took %0d pixels", jpix.size()))
            rd(CAM + 32'h84, q);
            `CHECK(q[16] && !q[17] && !q[18] && !q[1], ("JPG_STATUS %h after one frame", q))
            fd = $fopen("jenc_pix.hex", "w");
            foreach (jpix[i]) $fdisplay(fd, "%04h", jpix[i]);
            $fclose(fd);
            fd = $fopen("jenc_scan.hex", "w");
            for (int i = 0; i < len[23:0] && i < scan.size(); i++) $fdisplay(fd, "%02h", scan[i]);
            $fclose(fd);
            $display("[%0t] 14. hardware JPEG: one frame, %0d scan bytes (compared by jpeg_enc_model.py check)",
                     $time, len[23:0]);
        end

        if (errors == 0) $display("*** TEST PASSED ***");
        else             $display("*** TEST FAILED: %0d errors ***", errors);
        $finish;
    end

    // watchdog
    initial begin
        repeat (2400) #1_000_000;			// 2.4 s of simulated time
        $display("*** TEST FAILED: watchdog ***");
        $finish;
    end

endmodule
