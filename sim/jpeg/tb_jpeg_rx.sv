// Testbench: jpeg_rx (byte in, raster RGB565 bytes out), several JPEGs back
// to back, each started with i_start as the FPGA does.
// Input file as tb_jpeg_core (+in=, default jpeg_in.txt): words are split
// back into the JPEG's bytes.  Bytes are offered no faster than one per
// +inrate clocks (default 10: 10 MB/s, the 20 MHz quad SPI link, at 100 MHz),
// with i_last on the final byte.  Output bytes are taken with random stalls
// (+stall=<percent>, default 25).
// Output (+out=, default raster_out.txt), per image:
//   "image <k> <bytes> <cycles to last byte> <decoder stall cycles>"
//   then the RGB565 bytes, 32 per line, in hex.
`timescale 1ns/1ps
module tb_jpeg_rx;
    parameter int SUPPORT_WRITABLE_DHT = 1;
    parameter int NSTRIPS = 2;

    logic clk = 0, rst = 1, start = 0;
    always #5 clk = ~clk;

    logic       in_valid, in_ready, in_last;
    logic [7:0] in_byte;
    logic       o_valid, o_ready, done, error;
    logic [7:0] o_byte;
    logic [15:0] width, height;

    jpeg_rx #(.NSTRIPS(NSTRIPS), .SUPPORT_WRITABLE_DHT(SUPPORT_WRITABLE_DHT)) dut (
        .i_clk(clk), .i_rst(rst), .i_start(start),
        .i_valid(in_valid), .o_ready(in_ready), .i_byte(in_byte), .i_last(in_last),
        .o_valid(o_valid), .i_ready(o_ready), .o_byte(o_byte),
        .o_done(done), .o_error(error), .o_width(width), .o_height(height));

    int stall, inrate, dec_stalls;
    logic [7:0] bytes [$];

    always @(posedge clk) begin
        o_ready <= ($urandom_range(99) >= stall);
        if (!rst && o_valid && o_ready) bytes.push_back(o_byte);
        if (!rst && dut.px_valid && !dut.px_accept) dec_stalls++;
    end

    initial begin
        string inf, outf;
        int fi, fo, nimg, nbytes, nwords, cycles, errors;
        logic [7:0] jpeg [$];
        logic [31:0] w;

        if (!$value$plusargs("in=%s", inf)) inf = "jpeg_in.txt";
        if (!$value$plusargs("out=%s", outf)) outf = "raster_out.txt";
        if (!$value$plusargs("stall=%d", stall)) stall = 25;
        if (!$value$plusargs("inrate=%d", inrate)) inrate = 10;
        fi = $fopen(inf, "r");
        fo = $fopen(outf, "w");
        if (fi == 0 || fo == 0) $fatal(1, "cannot open %s or %s", inf, outf);
        void'($fscanf(fi, "%d", nimg));
        errors = 0;

        in_valid = 0; in_last = 0; in_byte = 0;
        repeat (10) @(posedge clk);
        rst <= 0;
        repeat (5) @(posedge clk);

        for (int k = 0; k < nimg; k++) begin
            void'($fscanf(fi, "%d %d", nbytes, nwords));
            jpeg.delete();
            for (int i = 0; i < nwords; i++) begin
                void'($fscanf(fi, "%h", w));
                for (int j = 0; j < 4; j++)
                    if (jpeg.size() < nbytes) jpeg.push_back(w[8*j +: 8]);
            end
            bytes.delete();
            dec_stalls = 0;
            cycles = 0;
            start <= 1;
            @(posedge clk);
            start <= 0;

            fork
                begin : feed
                    int next;
                    next = 0;
                    for (int i = 0; i < nbytes; i++) begin
                        while (cycles < next) @(posedge clk);
                        in_valid <= 1;
                        in_byte  <= jpeg[i];
                        in_last  <= (i == nbytes - 1);
                        do @(posedge clk); while (!in_ready);
                        in_valid <= 0;
                        in_last  <= 0;
                        next = next + inrate;
                    end
                end
                begin : count
                    do begin @(posedge clk); cycles++; end while (!done && cycles < 5000000);
                end
            join

            if (!done || error) begin
                $display("ERROR: image %0d: done %b error %b after %0d cycles", k, done, error, cycles);
                errors++;
            end
            $fdisplay(fo, "image %0d %0d %0d %0d", k, bytes.size(), cycles, dec_stalls);
            for (int i = 0; i < bytes.size(); i += 32) begin
                string line;
                line = "";
                for (int j = i; j < i + 32 && j < bytes.size(); j++) line = {line, $sformatf("%02h", bytes[j])};
                $fdisplay(fo, "%s", line);
            end
            $display("image %0d: %0dx%0d, %0d bytes in, %0d bytes out, %0d cycles, decoder stalled %0d cycles",
                     k, width, height, nbytes, bytes.size(), cycles, dec_stalls);
            repeat (50) @(posedge clk);
        end
        $fclose(fo);
        if (errors) $display("FAIL: %0d errors", errors);
        else $display("PASS (handshake checks)");
        $finish;
    end
endmodule
