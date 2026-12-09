/**
 * tb_jpeg_enc.sv - testbench for hdl/camera/jpeg_enc.sv
 *
 * Streams enc_pixels.hex (320x320 RGB565, from jpeg_enc_model.py vectors) into
 * the encoder with camera-like timing, FRAMES times back to back, reads the
 * output FIFO like the CPU (with random pauses) and compares every frame's
 * scan with enc_expected.hex (the bit-exact model).  Also writes the first
 * frame's scan as out_scan.hex (jpeg_enc_model.py decode makes the JPEG).
 *
 * Plusargs: +line_clks=N  clocks per camera line (default 11600 = 116 us)
 *           +pix_clks=N   clocks per pixel (default 8, ~12.8 MHz)
 */
`timescale 1ns/1ps
`default_nettype wire

module tb_jpeg_enc;
    localparam int W = 320, H = 320, FRAMES = 2;

    logic clk = 0, rst = 1;
    always #5 clk = ~clk;

    logic        en = 0, fs = 0, pv = 0;
    logic [15:0] pix = 0;
    logic [11:0] x = 0, y = 0;
    logic        q_we = 0;
    logic [6:0]  q_addr = 0;
    logic [15:0] q_data = 0;
    logic        rd = 0;
    logic [31:0] rd_data;
    logic        rd_valid;
    logic [10:0] level;
    logic        busy, done, bad;
    logic [23:0] len;

    jpeg_enc #(.W(W), .H(H)) dut (
        .i_clk(clk), .i_rst(rst), .i_enable(en),
        .i_frame_start(fs), .i_pix_valid(pv), .i_pix(pix), .i_x(x), .i_y(y),
        .i_q_we(q_we), .i_q_addr(q_addr), .i_q_data(q_data),
        .i_rd(rd), .o_rd_data(rd_data), .o_rd_valid(rd_valid), .o_level(level),
        .o_busy(busy), .o_done(done), .o_bad(bad), .o_len(len)
    );

    logic [15:0] img [0:W*H-1];
    logic [15:0] qt [0:127];
    logic [7:0]  exp_b [$];
    int          line_clks = 11600, pix_clks = 8;
    int          stall_clks = 0;	// +stall_clks=N: no reads for the first N clocks (output FIFO overflows)
    int          clk_n = 0;
    int          errors = 0;

    // CPU side: pop words whenever valid, with random pauses
    logic [7:0] got [$];
    int         lens [$];
    int         bads = 0;
    bit         bad_of [$];
    always @(posedge clk) begin
        rd <= 1'b0;
        clk_n++;
        if (rd_valid && !rd && clk_n > stall_clks && ($urandom % 4 != 0)) begin
            rd <= 1'b1;
            for (int i = 0; i < 4; i++) got.push_back(rd_data[8*i +: 8]);
        end
        if (done) begin
            lens.push_back(len);
            bad_of.push_back(bad);
            if (bad) bads++;
            $display("[%0t] frame done: %0d bytes%s", $time, len, bad ? " BAD" : "");
        end
    end

    // per-pixel valid strobes like cam_dvp_rx: one clock each
    task automatic send_frame();
        @(posedge clk); fs <= 1; @(posedge clk); fs <= 0;
        repeat (200) @(posedge clk);
        for (int yy = 0; yy < H; yy++) begin
            int t0 = 0;
            for (int xx = 0; xx < W; xx++) begin
                @(posedge clk);
                pv <= 1; pix <= img[yy * W + xx]; x <= 12'(xx); y <= 12'(yy);
                @(posedge clk);
                pv <= 0;
                repeat (pix_clks - 2) @(posedge clk);
                t0 += pix_clks;
            end
            repeat (line_clks - t0) @(posedge clk);
        end
        repeat (500) @(posedge clk);		// vertical blanking
    endtask

    initial begin
        int fd;
        $readmemh("enc_pixels.hex", img);
        $readmemh("enc_qtab.hex", qt);
        fd = $fopen("enc_expected.hex", "r");
        while (!$feof(fd)) begin
            int v;
            if ($fscanf(fd, "%h\n", v) == 1) exp_b.push_back(8'(v));
        end
        $fclose(fd);
        void'($value$plusargs("line_clks=%d", line_clks));
        void'($value$plusargs("pix_clks=%d", pix_clks));
        void'($value$plusargs("stall_clks=%d", stall_clks));
        $display("expected scan: %0d bytes; line %0d clocks, pixel %0d clocks", exp_b.size(), line_clks, pix_clks);

        repeat (10) @(posedge clk);
        rst <= 0;
        for (int i = 0; i < 128; i++) begin
            @(posedge clk); q_we <= 1; q_addr <= 7'(i); q_data <= qt[i];
        end
        @(posedge clk); q_we <= 0;
        en <= 1;

        for (int f = 0; f < FRAMES; f++) send_frame();
        // the last strip is still being encoded
        fork
            begin wait (lens.size() == FRAMES); end
            begin repeat (2_000_000) @(posedge clk); $error("timeout waiting for frame done"); errors++; end
        join_any
        disable fork;
        repeat (2000) @(posedge clk);

        // split the words into frames and compare
        begin
            int pos = 0;
            for (int f = 0; f < lens.size(); f++) begin
                int n = lens[f], bad_bytes = 0;
                if (n % 4 != 0 && n != exp_b.size()) begin
                    $error("frame %0d: length %0d is not whole words", f, n); errors++;
                end
                if (bad_of[f]) begin
                    // dropped by software: only its word count must match the FIFO
                    $display("frame %0d: BAD, %0d words", f, n / 4);
                    pos += (n + 3) / 4 * 4;
                    continue;
                end
                if (n != exp_b.size()) begin
                    $error("frame %0d: %0d bytes, expected %0d", f, n, exp_b.size());
                    errors++;
                end
                for (int i = 0; i < n && i < exp_b.size(); i++) begin
                    if (pos + i >= got.size() || got[pos + i] !== exp_b[i]) begin
                        if (bad_bytes < 8)
                            $error("frame %0d byte %0d = %02h, expected %02h", f, i,
                                   (pos + i < got.size()) ? got[pos + i] : 8'hxx, exp_b[i]);
                        bad_bytes++;
                    end
                end
                errors += bad_bytes;
                if (f == 0) begin
                    // the first frame's scan, for jpeg_enc_model.py decode (adds the header)
                    int of;
                    of = $fopen("out_scan.hex", "w");
                    for (int i = 0; i < n; i++) $fdisplay(of, "%02h", got[pos + i]);
                    $fclose(of);
                end
                pos += (n + 3) / 4 * 4;
            end
            if (stall_clks == 0 && bads) begin $error("%0d frames flagged bad", bads); errors += bads; end
            if (stall_clks != 0 && (bads == 0 || bads == lens.size())) begin
                $error("stall test: %0d of %0d frames bad (want some, not all)", bads, lens.size()); errors++;
            end
            if (got.size() != pos) begin
                $error("%0d words read, frames account for %0d bytes", got.size() / 4, pos); errors++;
            end
        end
        if (errors == 0) $display("*** TEST PASSED ***");
        else             $display("*** TEST FAILED: %0d errors ***", errors);
        $finish;
    end
endmodule
