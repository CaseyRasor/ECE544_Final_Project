// Testbench for the vendored core_jpeg decoder (hdl/jpeg/core_jpeg).
// Decodes several JPEGs back to back without a reset in between.
//
// Input  (+in=<file>, default jpeg_in.txt), written by run_jpeg_sim.py:
//   <number of images>
//   then per image: <byte count> <word count> and that many 32-bit hex words
//   (first byte in bits [7:0]; the final word is padded with 00 bytes).
// Output (+out=<file>, default jpeg_out.txt), per image:
//   "image <k> <width> <height> <cycles>" then one RRGGBB hex line per pixel
//   in raster order.  Each pixel must be written exactly once.
// Random input gaps and output stalls (+stall=<percent>, default 25) check
// the valid/accept handshakes.
`timescale 1ns/1ps
module tb_jpeg_core;
    parameter int SUPPORT_WRITABLE_DHT = 1;
    localparam int MAXPIX = 320 * 320;

    logic clk = 0, rst = 1, start = 0;
    always #5 clk = ~clk;                      // 100 MHz

    logic        in_valid, in_last, in_accept;
    logic [31:0] in_data;
    logic [3:0]  in_strb;
    logic        out_valid, out_accept, idle;
    logic [15:0] width, height, px, py;
    logic [7:0]  r, g, b;

    jpeg_core #(.SUPPORT_WRITABLE_DHT(SUPPORT_WRITABLE_DHT)) dut (
        // core_jpeg bug: jpeg_input decodes markers from the data bus without
        // checking inport_valid, so a stale word during an input gap can fake a
        // marker (e.g. FF D8).  The FPGA wrapper zeroes the bus when not valid.
        // core_jpeg bug (SUPPORT_WRITABLE_DHT=1): jpeg_dht keeps the previous
        // image's Huffman state (symbol RAM pointer, empty code lengths), so the
        // FPGA wrapper resets the decoder at the start of every image.
        .clk_i(clk), .rst_i(rst || start),
        .inport_valid_i(in_valid), .inport_data_i(in_valid ? in_data : 32'h0), .inport_strb_i(in_strb),
        .inport_last_i(in_last), .outport_accept_i(out_accept),
        .inport_accept_o(in_accept), .outport_valid_o(out_valid),
        .outport_width_o(width), .outport_height_o(height),
        .outport_pixel_x_o(px), .outport_pixel_y_o(py),
        .outport_pixel_r_o(r), .outport_pixel_g_o(g), .outport_pixel_b_o(b),
        .idle_o(idle));

`ifdef TRACE
    // first entries of each internal stream (block 0 debugging)
    int nh = 0, nq = 0, ni = 0, no = 0;
    always @(posedge clk) begin
        if (dut.dqt_inport_valid_w && nh < 24) begin
            $display("huff  idx %0d data %0d id %h eob %b", dut.dqt_inport_idx_w, $signed(dut.dqt_outport_data_w), dut.dqt_inport_id_w, dut.dqt_inport_eob_w); nh++; end
        if (dut.idct_inport_valid_w && dut.idct_inport_accept_w && nq < 24) begin
            $display("dqt   idx %0d data %0d id %h", dut.idct_inport_idx_w, $signed(dut.idct_outport_data_w), dut.idct_inport_id_w); nq++; end
        if (dut.output_inport_valid_w && dut.output_inport_accept_w && ni < 70) begin
            $display("idct  idx %0d data %0d id %h", dut.output_inport_idx_w, $signed(dut.output_outport_data_w), dut.output_inport_id_w); ni++; end
        if (dut.u_jpeg_output.y_pop_w && no < 20) begin
            $display("out   y %0d cb %0d cr %0d idx %0d sub %0d", dut.u_jpeg_output.y_value_w, dut.u_jpeg_output.cb_value_w, dut.u_jpeg_output.cr_value_w, dut.u_jpeg_output.idx_q, dut.u_jpeg_output.subsmpl_q); no++; end
    end
