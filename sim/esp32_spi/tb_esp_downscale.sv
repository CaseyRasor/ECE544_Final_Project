/**
 * @file	tb_esp_downscale.sv
 * @brief	Self-checking testbench for esp_downscale (320x320 -> 64x64 CNN input)
 *
 * Feeds whole images (RGB565 and RGB888; random, all-white and all-black)
 * one byte every 4 clocks (the module's fastest rate) and compares the 3072
 * output words with a model of the MicroBlaze downscale (downscale_row() /
 * downscale_finish() in sw/apps/test_mbwb_esp_image_freertos.c).  Also checks
 * that a restart mid-image starts clean and that bytes after row 319 are
 * ignored.
 */
`timescale 1ns/1ps
`default_nettype wire

module tb_esp_downscale;

    logic clk = 0, rst = 1;
    always #5 clk = ~clk;

    logic        start = 0, enable = 0, depth24 = 0, valid = 0;
    logic [7:0]  byte_in = 0;
    logic        we, done;
    logic [31:0] word;
    logic [11:0] count;

    esp_downscale dut (
        .i_clk(clk), .i_rst(rst), .i_start(start), .i_enable(enable), .i_depth24(depth24),
        .i_valid(valid), .i_byte(byte_in), .o_we(we), .o_word(word), .o_count(count),
        .o_done(done)
    );

    int errors = 0;
    logic [31:0] got [$];
    always @(posedge clk) if (we) got.push_back(word);

    function automatic void model(input logic [7:0] img [$], input bit d24,
                                  output logic [31:0] words [$]);
        int bpp = d24 ? 3 : 2;
        logic [7:0] outb [$];
        words.delete();
        for (int by = 0; by < 64; by++)
            for (int bx = 0; bx < 64; bx++) begin
                int sum [3] = '{0, 0, 0};
                for (int yy = 0; yy < 5; yy++)
                    for (int xx = 0; xx < 5; xx++) begin
                        int o = ((by * 5 + yy) * 320 + bx * 5 + xx) * bpp;
                        if (d24) begin
                            sum[0] += img[o]; sum[1] += img[o + 1]; sum[2] += img[o + 2];
                        end
                        else begin
                            logic [15:0] px = {img[o], img[o + 1]};
                            logic [4:0] r5 = px[15:11], b5 = px[4:0];
                            logic [5:0] g6 = px[10:5];
                            sum[0] += {r5, r5[4:2]}; sum[1] += {g6, g6[5:4]}; sum[2] += {b5, b5[4:2]};
                        end
                    end
                for (int c = 0; c < 3; c++) outb.push_back(8'((sum[c] + 12) / 25));
            end
        for (int i = 0; i < outb.size(); i += 4)
            words.push_back({outb[i + 3], outb[i + 2], outb[i + 1], outb[i]});
    endfunction

    task automatic restart(input bit d24);
        @(posedge clk);
        depth24 <= d24; enable <= 1; start <= 1;
        @(posedge clk);
        start <= 0;
        got.delete();
    endtask

    task automatic feed(input logic [7:0] img [$]);
        foreach (img[i]) begin
            @(posedge clk); valid <= 1; byte_in <= img[i];
            @(posedge clk); valid <= 0;
            repeat (2) @(posedge clk);
        end
        repeat (20) @(posedge clk);
    endtask

    task automatic run(input string name, input bit d24, input logic [7:0] img [$]);
        logic [31:0] exp_w [$];
        int bad = 0;
        restart(d24);
        feed(img);
        model(img, d24, exp_w);
        if (got.size() != 3072 || count != 12'd3072) begin
            $error("%s: %0d words (count %0d), expected 3072", name, got.size(), count); errors++;
        end
        if (!done) begin $error("%s: done not set", name); errors++; end
        for (int i = 0; i < 3072 && i < got.size(); i++)
            if (got[i] !== exp_w[i]) begin
                if (bad < 5) $error("%s: word %0d = %h, expected %h", name, i, got[i], exp_w[i]);
                bad++;
            end
        errors += bad;
        $display("[%0t] %s: %0d words, %0d mismatches", $time, name, got.size(), bad);
    endtask

    logic [7:0] img [$];

    initial begin
        repeat (5) @(posedge clk);
        rst = 0;

        // restart mid-image: the partial sums must not leak into the next image
        img.delete();
        repeat (320 * 2 * 7 + 3) img.push_back(8'($urandom));
        restart(0);
        feed(img);

        img.delete(); repeat (320 * 320 * 2) img.push_back(8'($urandom));
        run("RGB565 random", 0, img);
        img.delete(); repeat (320 * 320 * 3) img.push_back(8'($urandom));
        run("RGB888 random", 1, img);
        img.delete(); repeat (320 * 320 * 2) img.push_back(8'hFF);
        run("RGB565 white", 0, img);
        img.delete(); repeat (320 * 320 * 3) img.push_back(8'hFF);
        run("RGB888 white", 1, img);
        img.delete(); repeat (320 * 320 * 3) img.push_back(8'h00);
        run("RGB888 black", 1, img);

        // bytes after the last row are ignored
        repeat (100) begin
            @(posedge clk); valid <= 1; byte_in <= 8'h55;
            @(posedge clk); valid <= 0;
            repeat (2) @(posedge clk);
        end
        repeat (20) @(posedge clk);
        if (got.size() != 3072) begin $error("bytes after the image produced output"); errors++; end

        if (errors == 0) $display("*** TEST PASSED ***");
        else             $display("*** TEST FAILED: %0d errors ***", errors);
        $finish;
    end

endmodule
