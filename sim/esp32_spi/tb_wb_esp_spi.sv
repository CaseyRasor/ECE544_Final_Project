/**
 * @file	tb_wb_esp_spi.sv
 * @brief	Self-checking testbench for the wb_esp_spi SPI-slave peripheral
 *
 * Drives wb_esp_spi over Wishbone (one-cycle STB, CYC held until ACK, as
 * axilite2wbsp does) and models the ESP32 as the SPI master (mode 0, MSB
 * first).  The master samples MISO miso_dly ns after its rising SCLK edge
 * (negative: before it).  MISO reaches the master T_PAD ns after the FPGA
 * changes it (output flip-flop to pad, board, ESP32 input).  Since slave v1.2
 * MISO changes on the falling edge itself, so each bit is valid from
 * T_PAD - T/2 to T_PAD + T/2 around the rising edge; the speed sweep samples
 * near both ends of that window and right on the edge (as the ESP32-S3 does)
 * at each SCLK rate.
 *
 * Small FIFOs (64 RX / 32 TX) keep the overflow tests short.
 *
 * v2.4 test (19): quad reads (command on MOSI, D dummy clocks, then header
 * bytes 1-7 and payload driven by the FPGA on four lines): 10 / 20 / ~24 MHz,
 * D = 2 and 5, filler past TX_AVAIL, a CPU refilling the TX FIFO while the
 * ESP32 reads, and no bus contention on IO0..IO3.
 * v2.0 tests (15-17): quad writes (command on MOSI, payload on four lines;
 * the testbench flags any cycle in which the FPGA and the ESP32 both drive
 * IO1/MISO), the hardware CRC-32, ESP_RXPIX32, and the downscaler's CNN words
 * for one block row of RGB565 and RGB888 against a model of the MicroBlaze
 * code.  tb_esp_downscale.sv checks whole images.
 *
 * v2.2 test (18): JPEG mode with a real 320x320 JPEG (jpeg_test.hex, from
 * make_jpeg_vectors.py): pass 1 decodes into the downscaler and checks all
 * 12288 CNN words against ds_model() of the reference RGB565 image
 * (jpeg_test_565.hex), the CRC, ESP_JPEGCNT / JPEGSIZE, and that bytes after
 * the JPEG stay in the RX FIFO; pass 2 (PIXOUT) reads the decoded pixels
 * through ESP_RXPIX32 as the display code does.
 */
`timescale 1ns/1ps
`default_nettype wire

