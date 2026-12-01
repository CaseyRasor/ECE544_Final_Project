/**
 * @file	tb_wb_esp_spi.sv
 * @brief	Self-checking testbench for the wb_esp_spi SPI-slave peripheral
 *
 * Drives wb_esp_spi over Wishbone (one-cycle STB, CYC held until ACK, as
 * axilite2wbsp does) and models the ESP32 as the SPI master (mode 0, MSB
 * first).  The master samples MISO miso_dly ns after its rising SCLK edge.
 * A real ESP32-S3 samples noticeably late (hardware showed MISO read one bit
 * late with the v1.0 slave), so most tests use 30 ns, and the speed sweep
 * checks both ends of the valid sampling window at each SCLK rate.
 *
 * Small FIFOs (64 RX / 32 TX) keep the overflow tests short.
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
                           R_LASTLEN=8'h38;

    // CTRL bits
    localparam logic [31:0] C_RXIRQ=32'h01, C_TXIRQ=32'h02, C_XFERIRQ=32'h04, C_MBOXIRQ=32'h08,
                            C_RXFLUSH=32'h10, C_TXFLUSH=32'h20, C_ATTN=32'h40, C_ATTNAUTO=32'h80;
    // STATUS bits
    localparam int S_RXAVAIL=0, S_RXFULL=1, S_TXEMPTY=2, S_TXFULL=3, S_CS=4, S_ATTN=5,
                   S_IRQ=7, S_RXIRQ=8, S_TXIRQ=9,
                   S_OVR=16, S_FRAG=17, S_UND=18, S_XFER=19, S_MBOX=20;
    localparam logic [31:0] W1C_ALL = 32'h001F_0000;

    // SPI command byte
    localparam logic [7:0] CMD_POLL=8'h00, CMD_WRITE=8'h01, CMD_READ=8'h02, CMD_MBOX=8'h04;

    logic clk = 0, rst = 1;
    always #5 clk = ~clk;		// 100 MHz

    logic cyc=0, stb=0, we=0;
    logic [31:0] addr=0, wdata=0, rdata;
    logic ack;

    logic sclk = 0, cs_n = 1, mosi = 0;
    logic miso, attn, irq;

    wb_esp_spi #(
        .RX_LG(RX_LG), .TX_LG(TX_LG)
    ) dut (
        .i_clk(clk), .i_reset(rst),
        .i_wb_cyc(cyc), .i_wb_stb(stb), .i_wb_we(we), .i_wb_addr(addr),
        .i_wb_data(wdata), .i_wb_sel(4'hF), .o_wb_data(rdata), .o_wb_ack(ack),
        .ESP_SCLK(sclk), .ESP_CS_N(cs_n), .ESP_MOSI(mosi), .ESP_MISO(miso),
        .ESP_ATTN(attn), .o_irq(irq)
    );

    int errors = 0;
    `define CHECK(cond, msg) if (!(cond)) begin $error msg; errors++; end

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
    // window [-(T/2) + 30, T/2 + 20] ns with >= 5 ns to spare
    realtime     sweep [10][2] = '{
        '{50.0, -15.0}, '{50.0, 30.0}, '{50.0, 65.0},	// 10 MHz
        '{31.25, 5.0},  '{31.25, 45.0},					// 16 MHz
        '{25.0, 10.0},  '{25.0, 40.0},					// 20 MHz
        '{20.5, 15.0},  '{20.5, 35.0},					// ~24.4 MHz
        '{50.0, 30.0}};									// back to 10 MHz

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

        if (errors == 0) $display("*** TEST PASSED ***");
        else             $display("*** TEST FAILED: %0d errors ***", errors);
        $finish;
    end

    initial begin
        #5ms;
        $error("timeout");
        $finish;
    end

endmodule