`endif

    // block counters for hang reports
    int blk_huff, blk_idct, blk_out;
    always @(posedge clk) begin
        if (dut.dqt_inport_valid_w && dut.dqt_inport_eob_w) blk_huff++;
        if (dut.output_inport_valid_w && dut.output_inport_accept_w && dut.output_inport_idx_w == 63) blk_idct++;
    end

    logic [23:0] frame [MAXPIX];
    bit          seen  [MAXPIX];
    int          npix, errors, stall, istall, ostall;

    // output side: random stalls, collect pixels
    always @(posedge clk) begin
        out_accept <= ($urandom_range(99) >= ostall);
        if (!rst && out_valid && out_accept) begin
            int unsigned a;
            a = int'(py) * int'(width) + int'(px);     // 32-bit: 320*320 > 2^16
            if (px >= width || py >= height || int'(width) * int'(height) > MAXPIX) begin
                if (errors < 20) $display("ERROR: pixel (%0d,%0d) outside %0dx%0d", px, py, width, height);
                errors++;
            end
            else begin
                if (seen[a]) begin
                    if (errors < 20) $display("ERROR: pixel (%0d,%0d) written twice", px, py);
                    errors++;
                end
                seen[a] = 1;
                frame[a] = {r, g, b};
                npix++;
            end
        end
    end

    initial begin
        string inf, outf;
        int fi, fo, nimg, nbytes, nwords, cycles, timeout;
        logic [31:0] words [$];
        logic [31:0] w;

        if (!$value$plusargs("in=%s", inf)) inf = "jpeg_in.txt";
        if (!$value$plusargs("out=%s", outf)) outf = "jpeg_out.txt";
        if (!$value$plusargs("stall=%d", stall)) stall = 25;
        if (!$value$plusargs("istall=%d", istall)) istall = stall;   // input gaps
        if (!$value$plusargs("ostall=%d", ostall)) ostall = stall;   // output stalls
        if (!$value$plusargs("timeout=%d", timeout)) timeout = 2000000;
        fi = $fopen(inf, "r");
        fo = $fopen(outf, "w");
        if (fi == 0 || fo == 0) $fatal(1, "cannot open %s or %s", inf, outf);
        void'($fscanf(fi, "%d", nimg));

        in_valid = 0; in_last = 0; in_data = 0; in_strb = 0;
        repeat (10) @(posedge clk);
        rst <= 0;
        repeat (5) @(posedge clk);

        for (int k = 0; k < nimg; k++) begin
            void'($fscanf(fi, "%d %d", nbytes, nwords));
            words.delete();
            for (int i = 0; i < nwords; i++) begin
                void'($fscanf(fi, "%h", w));
                words.push_back(w);
            end
            start <= 1;
            @(posedge clk);
            start <= 0;
            foreach (seen[i]) seen[i] = 0;
            npix = 0;
            cycles = 0;
            blk_huff = 0;
            blk_idct = 0;

            fork
                begin : feed
                    for (int i = 0; i < nwords; i++) begin
                        while ($urandom_range(99) < istall) @(posedge clk);
                        in_valid <= 1;
                        in_data  <= words[i];
                        // core_jpeg bug: with inport_last set, jpeg_input accepts the
                        // word after its first byte and drops the rest (possibly
                        // the FF D9 that ends the image).  So, as the FPGA wrapper
                        // does: never set last, pad the final word with 00 bytes
                        // (ignored after EOI); the image ends at its EOI marker.
                        in_last  <= 0;
                        in_strb  <= 4'hf;
                        do @(posedge clk); while (!in_accept);
                        in_valid <= 0;
                        in_last  <= 0;
                    end
                end
                begin : count
                    // idle drops at SOI; then wait for it to rise again
                    do begin @(posedge clk); cycles++; end while (idle && cycles < 1000000);
                    do begin @(posedge clk); cycles++; end while (!idle && cycles < timeout);
                end
            join
            repeat (20) @(posedge clk);       // last pixels through the output register

            if (!idle) begin
                $display("HANG: input state %0d, bitbuffer count %0d drain %b valid %b, mcu state %0d, blocks huff %0d idct %0d, y level %0d cb %0d",
                    dut.u_jpeg_input.state_q, dut.u_jpeg_bitbuffer.count_q, dut.u_jpeg_bitbuffer.drain_q,
                    dut.u_jpeg_bitbuffer.outport_valid_o, dut.u_jpeg_mcu_proc.state_q, blk_huff, blk_idct,
                    dut.u_jpeg_output.y_level_w, dut.u_jpeg_output.cb_level_w);
                $display("ERROR: image %0d: decoder not idle after %0d cycles", k, cycles);
                errors++;
            end
            if (npix != int'(width) * int'(height)) begin
                $display("ERROR: image %0d: %0d pixels written, expected %0d", k, npix, int'(width) * int'(height));
                errors++;
            end
            $fdisplay(fo, "image %0d %0d %0d %0d", k, width, height, cycles);
            for (int i = 0; i < int'(width) * int'(height); i++) $fdisplay(fo, "%06h", frame[i]);
            $display("image %0d: %0dx%0d, %0d bytes, %0d pixels, %0d cycles", k, width, height, nbytes, npix, cycles);
        end
        $fclose(fo);
        if (errors) $display("FAIL: %0d errors", errors);
        else $display("PASS (handshake checks)");
        $finish;
    end
endmodule