module tb_wb_esp_spi;

    localparam int RX_LG = 6;			// 64-byte RX FIFO
    localparam int TX_LG = 5;			// 32-byte TX FIFO
    localparam int RX_N  = 1 << RX_LG;
    localparam int TX_N  = 1 << TX_LG;

    localparam logic [7:0] R_CTRL=8'h00, R_STATUS=8'h04, R_USER=8'h08, R_LEVEL=8'h0C,
                           R_RXTHRESH=8'h10, R_MAILBOX=8'h14, R_TXTHRESH=8'h18,
                           R_XFERCNT=8'h1C, R_TXDATA=8'h20, R_TXDATA32=8'h24,
                           R_RXDATA=8'h28, R_RXDATA32=8'h2C, R_ID=8'h30, R_FIFOSZ=8'h34,
                           R_LASTLEN=8'h38, R_RXCRC=8'h3C, R_DSCTRL=8'h40, R_DSCOUNT=8'h44,
                           R_RXPIX32=8'h48, R_RXPIX888=8'h4C, R_JPEGLEN=8'h50,
                           R_JPEGCNT=8'h54, R_JPEGSIZE=8'h58;
    // DSCTRL bits
    localparam logic [31:0] D_EN=32'h1, D_D24=32'h2, D_JPEG=32'h4, D_PIXOUT=32'h8;
    localparam int D_DONE=8, D_JDONE=9, D_JERR=10, D_JAVAIL=11;

    // CTRL bits
    localparam logic [31:0] C_RXIRQ=32'h01, C_TXIRQ=32'h02, C_XFERIRQ=32'h04, C_MBOXIRQ=32'h08,
                            C_RXFLUSH=32'h10, C_TXFLUSH=32'h20, C_ATTN=32'h40, C_ATTNAUTO=32'h80;
    // STATUS bits
    localparam int S_RXAVAIL=0, S_RXFULL=1, S_TXEMPTY=2, S_TXFULL=3, S_CS=4, S_ATTN=5,
                   S_IRQ=7, S_RXIRQ=8, S_TXIRQ=9,
                   S_OVR=16, S_FRAG=17, S_UND=18, S_XFER=19, S_MBOX=20;
    localparam logic [31:0] W1C_ALL = 32'h001F_0000;

    // SPI command byte
    localparam logic [7:0] CMD_POLL=8'h00, CMD_WRITE=8'h01, CMD_READ=8'h02, CMD_MBOX=8'h04,
                           CMD_QWRITE=8'h81, CMD_QREAD=8'h82;

    logic clk = 0, rst = 1;
    always #5 clk = ~clk;		// 100 MHz

    logic cyc=0, stb=0, we=0;
    logic [31:0] addr=0, wdata=0, rdata;
    logic ack;

    logic sclk = 0, cs_n = 1, mosi = 0;
    logic io2 = 1, io3 = 1;		// ESP32 WP/HD: idle high
    logic esp_io1 = 0, esp_io1_en = 0;	// the ESP32 driving IO1 (quad data)
    localparam realtime T_PAD = 8.0;	// FPGA MISO flip-flop to ESP32 input
    wire  miso_out, miso_oe, io1_pin, miso;
    // quad read: the FPGA drives IO0 (MOSI pin), IO2, IO3 while qoe
    wire  io0_out, io2_out, io3_out, qoe;
    logic esp_drv = 1;			// the ESP32 drives MOSI/IO2/IO3 (not in a quad read's data phase)
    wire  q0, q2, q3;			// what the ESP32 sees on IO0/IO2/IO3 (after the pad delay)
    assign #(T_PAD) q0 = qoe ? io0_out : (esp_drv ? mosi : 1'bz);
    assign #(T_PAD) q2 = qoe ? io2_out : (esp_drv ? io2  : 1'bz);
    assign #(T_PAD) q3 = qoe ? io3_out : (esp_drv ? io3  : 1'bz);
    logic attn, irq;
    logic ds_we;
    logic [31:0] ds_word;
    // the shared IO1 / MISO wire, driven by the FPGA or the ESP32
    assign io1_pin = miso_oe    ? miso_out : 1'bz;
    assign io1_pin = esp_io1_en ? esp_io1  : 1'bz;
    assign #(T_PAD) miso = io1_pin;

    wb_esp_spi #(
        .RX_LG(RX_LG), .TX_LG(TX_LG)
    ) dut (
        .i_clk(clk), .i_reset(rst),
        .i_wb_cyc(cyc), .i_wb_stb(stb), .i_wb_we(we), .i_wb_addr(addr),
        .i_wb_data(wdata), .i_wb_sel(4'hF), .o_wb_data(rdata), .o_wb_ack(ack),
        .ESP_SCLK(sclk), .ESP_CS_N(cs_n), .ESP_MOSI(mosi), .ESP_MISO(miso_out),
        .ESP_MISO_OE(miso_oe), .ESP_IO1(io1_pin), .ESP_IO2(io2), .ESP_IO3(io3),
        .ESP_IO0_OUT(io0_out), .ESP_IO2_OUT(io2_out), .ESP_IO3_OUT(io3_out), .ESP_QOE(qoe),
        .ESP_ATTN(attn), .o_ds_we(ds_we), .o_ds_word(ds_word),
        .i_ext_ds_sel(1'b0), .i_ext_ds_valid(1'b0), .i_ext_ds_byte(8'h00), .o_irq(irq)
    );

    int errors = 0;
    `define CHECK(cond, msg) if (!(cond)) begin $error msg; errors++; end

    // bus contention on IO1: both ends driving
    int contention = 0;
    always @(posedge clk) if (miso_oe === 1'b1 && esp_io1_en) contention++;
    // ... and on IO0/IO2/IO3 in a quad read
    int qcontention = 0;
    always @(posedge clk) if (qoe === 1'b1 && esp_drv) qcontention++;

    // CNN words from the downscaler
    logic [31:0] ds_got [$];
    always @(posedge clk) if (ds_we) ds_got.push_back(ds_word);

    // ---------------- Wishbone master ----------------
    task automatic wb_xfer(input logic w, input logic [7:0] off, input logic [31:0] d,
                           output logic [31:0] q);
        @(posedge clk);
        cyc <= 1; stb <= 1; we <= w; addr <= {24'h0, off}; wdata <= d;
        @(posedge clk);
        stb <= 0;
        while (!ack) @(posedge clk);
        q = rdata;
        cyc <= 0; we <= 0;
    endtask
    task automatic wr(input logic [7:0] off, input logic [31:0] d);
        logic [31:0] q; wb_xfer(1, off, d, q);
    endtask
    task automatic rd(input logic [7:0] off, output logic [31:0] q);
        wb_xfer(0, off, 0, q);
    endtask

    // queue bytes for the ESP32 (4 at a time where possible)
    task automatic cpu_send(input logic [7:0] b [$]);
        int i = 0;
        while (b.size() - i >= 4) begin
            wr(R_TXDATA32, {b[i+3], b[i+2], b[i+1], b[i]});
            i += 4;
        end
        while (i < b.size()) begin wr(R_TXDATA, {24'h0, b[i]}); i++; end
    endtask

    // as cpu_send, but waits for room in the TX FIFO (ESP_LEVEL[31:16])
    task automatic cpu_send_fc(input logic [7:0] b [$]);
        logic [31:0] q;
        int i = 0;
        while (i < b.size()) begin
            rd(R_LEVEL, q);
            if (TX_N - int'(q[31:16]) >= 4 && b.size() - i >= 4) begin
                wr(R_TXDATA32, {b[i+3], b[i+2], b[i+1], b[i]});
                i += 4;
            end
            else if (TX_N - int'(q[31:16]) >= 1 && b.size() - i < 4) begin
                wr(R_TXDATA, {24'h0, b[i]});
                i++;
            end
        end
    endtask

    // read n received bytes (4 at a time where possible)
    task automatic cpu_recv(input int n, output logic [7:0] b [$]);
        logic [31:0] q;
        b.delete();
        while (n >= 4) begin
            rd(R_RXDATA32, q);
            b.push_back(q[7:0]); b.push_back(q[15:8]); b.push_back(q[23:16]); b.push_back(q[31:24]);
            n -= 4;
        end
        while (n > 0) begin
            rd(R_RXDATA, q);
            `CHECK(q[31] === 1'b0, ("RXDATA unexpectedly empty"))
            b.push_back(q[7:0]);
            n--;
        end
    endtask

    // ---------------- ESP32 model: SPI master, mode 0 ----------------
    realtime hp     = 50.0;		// SCLK half period (ns): 10 MHz
    realtime t_css  = 50.0;		// CS# low to first rising edge
    realtime t_csh  = 50.0;		// last falling edge to CS# high
    realtime t_gap  = 100.0;	// CS# high between transactions
    realtime miso_dly = 30.0;	// master samples MISO this long after rising SCLK
    int      extra_bits = 0;	// clock this many extra bits (fragment test)

    // MISO samples, taken by forked processes miso_dly after each rising edge
    logic smp [int];

    task automatic spi_xfer(input logic [7:0] tx [$], output logic [7:0] rx [$]);
        int nbit = 0;
        rx.delete();
        smp.delete();
        cs_n = 0;
        #(t_css);
        foreach (tx[i]) begin
            for (int k = 7; k >= 0; k--) begin
                mosi = tx[i][k];
                if (miso_dly < 0) begin			// sample before the rising edge
                    realtime lead;
                    lead = 0.0 - miso_dly;
                    #(hp - lead);
                    smp[nbit] = miso;
                    #(lead);
                    sclk = 1;
                end
                else begin
                    #(hp);
                    sclk = 1;
                    fork
                        automatic int idx = nbit;
                        begin #(miso_dly); smp[idx] = miso; end
                    join_none
                end
                nbit++;
                #(hp);
                sclk = 0;
            end
        end
        for (int k = 0; k < extra_bits; k++) begin
            mosi = 1; #(hp); sclk = 1; #(hp); sclk = 0;
        end
        #(t_csh);
        cs_n = 1;
        if (miso_dly > 0) #(miso_dly);	// let the last sample land
        for (int i = 0; i < tx.size(); i++) begin
            logic [7:0] b;
            for (int k = 0; k < 8; k++) b[7-k] = smp[8*i + k];
            rx.push_back(b);
        end
        #(t_gap);
    endtask

    // quad write: CMD on MOSI, then two 4-bit clocks per byte, high nibble
    // first, {IO3, IO2, IO1, IO0}.  The ESP32 drives IO1 only after the
    // command byte and releases it before CS# goes high.
    task automatic spi_quad_write(input logic [7:0] payload [$]);
        cs_n = 0;
        #(t_css);
        for (int k = 7; k >= 0; k--) begin
            mosi = CMD_QWRITE[k];
            #(hp); sclk = 1; #(hp); sclk = 0;
        end
        esp_io1_en = 1;
        foreach (payload[i]) begin
            for (int n = 1; n >= 0; n--) begin
                {io3, io2, esp_io1, mosi} = payload[i][4*n +: 4];
                #(hp); sclk = 1; #(hp); sclk = 0;
            end
        end
        #(t_csh);
        esp_io1_en = 0;
        io2 = 1; io3 = 1; mosi = 0;
        cs_n = 1;
        #(t_gap);
    endtask

    // quad read: CMD 0x82 | D << 3 on MOSI, D dummy clocks (the ESP32 stops
    // driving after the command), then 2 clocks per byte on all four lines,
    // sampled just before each rising edge.  Returns 7 header bytes + n.
    task automatic spi_quad_read(input int d, input int n, output logic [7:0] rx [$]);
        logic [7:0] cmd;
        logic [3:0] hi;
        cmd = CMD_QREAD | 8'(d << 3);
        rx.delete();
        cs_n = 0;
        #(t_css);
        for (int k = 7; k >= 0; k--) begin
            mosi = cmd[k];
            #(hp); sclk = 1; #(hp); sclk = 0;
        end
        esp_drv = 0;					// released at the last falling edge
        for (int k = 0; k < ((d < 2) ? 2 : d); k++) begin
            #(hp); sclk = 1; #(hp); sclk = 0;
        end
        for (int i = 0; i < 7 + n; i++) begin
            for (int nb = 1; nb >= 0; nb--) begin
                #(hp - 2.0);				// 2 ns before the rising edge
                if (nb) hi = {q3, q2, miso, q0};
                else    rx.push_back({hi, q3, q2, miso, q0});
                #(2.0); sclk = 1; #(hp); sclk = 0;
            end
        end
        #(t_csh);
        cs_n = 1;
        #(T_PAD);
        esp_drv = 1;
        mosi = 0; io2 = 1; io3 = 1;
        #(t_gap);
    endtask

    // zlib CRC-32 of a byte list
    function automatic logic [31:0] crc32(input logic [7:0] b [$]);
        logic [31:0] c = 32'hFFFF_FFFF;
        foreach (b[i]) begin
            c ^= {24'h0, b[i]};
            for (int k = 0; k < 8; k++) c = c[0] ? ((c >> 1) ^ 32'hEDB8_8320) : (c >> 1);
        end
        return ~c;
    endfunction

    // The MicroBlaze downscale (downscale_row/downscale_finish): 2.5:1 area
    // average of 320-pixel rows, RGB565 expanded to 8 bits, words with the
    // first byte in [7:0].  Only complete 5-row block rows are produced.
    function automatic void ds_model(input logic [7:0] img [$], input bit d24,
                                     output logic [31:0] words [$]);
        int bpp = d24 ? 3 : 2;
        int rows = img.size() / (320 * bpp);
        logic [7:0] outb [$];
        words.delete();
        for (int by = 0; by < 2 * (rows / 5); by++)
            for (int bx = 0; bx < 128; bx++) begin
                int sum [3] = '{0, 0, 0};
                for (int yy = 0; yy < 3; yy++)
                    for (int xx = 0; xx < 3; xx++) begin
                        int o = ((by * 5 / 2 + yy) * 320 + bx * 5 / 2 + xx) * bpp;
                        int wy = (yy == ((by % 2) ? 0 : 2)) ? 1 : 2;
                        int wx = (xx == ((bx % 2) ? 0 : 2)) ? 1 : 2;
                        int weight = wx * wy;
                        if (d24) begin
                            sum[0] += weight * int'(img[o]); sum[1] += weight * int'(img[o + 1]); sum[2] += weight * int'(img[o + 2]);
                        end
                        else begin
                            logic [15:0] px = {img[o], img[o + 1]};
                            logic [4:0] r5 = px[15:11], b5 = px[4:0];
                            logic [5:0] g6 = px[10:5];
                            sum[0] += weight * int'({r5, r5[4:2]}); sum[1] += weight * int'({g6, g6[5:4]}); sum[2] += weight * int'({b5, b5[4:2]});
                        end
                    end
                for (int c = 0; c < 3; c++) outb.push_back(8'((sum[c] + 12) / 25));
            end
        for (int i = 0; i < outb.size(); i += 4)
            words.push_back({outb[i + 3], outb[i + 2], outb[i + 1], outb[i]});
    endfunction

    // RGB888 -> RGB565 as the MicroBlaze did it: (r >> 3) << 11 | (g >> 2) << 5 | b >> 3
    function automatic logic [15:0] to565(input logic [7:0] r, g, b);
        return {r[7:3], g[7:2], b[7:3]};
    endfunction

    // header + payload helpers
    typedef struct {
        logic [7:0]  sync;
        logic [7:0]  flags;
        int          rx_free;
        int          tx_avail;
        logic [15:0] user;
    } hdr_t;

    function automatic hdr_t parse_hdr(input logic [7:0] rx [$]);
        hdr_t h;
        h.sync     = rx[0];
        h.flags    = rx[1];
        h.rx_free  = {rx[2], rx[3]};
        h.tx_avail = {rx[4], rx[5]};
        h.user     = {rx[6], rx[7]};
        return h;
    endfunction

    // one transaction: header (cmd + optional mailbox) then payload
    task automatic esp_txn(input logic [7:0] cmd, input logic [31:0] mbox,
                           input logic [7:0] payload_out [$], input int n_payload,
                           output hdr_t h, output logic [7:0] payload_in [$]);
        logic [7:0] tx [$];
        logic [7:0] rx [$];
        tx = '{cmd, 8'h00, 8'h00, 8'h00, mbox[31:24], mbox[23:16], mbox[15:8], mbox[7:0]};
        for (int i = 0; i < n_payload; i++)
            tx.push_back((i < payload_out.size()) ? payload_out[i] : 8'h00);
        spi_xfer(tx, rx);
        h = parse_hdr(rx);
        `CHECK(h.sync === 8'hA5, ("header sync %02h (MISO broken?)", h.sync))
        `CHECK(h.flags[7:4] === 4'd1, ("protocol version %0d", h.flags[7:4]))
        payload_in.delete();
        for (int i = 8; i < rx.size(); i++) payload_in.push_back(rx[i]);
    endtask

    task automatic esp_poll(output hdr_t h);
        logic [7:0] none [$];
        logic [7:0] pin [$];
        esp_txn(CMD_POLL, 0, none, 0, h, pin);
    endtask

    // Send a byte list with quad writes, flow-controlled by status polls,
    // while a second process (the "CPU") drains the RX FIFO 4 bytes at a time.
    task automatic quad_stream(input logic [7:0] data [$], output logic [7:0] got [$]);
        int sent = 0;
        got.delete();
        fork
            begin	// ESP32
                hdr_t hh;
                while (sent < data.size()) begin
                    int chunk;
                    esp_poll(hh);
                    chunk = (hh.rx_free < data.size() - sent) ? hh.rx_free : data.size() - sent;
                    if (chunk >= 16 || chunk == data.size() - sent) begin
                        spi_quad_write(data[sent : sent + chunk - 1]);
                        sent += chunk;
                    end
                end
            end
            begin	// CPU
                logic [31:0] qq;
                while (got.size() < data.size()) begin
                    rd(R_LEVEL, qq);
                    if (qq[15:0] >= 4) begin
                        rd(R_RXDATA32, qq);
                        got.push_back(qq[7:0]); got.push_back(qq[15:8]);
                        got.push_back(qq[23:16]); got.push_back(qq[31:24]);
                    end
                end
            end
        join
    endtask

    // Stream an RGB888 row with quad writes while the CPU reads RXPIX888
    // (6 bytes per read); count pixel pairs that differ from to565().
    task automatic quad_stream_px888(input logic [7:0] data [$], output int bad);
        int sent = 0, got = 0;
        bad = 0;
        fork
            begin
                hdr_t hh;
                while (sent < data.size()) begin
                    int chunk;
                    esp_poll(hh);
                    chunk = (hh.rx_free < data.size() - sent) ? hh.rx_free : data.size() - sent;
                    if (chunk >= 16 || chunk == data.size() - sent) begin
                        spi_quad_write(data[sent : sent + chunk - 1]);
                        sent += chunk;
                    end
                end
            end
            begin
                logic [31:0] qq;
                while (got < data.size()) begin
                    rd(R_LEVEL, qq);
                    if (qq[15:0] >= 6) begin
                        rd(R_RXPIX888, qq);
                        if (qq !== {to565(data[got + 3], data[got + 4], data[got + 5]),
                                    to565(data[got], data[got + 1], data[got + 2])}) bad++;
                        got += 6;
                    end
                end
            end
        join
    endtask

    task automatic expect_bytes(input logic [7:0] got [$], input logic [7:0] exp [$],
                                input string what);
        if (got.size() != exp.size()) begin
            $error("%s: got %0d bytes, expected %0d", what, got.size(), exp.size()); errors++;
        end
        for (int i = 0; i < exp.size() && i < got.size(); i++)
            if (got[i] !== exp[i]) begin
                $error("%s: byte %0d = %02h, expected %02h", what, i, got[i], exp[i]); errors++;
            end
    endtask

    function automatic void rand_bytes(input int n, output logic [7:0] b [$]);
        b.delete();
        repeat (n) b.push_back(8'($urandom));
    endfunction

    // ---------------- test sequence ----------------
    logic [31:0] q;
    hdr_t        h;
    logic [7:0]  a [$], b [$], c [$], none [$];
    // {SCLK half period, MISO sample delay} pairs, each inside the valid
    // window [T_PAD - T/2, T_PAD + T/2] ns with >= 5 ns to spare, plus a
    // sample right on the rising edge (0 ns) at every rate
    realtime     sweep [13][2] = '{
        '{50.0, -35.0},  '{50.0, 0.0},  '{50.0, 45.0},	// 10 MHz
        '{31.25, -18.0}, '{31.25, 0.0}, '{31.25, 30.0},	// 16 MHz
        '{25.0, -12.0},  '{25.0, 0.0},  '{25.0, 25.0},	// 20 MHz
        '{20.5, -8.0},   '{20.5, 0.0},  '{20.5, 20.0},	// ~24.4 MHz
        '{50.0, 30.0}};									// back to 10 MHz
    realtime     qspeed [3] = '{50.0, 25.0, 20.5};		// quad: 10, 20, ~24.4 MHz

    initial begin
        repeat (10) @(posedge clk);
        rst = 0;
        repeat (10) @(posedge clk);

        // ================= 1. reset values =================
        rd(R_ID, q);      `CHECK(q === 32'h4553_5049, ("ID %h", q))
        rd(R_FIFOSZ, q);  `CHECK(q === {16'(TX_N), 16'(RX_N)}, ("FIFOSZ %h", q))
        rd(R_CTRL, q);    `CHECK(q === 0, ("CTRL reset %h", q))
        rd(R_USER, q);    `CHECK(q === 0, ("USER reset %h", q))
        rd(R_LEVEL, q);   `CHECK(q === 0, ("LEVEL reset %h", q))
        rd(R_STATUS, q);  `CHECK(q[S_TXEMPTY] && !q[S_RXAVAIL] && !q[S_CS], ("STATUS reset %h", q))
        `CHECK(miso === 1'b1, ("MISO idle should show bit 7 of 0xA5"))
        `CHECK(attn === 1'b0 && irq === 1'b0, ("ATTN/IRQ reset"))
        $display("[%0t] 1. reset values done", $time);

        // ================= 2. status poll =================
        esp_poll(h);
        `CHECK(h.flags === 8'h12, ("poll flags %02h", h.flags))		// ver 1, RX_EMPTY
        `CHECK(h.rx_free == RX_N, ("poll rx_free %0d", h.rx_free))
        `CHECK(h.tx_avail == 0, ("poll tx_avail %0d", h.tx_avail))
        `CHECK(h.user === 16'h0, ("poll user %h", h.user))
        rd(R_XFERCNT, q); `CHECK(q === 1, ("XFERCNT %0d", q))
        rd(R_STATUS, q);  `CHECK(!q[S_XFER], ("poll must not set XFER_DONE"))
        $display("[%0t] 2. status poll done", $time);

        // ================= 3. USER word =================
        wr(R_USER, 32'h1234_BEEF);
        rd(R_USER, q);    `CHECK(q === 32'h0000_BEEF, ("USER %h", q))
        esp_poll(h);      `CHECK(h.user === 16'hBEEF, ("header user %h", h.user))
        $display("[%0t] 3. USER word done", $time);

        // ================= 4. ESP32 -> FPGA write =================
        rand_bytes(41, a);
        esp_txn(CMD_WRITE, 0, a, a.size(), h, b);
        rd(R_LEVEL, q);   `CHECK(q[15:0] == 41, ("RX level %0d", q[15:0]))
        rd(R_STATUS, q);  `CHECK(q[S_XFER] && q[S_RXAVAIL], ("STATUS after write %h", q))
        rd(R_LASTLEN, q); `CHECK(q == 41, ("LASTLEN %0d", q))
        esp_poll(h);      `CHECK(h.rx_free == RX_N - 41 && !h.flags[1], ("rx_free %0d flags %02h", h.rx_free, h.flags))
        cpu_recv(41, b);
        expect_bytes(b, a, "write payload");
        rd(R_STATUS, q);  `CHECK(!q[S_RXAVAIL], ("RX not empty after read"))
        wr(R_STATUS, W1C_ALL);
        rd(R_STATUS, q);  `CHECK(!q[S_XFER], ("XFER_DONE not cleared"))
        $display("[%0t] 4. ESP32 -> FPGA write done", $time);

        // ================= 5. FPGA -> ESP32 read (split, nothing lost) =================
        rand_bytes(20, a);
        cpu_send(a);
        esp_poll(h);
        `CHECK(h.tx_avail == 20 && h.flags[0], ("tx_avail %0d flags %02h", h.tx_avail, h.flags))
        esp_txn(CMD_READ, 0, none, 12, h, b);
        expect_bytes(b, a[0:11], "read part 1");
        esp_txn(CMD_READ, 0, none, 12, h, b);		// 8 left, then 4 filler bytes
        `CHECK(h.tx_avail == 8, ("tx_avail after part 1: %0d", h.tx_avail))
        c = a[12:19]; repeat (4) c.push_back(8'h00);
        expect_bytes(b, c, "read part 2");
        esp_poll(h);      `CHECK(h.tx_avail == 0 && !h.flags[0], ("tx_avail at end %0d", h.tx_avail))
        rd(R_STATUS, q);  `CHECK(q[S_TXEMPTY] && !q[S_XFER], ("STATUS after reads %h", q))
        $display("[%0t] 5. FPGA -> ESP32 read done", $time);

        // ===== 6. READ limited to header TX_AVAIL (data queued mid-transaction) =====
        rand_bytes(4, a);
        rand_bytes(4, c);
        cpu_send(a);
        fork
            esp_txn(CMD_READ, 0, none, 10, h, b);
            begin
                #(20 * 2 * hp);					// during the header
                cpu_send(c);
            end
        join
        `CHECK(h.tx_avail == 4, ("mid-txn tx_avail %0d", h.tx_avail))
        begin
            logic [7:0] e [$];
            e = a; repeat (6) e.push_back(8'h00);
            expect_bytes(b, e, "read capped at TX_AVAIL");
        end
        esp_txn(CMD_READ, 0, none, 4, h, b);
        `CHECK(h.tx_avail == 4, ("late bytes tx_avail %0d", h.tx_avail))
        expect_bytes(b, c, "late bytes");
        $display("[%0t] 6. READ cap done", $time);

        // ================= 7. full duplex =================
        rand_bytes(16, a);		// ESP32 -> FPGA
        rand_bytes(16, c);		// FPGA -> ESP32
        cpu_send(c);
        esp_txn(CMD_WRITE | CMD_READ, 0, a, 16, h, b);
        expect_bytes(b, c, "duplex MISO");
        cpu_recv(16, b);
        expect_bytes(b, a, "duplex MOSI");
        wr(R_STATUS, W1C_ALL);
        $display("[%0t] 7. full duplex done", $time);

        // ================= 8. mailbox =================
        wr(R_CTRL, C_MBOXIRQ);
        esp_txn(CMD_POLL, 32'hCAFE_F00D, none, 0, h, b);	// MAILBOX bit not set
        rd(R_MAILBOX, q); `CHECK(q === 0, ("mailbox written without CMD.MAILBOX: %h", q))
        `CHECK(!irq, ("MBOX irq without mailbox"))
        esp_txn(CMD_MBOX, 32'h1234_5678, none, 0, h, b);
        rd(R_MAILBOX, q); `CHECK(q === 32'h1234_5678, ("MAILBOX %h", q))
        rd(R_STATUS, q);  `CHECK(q[S_MBOX] && q[S_IRQ], ("STATUS mbox %h", q))
        `CHECK(irq, ("MBOX irq"))
        wr(R_STATUS, 32'(1) << S_MBOX);
        `CHECK(!irq, ("MBOX irq not cleared"))
        wr(R_CTRL, 0);
        $display("[%0t] 8. mailbox done", $time);

        // ================= 9. overrun =================
        rand_bytes(RX_N + 6, a);
        esp_txn(CMD_WRITE, 0, a, a.size(), h, b);
        rd(R_LEVEL, q);   `CHECK(q[15:0] == RX_N, ("RX level after overrun %0d", q[15:0]))
        rd(R_STATUS, q);  `CHECK(q[S_OVR] && q[S_RXFULL], ("STATUS overrun %h", q))
        rd(R_LASTLEN, q); `CHECK(q == RX_N + 6, ("LASTLEN overrun %0d", q))
        esp_poll(h);      `CHECK(h.rx_free == 0 && h.flags[2], ("overrun hdr rx_free %0d flags %02h", h.rx_free, h.flags))
        cpu_recv(RX_N, b);
        expect_bytes(b, a[0:RX_N-1], "overrun kept bytes");
        wr(R_STATUS, W1C_ALL);
        rd(R_STATUS, q);  `CHECK(!q[S_OVR], ("OVERRUN not cleared"))
        $display("[%0t] 9. overrun done", $time);

        // ================= 10. fragment + RX flush =================
        rand_bytes(5, a);
        extra_bits = 3;
        esp_txn(CMD_WRITE, 0, a, 5, h, b);
        extra_bits = 0;
        rd(R_STATUS, q);  `CHECK(q[S_FRAG], ("FRAG not set"))
        rd(R_LEVEL, q);   `CHECK(q[15:0] == 5, ("partial byte stored? level %0d", q[15:0]))
        wr(R_CTRL, C_RXFLUSH);
        rd(R_LEVEL, q);   `CHECK(q[15:0] == 0, ("RX flush level %0d", q[15:0]))
        wr(R_STATUS, W1C_ALL);
        $display("[%0t] 10. fragment / RX flush done", $time);

        // ================= 11. interrupts =================
        wr(R_RXTHRESH, 16);
        wr(R_CTRL, C_RXIRQ);
        rand_bytes(15, a);
        esp_txn(CMD_WRITE, 0, a, 15, h, b);
        `CHECK(!irq, ("RX irq below threshold"))
        rand_bytes(1, a);
        esp_txn(CMD_WRITE, 0, a, 1, h, b);
        `CHECK(irq, ("RX irq at threshold"))
        cpu_recv(16, b);
        `CHECK(!irq, ("RX irq after drain"))
        wr(R_STATUS, W1C_ALL);

        wr(R_CTRL, C_XFERIRQ);
        esp_poll(h);
        `CHECK(!irq, ("XFER irq on poll"))
        esp_txn(CMD_WRITE, 0, a, 1, h, b);
        `CHECK(irq, ("XFER irq after write"))
        wr(R_STATUS, 32'(1) << S_XFER);
        `CHECK(!irq, ("XFER irq not cleared"))
        wr(R_CTRL, C_RXFLUSH);

        wr(R_TXTHRESH, 0);
        wr(R_CTRL, C_TXIRQ);
        @(posedge clk);
        `CHECK(irq, ("TX irq with empty TX"))
        wr(R_TXDATA, 8'h55);
        @(posedge clk);
        `CHECK(!irq, ("TX irq with data queued"))
        esp_txn(CMD_READ, 0, none, 1, h, b);
        `CHECK(b[0] === 8'h55, ("TX irq byte %02h", b[0]))
        `CHECK(irq, ("TX irq after ESP32 read"))
        wr(R_CTRL, 0);
        $display("[%0t] 11. interrupts done", $time);

        // ================= 12. ATTN =================
        wr(R_CTRL, C_ATTN);
        repeat (2) @(posedge clk);
        `CHECK(attn, ("ATTN sw"))
        esp_poll(h);      `CHECK(h.flags[3], ("ATTN flag %02h", h.flags))
        wr(R_CTRL, C_ATTNAUTO);
        repeat (2) @(posedge clk);
        `CHECK(!attn, ("ATTN auto with no data"))
        wr(R_TXDATA, 8'h77);
        repeat (4) @(posedge clk);
        `CHECK(attn, ("ATTN auto with data"))
        esp_txn(CMD_READ, 0, none, 1, h, b);
        repeat (4) @(posedge clk);
        `CHECK(!attn, ("ATTN auto after read"))
        rd(R_STATUS, q);  `CHECK(!q[S_ATTN], ("STATUS ATTN %h", q))
        wr(R_CTRL, 0);
        $display("[%0t] 12. ATTN done", $time);

        // ================= 13. TX flush =================
        rand_bytes(10, a);
        cpu_send(a);
        wr(R_CTRL, C_TXFLUSH);
        rd(R_LEVEL, q);   `CHECK(q[31:16] == 0, ("TX flush level %0d", q[31:16]))
        esp_poll(h);      `CHECK(h.tx_avail == 0, ("TX flush tx_avail %0d", h.tx_avail))
        $display("[%0t] 13. TX flush done", $time);

        // ===== 14. speed sweep: full duplex, back-to-back transactions =====
        t_gap = 40.0;	// minimum CS# high time: 3 clocks + margin
        foreach (sweep[s]) begin
            hp       = sweep[s][0];
            miso_dly = sweep[s][1];
            t_css    = hp;
            t_csh    = hp;
            rand_bytes(TX_N, c);
            cpu_send(c);
            // TX FIFO (32) + output stage (1): one more byte must fit
            wr(R_TXDATA, 8'hE1);
            c.push_back(8'hE1);
            rd(R_LEVEL, q); `CHECK(q[31:16] == TX_N + 1, ("TX level %0d", q[31:16]))
            esp_poll(h);
            `CHECK(h.tx_avail == TX_N + 1, ("sweep tx_avail %0d", h.tx_avail))
            rand_bytes(TX_N + 1, a);
            esp_txn(CMD_WRITE | CMD_READ, 0, a, TX_N + 1, h, b);
            expect_bytes(b, c, $sformatf("sweep MISO @ %.1f MHz, sample %0.0f ns", 500.0 / hp, miso_dly));
            esp_txn(CMD_WRITE, 0, a, 0, h, b);		// back-to-back header-only
            `CHECK(h.tx_avail == 0, ("sweep tx_avail after %0d", h.tx_avail))
            cpu_recv(TX_N + 1, b);
            expect_bytes(b, a, $sformatf("sweep MOSI @ %.1f MHz", 500.0 / hp));
            rd(R_STATUS, q);
            `CHECK((q & W1C_ALL & ~(32'(1) << S_XFER)) == 0, ("sweep errors %h", q))
            wr(R_STATUS, W1C_ALL);
            $display("[%0t] 14. %.1f MHz SCLK, MISO sampled %0.0f ns: done", $time, 500.0 / hp, miso_dly);
        end

        // ================= 15. quad writes =================
        t_gap    = 100.0;
        miso_dly = 0.0;		// polls in between: sample on the edge, as the ESP32-S3 does
        foreach (qspeed[s]) begin
            hp    = qspeed[s];
            t_css = hp;
            t_csh = hp;
            wr(R_RXCRC, 0);
            rand_bytes(RX_N - 4, a);
            spi_quad_write(a);
            `CHECK(miso_oe === 1'b1, ("MISO not driven again after a quad write"))
            rd(R_LEVEL, q);   `CHECK(q[15:0] == RX_N - 4, ("quad RX level %0d", q[15:0]))
            rd(R_LASTLEN, q); `CHECK(q == RX_N - 4, ("quad LASTLEN %0d", q))
            rd(R_RXCRC, q);   `CHECK(q === crc32(a), ("quad CRC %h, expected %h", q, crc32(a)))
            rd(R_STATUS, q);  `CHECK((q & W1C_ALL & ~(32'(1) << S_XFER)) == 0, ("quad errors %h", q))
            cpu_recv(RX_N - 4, b);
            expect_bytes(b, a, $sformatf("quad payload @ %.1f MHz", 500.0 / hp));
            esp_poll(h);      `CHECK(h.rx_free == RX_N, ("poll after quad: rx_free %0d", h.rx_free))
            wr(R_STATUS, W1C_ALL);
            $display("[%0t] 15. quad write @ %.1f MHz: done", $time, 500.0 / hp);
        end
        `CHECK(contention == 0, ("IO1 driven by both ends for %0d cycles", contention))

        // ================= 16. RXPIX32 =================
        hp = 25.0; t_css = hp; t_csh = hp;
        a = '{8'h12, 8'h34, 8'h56, 8'h78, 8'h9A, 8'hBC, 8'hDE, 8'hF0};
        spi_quad_write(a);
        rd(R_RXPIX32, q); `CHECK(q === 32'h5678_1234, ("RXPIX32 %h", q))
        rd(R_RXDATA32, q); `CHECK(q === 32'hF0DE_BC9A, ("RXDATA32 after RXPIX32 %h", q))
        rd(R_RXPIX32, q); `CHECK(q === 32'h0, ("RXPIX32 empty %h", q))
        rd(R_STATUS, q);  `CHECK(q[S_UND], ("RXPIX32 underrun not flagged"))
        wr(R_STATUS, W1C_ALL);
        $display("[%0t] 16. RXPIX32 done", $time);

        // ================= 16b. RXPIX888 =================
        // R0 G0 B0 R1 G1 B1, twice; then 4 bytes left: underrun, nothing popped
        a = '{8'hF8, 8'hFC, 8'hF8, 8'h12, 8'h34, 8'h56,
              8'h00, 8'h00, 8'hFF, 8'h87, 8'h65, 8'h43,
              8'hAA, 8'hBB, 8'hCC, 8'hDD};
        spi_quad_write(a);
        rd(R_RXPIX888, q);
        `CHECK(q === {5'h02, 6'h0D, 5'h0A, 5'h1F, 6'h3F, 5'h1F}, ("RXPIX888 #1 %h", q))
        rd(R_RXPIX888, q);
        `CHECK(q === {5'h10, 6'h19, 5'h08, 5'h00, 6'h00, 5'h1F}, ("RXPIX888 #2 %h", q))
        rd(R_RXPIX888, q); `CHECK(q === 32'h0, ("RXPIX888 with 4 bytes %h", q))
        rd(R_STATUS, q);   `CHECK(q[S_UND], ("RXPIX888 underrun not flagged"))
        rd(R_RXDATA32, q); `CHECK(q === 32'hDDCC_BBAA, ("bytes after RXPIX888 underrun %h", q))
        wr(R_STATUS, W1C_ALL);
        // whole 320-pixel RGB888 row through RXPIX888 vs a software conversion
        begin
            logic [7:0] row [$];
            int bad = 0;
            rand_bytes(960, row);
            quad_stream_px888(row, bad);
            `CHECK(bad == 0, ("RXPIX888 row: %0d wrong pixel pairs", bad))
        end
        $display("[%0t] 16b. RXPIX888 done", $time);

        // ===== 17. downscaler: one block row (5 image rows) per depth =====
        for (int d24 = 0; d24 < 2; d24++) begin
            logic [31:0] exp_w [$];
            rand_bytes(5 * 320 * (d24 ? 3 : 2), a);
            for (int i = 0; i < 30; i++) a[i] = 8'hFF;	// a full-scale block
            ds_got.delete();
            wr(R_RXCRC, 0);
            wr(R_DSCTRL, d24 ? 32'h3 : 32'h1);
            quad_stream(a, b);
            expect_bytes(b, a, $sformatf("downscale stream payload (depth %0d)", d24 ? 24 : 16));
            repeat (20) @(posedge clk);
            ds_model(a, d24, exp_w);
            `CHECK(ds_got.size() == 192, ("downscaler words %0d, expected 192", ds_got.size()))
            for (int i = 0; i < 192 && i < ds_got.size(); i++)
                `CHECK(ds_got[i] === exp_w[i], ("downscale word %0d = %h, expected %h", i, ds_got[i], exp_w[i]))
            rd(R_DSCOUNT, q); `CHECK(q == 192, ("DSCOUNT %0d", q))
            rd(R_DSCTRL, q);  `CHECK((q & 32'h7FF) === (d24 ? 32'h3 : 32'h1), ("DSCTRL %h (not done yet)", q))
            rd(R_RXCRC, q);   `CHECK(q === crc32(a), ("stream CRC %h, expected %h", q, crc32(a)))
            rd(R_STATUS, q);  `CHECK((q & W1C_ALL & ~(32'(1) << S_XFER)) == 0, ("stream errors %h", q))
            wr(R_STATUS, W1C_ALL);
            wr(R_DSCTRL, 0);
            $display("[%0t] 17. downscaler RGB%0d block row done", $time, d24 ? 888 : 565);
        end
        `CHECK(contention == 0, ("IO1 driven by both ends for %0d cycles", contention))

        // ===== 18. JPEG mode (v2.2): pass 1 -> CNN words, pass 2 -> CPU pixels =====
        begin
            logic [7:0]  jpg [$], img [$], hdr [$], tail [$], none_q [$], first [$], rest [$];
            logic [31:0] exp_w [$];
            logic [7:0]  bv;
            int fd, n, bad;
            hp = 25.0; t_css = hp; t_csh = hp;		// 20 MHz
            fd = $fopen("jpeg_test.hex", "r");
            `CHECK(fd != 0, ("cannot open jpeg_test.hex (run make_jpeg_vectors.py)"))
            while ($fscanf(fd, "%h", bv) == 1) jpg.push_back(bv);
            $fclose(fd);
            fd = $fopen("jpeg_test_565.hex", "r");
            while ($fscanf(fd, "%h", bv) == 1) img.push_back(bv);
            $fclose(fd);
            `CHECK(img.size() == 204800, ("jpeg_test_565.hex: %0d bytes", img.size()))
            ds_model(img, 0, exp_w);
            for (int i = 0; i < jpg.size(); i++)
                if (i < 32) first.push_back(jpg[i]); else rest.push_back(jpg[i]);
            rd(R_DSCTRL, q);  `CHECK(q[D_JAVAIL], ("JPEG_AVAIL not set"))

            // pass 1: a 4-byte stand-in header, the JPEG, then 4 bytes of the next message.
            // Like the real ESP32, the first file bytes arrive with the header, so
            // they wait in the RX FIFO when JPEG mode starts (a byte was lost there).
            hdr  = '{8'h4A, 8'h50, 8'h47, 8'h31};
            tail = '{8'hC0, 8'hFF, 8'hEE, 8'h01};
            ds_got.delete();
            spi_quad_write({hdr, first});
            rd(R_RXDATA32, q); `CHECK(q === 32'h3147_504A, ("header word %h", q))
            wr(R_RXCRC, 0);
            wr(R_JPEGLEN, jpg.size());
            wr(R_DSCTRL, D_EN | D_JPEG);
            begin
                int sent = 32;
                logic [7:0] all [$];
                hdr_t hh;
                all = {jpg, tail};
                while (sent < all.size()) begin
                    int chunk;
                    esp_poll(hh);
                    chunk = (hh.rx_free < all.size() - sent) ? hh.rx_free : all.size() - sent;
                    if (chunk >= 16 || chunk == all.size() - sent) begin
                        spi_quad_write(all[sent : sent + chunk - 1]);
                        sent += chunk;
                    end
                end
            end
            n = 0;
            do begin rd(R_DSCTRL, q); n++; end while (!(q[D_JDONE] && q[D_DONE]) && n < 200000);
            `CHECK(q[D_JDONE] && q[D_DONE] && !q[D_JERR], ("JPEG pass 1 DSCTRL %h", q))
            repeat (20) @(posedge clk);
            `CHECK(ds_got.size() == 12288, ("JPEG: %0d CNN words, expected 12288", ds_got.size()))
            bad = 0;
            for (int i = 0; i < 12288 && i < ds_got.size(); i++)
                if (ds_got[i] !== exp_w[i]) begin
                    if (bad < 5) $error("JPEG CNN word %0d = %h, expected %h", i, ds_got[i], exp_w[i]);
                    bad++;
                end
            errors += bad;
            rd(R_JPEGCNT, q);  `CHECK(q == jpg.size(), ("JPEGCNT %0d, expected %0d", q, jpg.size()))
            rd(R_JPEGSIZE, q); `CHECK(q === {16'd320, 16'd320}, ("JPEGSIZE %h", q))
            // the CRC restarted after the first 32 file bytes were already stored
            rd(R_RXCRC, q);    `CHECK(q === crc32({rest, tail}), ("JPEG CRC %h, expected %h", q, crc32({rest, tail})))
            rd(R_LEVEL, q);    `CHECK(q[15:0] == 0, ("pixel FIFO level %0d in pass 1", q[15:0]))
            rd(R_STATUS, q);   `CHECK((q & W1C_ALL & ~(32'(1) << S_XFER)) == 0, ("JPEG errors %h", q))
            wr(R_STATUS, W1C_ALL);
            wr(R_DSCTRL, 0);					// back to the RX FIFO
            rd(R_LEVEL, q);    `CHECK(q[15:0] == 4, ("RX level after JPEG %0d, expected 4", q[15:0]))
            rd(R_RXDATA32, q); `CHECK(q === 32'h01EE_FFC0, ("bytes after the JPEG %h", q))
            $display("[%0t] 18. JPEG pass 1 (%0d bytes -> CNN): done, %0d word errors", $time, jpg.size(), bad);

            // pass 2: decoded pixels to the CPU through RXPIX32 (again with the
            // first file bytes already waiting when JPEG mode starts)
            spi_quad_write(first);
            wr(R_JPEGLEN, jpg.size());
            wr(R_DSCTRL, D_JPEG | D_PIXOUT);
            bad = 0;
            fork
                begin
                    int sent = 32;
                    hdr_t hh;
                    while (sent < jpg.size()) begin
                        int chunk;
                        esp_poll(hh);
                        chunk = (hh.rx_free < jpg.size() - sent) ? hh.rx_free : jpg.size() - sent;
                        if (chunk >= 16 || chunk == jpg.size() - sent) begin
                            spi_quad_write(jpg[sent : sent + chunk - 1]);
                            sent += chunk;
                        end
                    end
                end
                begin
                    int got = 0;
                    logic [31:0] qq;
                    while (got < 204800) begin
                        rd(R_LEVEL, qq);
                        if (qq[15:0] >= 4) begin
                            rd(R_RXPIX32, qq);
                            if (qq !== {img[got + 2], img[got + 3], img[got], img[got + 1]}) begin
                                if (bad < 5) $error("JPEG pixel pair at byte %0d = %h", got, qq);
                                bad++;
                            end
                            got += 4;
                        end
                    end
                end
            join
            errors += bad;
            rd(R_DSCTRL, q);   `CHECK(q[D_JDONE] && !q[D_JERR], ("JPEG pass 2 DSCTRL %h", q))
            rd(R_STATUS, q);   `CHECK((q & W1C_ALL & ~(32'(1) << S_XFER)) == 0, ("JPEG pass 2 errors %h", q))
            wr(R_STATUS, W1C_ALL);
            wr(R_DSCTRL, 0);
            $display("[%0t] 18. JPEG pass 2 (pixels -> CPU): done, %0d pixel-pair errors", $time, bad);
        end
        // ===== 19. quad reads (v2.4) =====
        begin
            realtime qrate [3] = '{50.0, 25.0, 20.5};	// 10, 20, ~24.4 MHz
            int      qd [3] = '{2, 2, 5};
            wr(R_USER, 32'h0000_5A3C);
            for (int r = 0; r < 3; r++) begin
                hp = qrate[r];
                rand_bytes(TX_N - 4, a);
                cpu_send(a);
                repeat (5) @(posedge clk);
                // read 4 more than queued: those are filler and remove nothing
                spi_quad_read(qd[r], a.size() + 4, c);
                `CHECK(c[0][7:4] === 4'd1, ("quad read flags %02h (misaligned?)", c[0]))
                `CHECK({c[3], c[4]} == a.size(), ("quad read tx_avail %0d", {c[3], c[4]}))
                `CHECK({c[5], c[6]} === 16'h5A3C, ("quad read user %02h%02h", c[5], c[6]))
                b.delete();
                for (int i = 7; i < 7 + a.size(); i++) b.push_back(c[i]);
                expect_bytes(b, a, $sformatf("quad read @ %.1f MHz, D=%0d", 500.0 / hp, qd[r]));
                for (int i = 7 + a.size(); i < c.size(); i++)
                    `CHECK(c[i] === 8'h00, ("quad read filler byte %0d = %02h", i, c[i]))
                rd(R_LEVEL, q);  `CHECK(q[31:16] == 0, ("TX level after quad read %0d", q[31:16]))
                // a single-line read still works afterwards
                cpu_send('{8'h11, 8'h22});
                esp_txn(CMD_READ, 0, none, 2, h, b);
                `CHECK(b.size() == 2 && b[0] === 8'h11 && b[1] === 8'h22, ("single read after quad"))
                $display("[%0t] 19. quad read @ %.1f MHz, D=%0d: done", $time, 500.0 / hp, qd[r]);
            end
            // the CPU refills the FIFO while the ESP32 reads fixed-size quad reads
            hp = 25.0;
            rand_bytes(400, a);
            b.delete();
            fork
                cpu_send_fc(a);
                begin
                    int left = a.size(), guard = 0;
                    while (left > 0 && guard < 400) begin
                        int avail, take;
                        spi_quad_read(2, TX_N, c);
                        avail = {c[3], c[4]};
                        take  = (avail < TX_N) ? avail : TX_N;
                        for (int i = 0; i < take; i++) b.push_back(c[7 + i]);
                        left -= take;
                        guard++;
                    end
                end
            join
            expect_bytes(b, a, "quad reads while the CPU refills");
            `CHECK(qcontention == 0, ("IO0/IO2/IO3 driven by both ends for %0d cycles", qcontention))
            wr(R_USER, 0);
            hp = 50.0;
            $display("[%0t] 19. quad read stream (400 bytes, CPU refilling): done", $time);
        end

        `CHECK(contention == 0, ("IO1 driven by both ends for %0d cycles", contention))

        if (errors == 0) $display("*** TEST PASSED ***");
        else             $display("*** TEST FAILED: %0d errors ***", errors);
        $finish;
    end

    initial begin
        #200ms;
        $error("timeout");
        $finish;
    end

endmodule
