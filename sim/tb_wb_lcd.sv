/**
 * @file	tb_wb_lcd.sv
 * @brief	Self-checking testbench for wb_lcd through wb_subsystem
 *
 * Drives the Wishbone bus the way axilite2wbsp does (one-cycle STB, CYC held
 * until ACK) and decodes the SPI stream (mode 0) with a simple monitor.
 */
`timescale 1ns/1ps
`default_nettype wire

module tb_wb_lcd;

    localparam logic [31:0] LCD_BASE = 32'h0003_0000;	// wb_mux region 2'b11
    localparam logic [7:0] R_CTRL=8'h00, R_STATUS=8'h04, R_CLKDIV=8'h08, R_FILLCNT=8'h0C,
                           R_CMD=8'h10, R_DATA8=8'h14, R_DATA16=8'h18, R_FILL=8'h1C,
                           R_ID=8'h20, R_FIFOSZ=8'h24;

    logic clk = 0, rst = 1;
    always #5 clk = ~clk;		// 100 MHz
    logic cnn_clk = 0;
    always #3.334 cnn_clk = ~cnn_clk;	// ~150 MHz CNN clock (wb_cnn_cdc)

    logic cyc=0, stb=0, we=0;
    logic [31:0] addr=0, wdata=0, rdata;
    logic ack, stall;
    logic [3:0] sel = 4'hF;

    logic sclk, mosi, cs_n, dc, rst_n, bl;
    logic irq0, irq1, irq2, irq3;
    logic esp_miso, esp_attn;
    logic cam_xclk, cam_pwdn, cam_rst_low, cam_sioc_low, cam_siod_low;

    wb_subsystem dut (
        .i_clk(clk), .i_reset(rst), .i_cnn_clk(cnn_clk),
        .i_wb_cyc(cyc), .i_wb_stb(stb), .i_wb_we(we), .i_wb_addr(addr),
        .i_wb_data(wdata), .i_wb_sel(sel), .o_wb_ack(ack), .o_wb_data(rdata),
        .o_wb_stall(stall),
        .o_irq0(irq0), .o_irq1(irq1), .o_irq2(irq2), .o_irq3(irq3),
        .btns('0), .sw('0), .leds(), .rgb1RGB(), .rgb2RGB(),
        .AN(), .DP(), .Digits_Bits(),
        .LCD_SCLK(sclk), .LCD_MOSI(mosi), .LCD_CS_N(cs_n), .LCD_DC(dc),
        .LCD_RST_N(rst_n), .LCD_BL(bl),
        .ESP_SCLK(1'b0), .ESP_CS_N(1'b1), .ESP_MOSI(1'b0), .ESP_MISO(esp_miso), .ESP_ATTN(esp_attn),
        // camera pins idle: the tests below use the camera's built-in test pattern
        .CAM_PCLK(1'b0), .CAM_VSYNC(1'b0), .CAM_HREF(1'b0), .CAM_D(8'h00),
        .CAM_XCLK(cam_xclk), .CAM_PWDN(cam_pwdn), .CAM_RESET_LOW(cam_rst_low),
        .CAM_SIOC_LOW(cam_sioc_low), .CAM_SIOD_LOW(cam_siod_low), .CAM_SIOD(!cam_siod_low),
        .wb_debug()
    );

    // ---------------- Wishbone master tasks ----------------
    int max_ack_wait = 0;
    int errors = 0;
    task automatic wb_xfer(input logic w, input logic [7:0] off, input logic [31:0] d,
                           output logic [31:0] q);
        wb_xfer_abs(w, LCD_BASE + off, d, q);
    endtask
    task automatic wb_xfer_abs(input logic w, input logic [31:0] a, input logic [31:0] d,
                               output logic [31:0] q);
        int n = 0;
        @(posedge clk);
        cyc <= 1; stb <= 1; we <= w; addr <= a; wdata <= d;
        @(posedge clk);
        stb <= 0;
        while (!ack) begin @(posedge clk); n++; end
        q = rdata;
        cyc <= 0; we <= 0;
        if (n > max_ack_wait) max_ack_wait = n;
    endtask
    task automatic wr(input logic [7:0] off, input logic [31:0] d);
        logic [31:0] q; wb_xfer(1, off, d, q);
    endtask
    task automatic rd(input logic [7:0] off, output logic [31:0] q);
        wb_xfer(0, off, 0, q);
    endtask

    // The real axlite2wbsp bridge can move its address on to the next request
    // before the slave ACKs.  The mux must keep routing the first request (LCD
    // ID read, region 3) to completion, hold STALL meanwhile, and accept the
    // queued request (free region 7 -> wb_err) only after STALL falls.
    task automatic check_delayed_route();
        int timeout;
        @(negedge clk); cyc = 1; stb = 1; we = 0; addr = LCD_BASE + R_ID;
        @(negedge clk); addr = 32'h0007_0000;		// master advances early
        if (!stall) begin $error("no STALL while the LCD read is pending"); errors++; end
        timeout = 0;
        while (!ack && timeout < 16) begin @(negedge clk); timeout++; end
        if (!ack || rdata !== 32'h37373936) begin
            $error("pending LCD read lost when the address advanced: ack=%b %h", ack, rdata); errors++;
        end
        @(negedge clk);					// first request retires
        if (stall) begin $error("STALL did not clear after ACK"); errors++; end
        @(negedge clk); stb = 0;			// queued request accepted
        timeout = 0;
        while (!ack && timeout < 16) begin @(negedge clk); timeout++; end
        if (!ack || rdata !== 32'hDEAD_BEEF) begin
            $error("queued free-region request lost: ack=%b %h", ack, rdata); errors++;
        end
        @(negedge clk); cyc = 0;
        @(negedge clk);
        if (stall) begin $error("STALL high with the bus idle"); errors++; end
        $display("[%0t] delayed-ACK / STALL routing test done", $time);
    endtask

    // ---------------- SPI monitor ----------------
    // captured bytes: {dc, byte}
    logic [8:0] got [$];
    logic [7:0] sh; int nb = 0;
    always @(posedge sclk) begin
        if (cs_n) $error("SCLK rising edge with CS# high");
        sh = {sh[6:0], mosi};
        nb++;
        if (nb == 8) begin
            got.push_back({dc, sh});
            nb = 0;
        end
    end
    // DC must not change while SCLK is high
    always @(dc) if (sclk && !cs_n) $error("DC changed while SCLK high");

    // Pin timing (all modes; at 100 MHz the margins are half a clock):
    //   MOSI setup and hold around each rising SCLK >= 4 ns,
    //   DC and CS# set up >= 10 ns before a rising SCLK (25 ns at 100 MHz),
    //   CS# rises >= 10 ns after the last falling SCLK.
    realtime t_mosi = 0, t_dc = 0, t_cs_fall = 0, t_rise = -1000, t_fall = 0;
    realtime t_first_rise = 0, t_last_rise = 0;
    int      n_rise = 0;
    bit      chk = 0;			// timing checks on (off in reset and around a flush)
    always @(mosi) begin
        if (chk && !cs_n && ($realtime - t_rise) < 4.0) begin
            $error("MOSI hold %0.1f ns after SCLK rose", $realtime - t_rise); errors++;
        end
        t_mosi = $realtime;
    end
    always @(dc) t_dc = $realtime;
    always @(negedge cs_n) t_cs_fall = $realtime;
    always @(posedge cs_n) if (chk && ($realtime - t_fall) < 10.0) begin
        $error("CS# rose %0.1f ns after the last SCLK fall", $realtime - t_fall); errors++;
    end
    always @(negedge sclk) t_fall = $realtime;
    always @(posedge sclk) begin
        if (chk && !cs_n) begin
            if (($realtime - t_mosi) < 4.0) begin
                $error("MOSI setup %0.1f ns", $realtime - t_mosi); errors++; end
            if (($realtime - t_dc) < 9.9) begin
                $error("DC setup %0.1f ns", $realtime - t_dc); errors++; end
            if (($realtime - t_cs_fall) < 9.9) begin
                $error("CS# setup %0.1f ns", $realtime - t_cs_fall); errors++; end
        end
        if (n_rise == 0) t_first_rise = $realtime;
        t_last_rise = $realtime;
        n_rise++;
        t_rise = $realtime;
    end

    // n words of `bits` bits went out with no gap: first to last rising edge
    task automatic expect_gapless(input string what, input int bits, input real period_ns);
        real span = t_last_rise - t_first_rise;
        real ideal = (bits - 1) * period_ns;
        if (n_rise != bits) begin
            $error("%s: %0d SCLK edges, expected %0d", what, n_rise, bits); errors++;
        end
        else if (span > ideal + 0.01) begin
            $error("%s: %0.1f ns from first to last SCLK, gapless would be %0.1f ns", what, span, ideal);
            errors++;
        end
        $display("[%0t] %s: %0d bits in %0.3f us (gapless %0.3f us)", $time, what, n_rise,
                 span / 1000.0, ideal / 1000.0);
    endtask

    task automatic expect_bytes(input logic [8:0] exp [$]);
        if (got.size() != exp.size()) begin
            $error("byte count: got %0d expected %0d", got.size(), exp.size()); errors++;
        end
        for (int i = 0; i < exp.size() && i < got.size(); i++)
            if (got[i] !== exp[i]) begin
                $error("byte %0d: got dc=%b %02h expected dc=%b %02h",
                       i, got[i][8], got[i][7:0], exp[i][8], exp[i][7:0]); errors++;
            end
        got.delete();
    endtask

    task automatic wait_idle();
        logic [31:0] st;
        do rd(R_STATUS, st); while (st[0]);
    endtask

    logic [31:0] q;
    logic [8:0] exp [$];
    time t0;

    // one SCLK rate: period, a mixed stream with DC changes, gapless CPU
    // pixels (odd count) and a gapless 20-line hardware fill
    task automatic speed_test(input logic [8:0] dv, input real per, input string nm);
        realtime tr;
        int m = dv[0];
        wr(R_CLKDIV, dv);
        wr(R_DATA8, 8'hA5);
        @(posedge sclk); tr = $realtime; @(posedge sclk);
        if (($realtime - tr) < per - 0.01 || ($realtime - tr) > per + 0.01) begin
            $error("%s SCLK period %0.3f ns", nm, $realtime - tr); errors++; end
        wait_idle();
        exp = '{9'h1A5};
        expect_bytes(exp);

        wr(R_CMD,    32'h2C);
        wr(R_DATA8,  32'h11);
        wr(R_DATA16, 32'hABCD);
        wr(R_FILLCNT, 3);
        wr(R_FILL,   32'h1234);
        wr(R_FILLCNT, 0);
        wr(R_FILL,   32'h5555);
        wr(R_CMD,    32'h29);
        wr(R_DATA8,  32'hC3);			// DC change after an odd number of bits
        wait_idle();
        exp = '{9'h02C, 9'h111, 9'h1AB, 9'h1CD,
                9'h112, 9'h134, 9'h112, 9'h134, 9'h112, 9'h134, 9'h029, 9'h1C3};
        expect_bytes(exp);

        exp.delete();
        n_rise = 0;
        for (int i = 0; i < 101; i++) begin		// odd count: ends mid-cycle
            wr(R_DATA16, 32'(16'h2468 * i + m));
            exp.push_back({1'b1, 8'((16'h2468 * i + m) >> 8)});
            exp.push_back({1'b1, 8'(16'h2468 * i + m)});
        end
        wait_idle();
        expect_bytes(exp);
        expect_gapless({nm, " CPU pixels"}, 101*16, per);

        wr(R_FILLCNT, 320*20);			// 20 lines as one hardware fill
        n_rise = 0;
        wr(R_FILL, 16'hF81F);
        wait_idle();
        if (got.size() != 2*320*20) begin $error("%s fill bytes %0d", nm, got.size()); errors++; end
        foreach (got[i]) if (got[i] !== ((i%2) ? 9'h11F : 9'h1F8)) begin
            $error("%s fill byte %0d = %h", nm, i, got[i]); errors++; break; end
        got.delete();
        expect_gapless({nm, " 20-line fill"}, 320*20*16, per);
        wr(R_FILLCNT, 1);
        $display("[%0t] %s tests done", $time, nm);
    endtask


    initial begin
        repeat (10) @(posedge clk);
        rst = 0;
        chk = 1;
        repeat (10) @(posedge clk);

        check_delayed_route();

        // ---- ID / reset values ----
        rd(R_ID, q);      if (q !== 32'h37373936) begin $error("ID %h", q); errors++; end
        rd(R_FIFOSZ, q);  if (q !== 512) begin $error("FIFOSZ %0d", q); errors++; end
        rd(R_CTRL, q);    if (q !== 32'h1) begin $error("CTRL reset %h", q); errors++; end
        if (rst_n !== 0 || bl !== 0) begin $error("panel reset/BL reset state"); errors++; end
        rd(R_CLKDIV, q);  if (q !== 3) begin $error("CLKDIV reset %0d", q); errors++; end
        rd(R_STATUS, q);  if (q[2:0] !== 3'b100) begin $error("STATUS reset %h", q); errors++; end

        wr(R_CTRL, 32'b0110);			// release reset, BL on, IRQ en
        rd(R_CTRL, q);
        if (rst_n !== 1 || bl !== 1 || q !== 32'b0110) begin $error("CTRL write"); errors++; end
        if (irq1 !== 1) begin $error("idle IRQ not asserted"); errors++; end

        // ---- basic command/data/pixel/fill stream @ 25 MHz ----
        wr(R_CLKDIV, 1);
        wr(R_CMD,    32'hFFFF_FF2C);
        wr(R_DATA8,  32'h0000_0111);
        wr(R_DATA16, 32'h0000_ABCD);
        wr(R_FILLCNT, 3);
        wr(R_FILL,   32'h0000_1234);
        wr(R_FILLCNT, 0);
        wr(R_FILL,   32'h0000_5555);		// zero count -> nothing sent
        wr(R_CMD,    32'h29);
        @(posedge clk); #1;
        if (irq1 !== 0) begin $error("IRQ asserted while busy"); errors++; end
        wait_idle();
        exp = '{9'h02C, 9'h111, 9'h1AB, 9'h1CD,
                9'h112, 9'h134, 9'h112, 9'h134, 9'h112, 9'h134, 9'h029};
        expect_bytes(exp);
        if (cs_n !== 1) begin $error("CS# not released when idle"); errors++; end
        $display("[%0t] basic stream test done", $time);

        // ---- SCLK frequency check: clkdiv=1 -> 40 ns period ----
        wr(R_FILLCNT, 1);
        wr(R_DATA8, 8'hA5);
        @(posedge sclk); t0 = $time; @(posedge sclk);
        if ($time - t0 != 40) begin $error("SCLK period %0t", $time - t0); errors++; end
        wait_idle(); got.delete();

        // ---- FIFO overflow: ACK must be held, nothing lost ----
        wr(R_CLKDIV, 20);
        exp.delete();
        max_ack_wait = 0;
        for (int i = 0; i < 700; i++) begin
            wr(R_DATA8, i[7:0]);
            exp.push_back({1'b1, 8'(i)});
        end
        if (max_ack_wait < 10) begin $error("ACK never stalled on full FIFO"); errors++; end
        wait_idle();
        expect_bytes(exp);
        $display("[%0t] overflow test done (max ack wait %0d cycles)", $time, max_ack_wait);

        // ---- large hardware fill (full screen 320x480) at 50 MHz ----
        wr(R_CLKDIV, 0);
        wr(R_FILLCNT, 320*480);
        n_rise = 0;
        wr(R_FILL, 16'hF800);
        wait_idle();
        if (got.size() != 2*320*480) begin $error("fill bytes %0d", got.size()); errors++; end
        foreach (got[i]) if (got[i] !== ((i%2) ? 9'h100 : 9'h1F8)) begin
            $error("fill byte %0d = %h", i, got[i]); errors++; break; end
        got.delete();
        expect_gapless("50 MHz full-screen fill", 320*480*16, 20.0);

        // ---- the divided rates (v2.2: 50 MHz is the fastest) ----
        speed_test(9'h000, 20.0, "50 MHz");
        speed_test(9'h001, 40.0, "25 MHz");
        speed_test(9'h003, 80.0, "12.5 MHz");

        // 0xFF is an ordinary divider now (v2.1: 100 MHz): 100 MHz / 512
        wr(R_CLKDIV, 8'hFF);
        rd(R_CLKDIV, q);  if (q !== 32'hFF) begin $error("CLKDIV readback %h", q); errors++; end
        wr(R_DATA8, 8'hA5);
        @(posedge sclk); t0 = $time; @(posedge sclk);
        if ($time - t0 != 5120) begin $error("CLKDIV 0xFF SCLK period %0t", $time - t0); errors++; end
        wait_idle();
        exp = '{9'h1A5};
        expect_bytes(exp);
        $display("[%0t] speed tests done", $time);

        // ---- flush aborts a transfer ----
        wr(R_CLKDIV, 3);
        wr(R_FILLCNT, 1000);
        wr(R_FILL, 16'h07E0);
        for (int i = 0; i < 20; i++) wr(R_CMD, 8'h00);
        repeat (300) @(posedge clk);
        chk = 0;				// an abort may cut a bit short
        wr(R_CTRL, 32'b1110);			// flush (keep BL/IRQ_EN)
        repeat (4) @(posedge clk);
        chk = 1;
        rd(R_STATUS, q);
        if (q[0] !== 0 || q[2] !== 1 || q[25:16] !== 0) begin $error("STATUS after flush %h", q); errors++; end
        if (cs_n !== 1) begin $error("CS# low after flush"); errors++; end
        nb = 0; got.delete();
        // engine still works afterwards
        wr(R_CMD, 8'h11);
        wait_idle();
        exp = '{9'h011};
        expect_bytes(exp);
        $display("[%0t] flush test done", $time);

        // ---- ESP32 SPI link in region 4, CNN in region 5, unused region 7 ----
        wb_xfer_abs(0, 32'h0004_0030, 0, q);		// ESP_ID
        if (q !== 32'h4553_5049) begin $error("ESP ID %h", q); errors++; end
        if (irq2 !== 0) begin $error("ESP IRQ before enable"); errors++; end
        wb_xfer_abs(1, 32'h0004_0000, 32'h42, q);	// TX_IRQ_EN | ATTN (TX empty -> TX IRQ)
        if (irq2 !== 1) begin $error("ESP IRQ not on o_irq2"); errors++; end
        @(posedge clk);
        if (esp_attn !== 1) begin $error("ESP_ATTN not driven"); errors++; end
        if (esp_miso !== 1) begin $error("ESP_MISO idle should be 1 (0xA5 sync)"); errors++; end
        wb_xfer_abs(1, 32'h0004_0000, 32'h0, q);
        if (irq2 !== 0) begin $error("ESP IRQ after disable"); errors++; end
        wb_xfer_abs(0, 32'h0005_0000, 0, q);		// CNN ID
        if (q !== 32'h434E_4E34) begin $error("CNN ID %h", q); errors++; end
        if (irq3 !== 0) begin $error("CNN IRQ asserted at idle"); errors++; end
        for (int r = 7; r < 8; r++) begin			// the free region must still ACK
            wb_xfer_abs(0, 32'(r) << 16, 0, q);
            if (q !== 32'hDEAD_BEEF) begin $error("region %0d read %h", r, q); errors++; end
            wb_xfer_abs(1, 32'(r) << 16, 32'hDEAD_BEEF, q);
        end
        wb_xfer_abs(0, LCD_BASE + R_ID, 0, q);		// LCD still decodes in region 3
        if (q !== 32'h37373936) begin $error("LCD ID after region test %h", q); errors++; end
        $display("[%0t] ESP region 4 / CNN region 5 / free region test done", $time);

        // ---- camera in region 6: wiring to the LCD FIFO and the ESP downscaler ----
        wb_xfer_abs(0, 32'h0006_0044, 0, q);		// CAM_ID
        if (q !== 32'h4341_4D35) begin $error("camera ID %h", q); errors++; end
        if (cam_rst_low !== 1 || cam_pwdn !== 0 || cam_xclk !== 0 || cam_sioc_low || cam_siod_low) begin
            $error("camera pins after reset"); errors++;
        end
        // live view of 8x2 test-pattern frames: RAMWR + 16 pixels per frame on the LCD
        wait_idle();
        got.delete();
        wr(R_CLKDIV, 0);					// 50 MHz
        wb_xfer_abs(1, 32'h0006_000C, {4'h0, 12'd2, 4'h0, 12'd8}, q);	// SIZE 8x2
        wb_xfer_abs(1, 32'h0006_0040, {8'd2, 4'h0, 12'd40, 8'd1}, q);	// TPCFG
        wb_xfer_abs(1, 32'h0006_0000, 32'h800, q);	// CTRL: TEST
        wb_xfer_abs(1, 32'h0006_004C, 32'h1, q);	// LIVE
        repeat (6000) @(posedge clk);
        wb_xfer_abs(1, 32'h0006_004C, 32'h0, q);
        repeat (200) @(posedge clk);
        wait_idle();
        wb_xfer_abs(0, 32'h0006_0014, 0, q);		// FRAMES
        begin
            int first = -1, frames = 0;
            for (int i = 0; i < got.size(); i++)
                if (got[i] === {1'b0, 8'h2C}) begin
                    if (first < 0) first = i;
                    frames++;
                end
            if (first < 0 || got.size() < first + 33) begin
                $error("camera live view: %0d LCD bytes, RAMWR at %0d", got.size(), first); errors++;
            end
            else begin
                for (int i = first + 1; i <= first + 32; i++)
                    if (got[i][8] !== 1'b1) begin $error("camera pixel byte %0d sent as a command", i); errors++; break; end
            end
            if (q[31:16] < 2 || frames < 2) begin
                $error("camera live view: %0d LCD frames counted, %0d RAMWR seen", q[31:16], frames); errors++;
            end
            $display("[%0t] camera live view: %0d frames to the LCD (%0d LCD bytes)", $time, q[31:16], got.size());
        end
        // capture a 320x5 test-pattern frame into the ESP link's downscaler: 2 CNN rows
        wb_xfer_abs(1, 32'h0006_000C, {4'h0, 12'd5, 4'h0, 12'd320}, q);	// SIZE 320x5
        wb_xfer_abs(1, 32'h0006_0000, 32'h810, q);	// CTRL: TEST + DS_OWN
        wb_xfer_abs(1, 32'h0004_0040, 32'h1, q);	// ESP DSCTRL: EN (restart)
        wb_xfer_abs(1, 32'h0006_0004, 32'h1F_0000, q);	// clear sticky status
        wb_xfer_abs(1, 32'h0006_0008, 32'h2, q);	// CAPTURE: DS
        begin
            int t = 0;
            do begin wb_xfer_abs(0, 32'h0006_0004, 0, q); t++; end while (!q[16] && t < 20000);
            if (!q[16] || (q & 32'h000E_0000)) begin $error("camera capture status %h", q); errors++; end
        end
        // the downscaler's pipeline ends a few clocks after the last camera pixel
        for (int i = 0; i < 20; i++) begin
            wb_xfer_abs(0, 32'h0004_0044, 0, q);	// ESP DSCOUNT
            if (q >= 192) break;
        end
        if (q !== 32'd192) begin $error("downscaler got %0d words from the camera, expected 192", q); errors++; end
        $display("[%0t] camera capture to the downscaler: %0d CNN words", $time, q);
        wb_xfer_abs(1, 32'h0004_0040, 32'h0, q);
        wb_xfer_abs(1, 32'h0006_0000, 32'h4, q);	// CTRL back to its reset value

        if (errors == 0) $display("*** TEST PASSED ***");
        else             $display("*** TEST FAILED: %0d errors ***", errors);
        $finish;
    end

    initial begin
        #200ms; $fatal(1, "timeout");
    end

endmodule
