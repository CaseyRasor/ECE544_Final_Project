/**
 * @file	jpeg_enc.sv
 * @brief	Baseline JPEG encoder for the camera stream (320x320, YCbCr 4:2:2)
 *
 * @date	06-Dec-2026
 * @version	1.0
 *
 * @detail
 * Encodes every camera frame (while i_enable) as the entropy-coded scan of a
 * baseline JPEG: YCbCr 4:2:2, MCU = 16x8 pixels = blocks Y0 Y1 Cb Cr,
 * Annex K Huffman tables, quantisation by software-written reciprocals.
 * Software writes the file around it: SOI, DQT (its Q tables), SOF0 (W x H,
 * Y 2x1, Cb/Cr 1x1), the four Annex K DHTs, SOS, then this scan, then EOI.
 * The bytes are stuffed (FF -> FF 00) and the scan is padded with 1 bits.
 * sim/jpeg_enc/jpeg_enc_model.py is a bit-exact model (and makes the tables).
 *
 * Data path (all on i_clk, 100 MHz; the camera is never stalled):
 *   pixels -> RGB565 pairs -> YCbCr (shift-add, LUTs) -> strip buffer: two
 *   8-line strips, one 32-bit word {Cr, Cb, Y1, Y0} per pixel pair, 3 x RAMB36
 *   -> 8x8 DCT, rows then columns, two DSP multiply-accumulators (C[u] and
 *   C[u+4] of the same sample each clock), ~530 clocks per block, i.e. a
 *   strip of 20 MCUs in ~0.43 ms (the camera fills one in ~0.93 ms)
 *   -> coefficient buffer (two blocks, LUT RAM) -> quantiser (one DSP, zigzag
 *   order) -> run-length / Huffman coder (AC codes in one RAMB18) -> bit
 *   packer with byte stuffing -> output FIFO of 32-bit words, first byte in
 *   [7:0], read by software (o_rd_data / i_rd).
 *
 * A frame is bad (o_bad with o_done) if a strip buffer was still in use when
 * the camera started refilling it, the output FIFO overflowed, or the frame
 * was cut short (the encoder then stops it at once).  Software drops it:
 * o_len is then 4 x the words really pushed for that frame (o_done comes two
 * clocks after the frame's last write, once that write is in).
 *
 * Fixed point: pass 1 R = round(sum C * (p - 128) / 2^11) (2 fraction bits),
 * pass 2 F = round(sum C * R / 2^15), C = round(8192 * c(u)/2 * cos(...)),
 * q = sign(F) * ((|F| * rcp + 2^15) >> 16), AC clamped to +-1023.
 */
// SPDX-License-Identifier: MIT

`default_nettype none

module jpeg_enc
    import jpeg_enc_tables::*;
#(
    parameter int W      = 320,		// multiple of 16, at most 320
    parameter int H      = 320,		// multiple of 8
    parameter int OUT_LG = 9		// output FIFO: 2**OUT_LG words (2 KB)
) (
    input  wire logic        i_clk,
    input  wire logic        i_rst,

    input  wire logic        i_enable,		// encode the frames that start while this is set

    // camera pixels (inside the W x H window)
    input  wire logic        i_frame_start,
    input  wire logic        i_pix_valid,
    input  wire logic [15:0] i_pix,		// RGB565
    input  wire logic [11:0] i_x,
    input  wire logic [11:0] i_y,

    // quantisation reciprocals: [5:0] zigzag index, [6] chroma; round(65536 / Q)
    input  wire logic        i_q_we,
    input  wire logic [6:0]  i_q_addr,
    input  wire logic [15:0] i_q_data,

    // output FIFO
    input  wire logic        i_rd,			// remove o_rd_data (when o_rd_valid)
    output logic      [31:0] o_rd_data,		// next word, first byte in [7:0]
    output logic             o_rd_valid,
    output logic [OUT_LG+1:0] o_level,		// words waiting (FIFO + output stage)

    output logic             o_busy,		// a frame is being encoded
    output logic             o_done,		// pulse: a frame's last word is in the FIFO
    output logic             o_bad,		// with o_done: drop that frame
    output logic      [23:0] o_len			// with o_done: bytes of that frame
);

    // A strip is 8 pixel rows = one row of MCUs (16 x 8 pixels each).
    localparam int STRIPS = H / 8;
    localparam int MCUS   = W / 16;
    localparam int SWORDS = (W / 2) * 8;	// words per strip (1280)

    logic abort;		// a frame was cut short: clear the pipeline

    //==========================================================================
    // 1. Pixels -> YCbCr 4:2:2 words -> strip buffer
    //==========================================================================
    logic        wr_on;			// this frame is being encoded
    logic [15:0] p0;			// first pixel of a pair
    logic        pv_d;			// pair complete (stage 0)
    logic [15:0] pa, pb;		// the pair: left (even x) and right (odd x) pixel
    logic [11:0] px_d, py_d;	// position of the right pixel

    // Stage 0: collect horizontal pixel pairs (4:2:2 shares one Cb/Cr per pair).
    always_ff @(posedge i_clk) begin
        pv_d <= 1'b0;
        if (i_rst) begin
            p0 <= '0; pa <= '0; pb <= '0; px_d <= '0; py_d <= '0;
        end
        else if (i_pix_valid && wr_on) begin
            if (!i_x[0])
                p0 <= i_pix;
            else begin
                pa   <= p0;
                pb   <= i_pix;
                px_d <= i_x;
                py_d <= i_y;
                pv_d <= 1'b1;
            end
        end
    end

    // stage 1: RGB565 -> RGB888 and the chroma sums
    // x5/x6 widen 5/6-bit channels by repeating their top bits.  rs/gs/bs are
    // R+G+B of the two pixels; the pair's chroma is computed from these sums.
    function automatic logic [7:0] x5(input logic [4:0] v); return {v, v[4:2]}; endfunction
    function automatic logic [7:0] x6(input logic [5:0] v); return {v, v[5:4]}; endfunction

    logic [7:0]  r0, g0, b0, r1, g1, b1;
    logic [8:0]  rs, gs, bs;
    logic        pv1;
    logic [11:0] px1, py1;
    always_ff @(posedge i_clk) begin
        pv1 <= pv_d;
        px1 <= px_d; py1 <= py_d;
        r0 <= x5(pa[15:11]); g0 <= x6(pa[10:5]); b0 <= x5(pa[4:0]);
        r1 <= x5(pb[15:11]); g1 <= x6(pb[10:5]); b1 <= x5(pb[4:0]);
        rs <= 9'(x5(pa[15:11])) + 9'(x5(pb[15:11]));
        gs <= 9'(x6(pa[10:5]))  + 9'(x6(pb[10:5]));
        bs <= 9'(x5(pa[4:0]))   + 9'(x5(pb[4:0]));
    end

    // stage 2: products (constants: shift-add in LUTs, no DSPs)
    // JFIF colour conversion with coefficients scaled by 256:
    //   Y  = ( 77 R + 150 G +  29 B) / 256
    //   Cb = (-43 R -  85 G + 128 B) / 256 + 128
    //   Cr = (128 R - 107 G -  21 B) / 256 + 128
    // Chroma uses the pair sums, so its divisor becomes 512 (average of two).
    (* use_dsp = "no" *) logic [16:0] ya_r, ya_g, ya_b, yb_r, yb_g, yb_b;
    (* use_dsp = "no" *) logic signed [17:0] cb_r, cb_g, cb_b, cr_r, cr_g, cr_b;
    logic        pv2;
    logic [11:0] px2, py2;
    always_ff @(posedge i_clk) begin
        pv2 <= pv1;
        px2 <= px1; py2 <= py1;
        ya_r <= 17'(r0) * 17'd77;  ya_g <= 17'(g0) * 17'd150; ya_b <= 17'(b0) * 17'd29;
        yb_r <= 17'(r1) * 17'd77;  yb_g <= 17'(g1) * 17'd150; yb_b <= 17'(b1) * 17'd29;
        cb_r <= -(18'sd43 * $signed({9'd0, rs}));
        cb_g <= -(18'sd85 * $signed({9'd0, gs}));
        cb_b <= $signed({2'b00, bs, 7'd0});		// 128 * bs
        cr_r <= $signed({2'b00, rs, 7'd0});		// 128 * rs
        cr_g <= -(18'sd107 * $signed({9'd0, gs}));
        cr_b <= -(18'sd21 * $signed({9'd0, bs}));
    end

    // stage 3: sums, shifts, clamp -> word
    // +128 / +256 are the rounding halves of the /256 and /512 shifts.
    // Y cannot leave 0..255, so only Cb/Cr need clamping.
    function automatic logic [7:0] clamp8(input logic signed [11:0] v);
        return (v < 0) ? 8'd0 : (v > 255) ? 8'd255 : v[7:0];
    endfunction
    logic signed [19:0] cb_s, cr_s;
    logic [17:0] y0_s, y1_s;
    assign y0_s = 18'(ya_r) + 18'(ya_g) + 18'(ya_b) + 18'd128;
    assign y1_s = 18'(yb_r) + 18'(yb_g) + 18'(yb_b) + 18'd128;
    assign cb_s = 20'(cb_r) + 20'(cb_g) + 20'(cb_b) + 20'sd256;
    assign cr_s = 20'(cr_r) + 20'(cr_g) + 20'(cr_b) + 20'sd256;

    logic        sw_we;
    logic [11:0] sw_addr;
    logic [31:0] sw_data;
    logic        sw_strip_end;		// this word ends a strip
    logic [11:0] sw_strip;			// strip index of this word
    always_ff @(posedge i_clk) begin
        sw_we        <= pv2 && !abort;
        sw_data      <= {clamp8(12'(cr_s >>> 9) + 12'sd128), clamp8(12'(cb_s >>> 9) + 12'sd128),
                         y1_s[15:8], y0_s[15:8]};
        // Address: strip parity (y bit 3) picks the half of the buffer, then
        // row-in-strip * (W/2) + pair index x/2.
        sw_addr      <= 12'(py2[3] ? SWORDS : 0) + 12'(py2[2:0]) * 12'(W / 2) + 12'(px2[11:1]);
        sw_strip     <= py2 >> 3;
        sw_strip_end <= (px2 == 12'(W - 1)) && (py2[2:0] == 3'd7);
    end

    // strip buffer: 3 x (1024 x 32) block RAMs, address 0 .. 2*SWORDS-1
    (* ram_style = "block" *) logic [31:0] sb0 [0:1023];
    (* ram_style = "block" *) logic [31:0] sb1 [0:1023];
    (* ram_style = "block" *) logic [31:0] sb2 [0:1023];
    logic [11:0] sr_addr;			// DCT read address (combinational)
    logic [31:0] sr0, sr1, sr2;
    logic [1:0]  sr_bank;
    always_ff @(posedge i_clk) begin
        if (sw_we && sw_addr[11:10] == 2'd0) sb0[sw_addr[9:0]] <= sw_data;
        if (sw_we && sw_addr[11:10] == 2'd1) sb1[sw_addr[9:0]] <= sw_data;
        if (sw_we && sw_addr[11:10] == 2'd2) sb2[sw_addr[9:0]] <= sw_data;
        sr0 <= sb0[sr_addr[9:0]];
        sr1 <= sb1[sr_addr[9:0]];
        sr2 <= sb2[sr_addr[9:0]];
        sr_bank <= sr_addr[11:10];
    end
    // Read data, selecting the bank the address chose one clock earlier.
    logic [31:0] sr_word;
    assign sr_word = (sr_bank == 2'd0) ? sr0 : (sr_bank == 2'd1) ? sr1 : sr2;

    //--------------------------------------------------------------------------
    // Strip handshake.  ready[b]: strip in buffer b is complete; the encoder
    // clears it when it is done with the strip.  A buffer may be refilled only
    // when it is neither ready nor being encoded.
    //--------------------------------------------------------------------------
    // Per buffer b: s_first/s_last mark the frame's first/last strip (the
    // coder resets DC prediction / flushes the bit packer there); s_bad marks
    // a strip from a frame already known to be bad.
    logic [1:0]  s_ready, s_first, s_last, s_bad;
    logic        enc_on;			// encoder working on a strip
    logic        enc_buf;			// ... in this buffer
    logic        enc_strip_done;	// the encoder finishes its strip this clock (enc_buf still its buffer)
    logic        frame_bad;			// the frame being written is bad
    logic [11:0] rows_done;			// strips written in this frame

    always_ff @(posedge i_clk) begin
        abort <= 1'b0;
        if (i_rst) begin
            wr_on     <= 1'b0;
            s_ready   <= '0;
            s_first   <= '0;
            s_last    <= '0;
            s_bad     <= '0;
            frame_bad <= 1'b0;
            rows_done <= '0;
        end
        else begin
            if (i_frame_start) begin
                // the previous frame stopped before its last strip: drop it
                if (wr_on && rows_done != 12'(STRIPS))
                    abort <= 1'b1;
                wr_on     <= i_enable;
                frame_bad <= 1'b0;
                rows_done <= '0;
            end
            // a strip starts: its buffer must be free
            if (pv2 && px2 == 12'd1 && py2[2:0] == 3'd0 && !abort &&
                (s_ready[py2[3]] || (enc_on && enc_buf == py2[3])))
                frame_bad <= 1'b1;
            // The strip's last word is written: hand the buffer to the encoder.
            if (sw_we && sw_strip_end) begin
                s_ready[sw_addr >= 12'(SWORDS)] <= 1'b1;
                s_first[sw_addr >= 12'(SWORDS)] <= (sw_strip == 12'd0);
                s_last [sw_addr >= 12'(SWORDS)] <= (sw_strip == 12'(STRIPS - 1));
                s_bad  [sw_addr >= 12'(SWORDS)] <= frame_bad;
                rows_done <= sw_strip + 12'd1;
                if (sw_strip == 12'(STRIPS - 1)) wr_on <= 1'b0;
            end
            if (enc_strip_done) s_ready[enc_buf] <= 1'b0;
            if (abort) begin
                s_ready <= '0;
            end
        end
    end

    //==========================================================================
    // 2. DCT: per block, pass 1 (rows) then pass 2 (columns), 256 MACs each
    //    on two DSPs.  cnt = {pass, i[2:0], j[1:0], k[2:0]}:
    //      pass 1: y = i, u = j and j+4, x = k (sample f(y, x))
    //      pass 2: u = i, v = j and j+4, y = k (sample R(y, u))
    //==========================================================================
    typedef enum logic [2:0] {D_IDLE, D_P1, D_W1, D_P2, D_W2, D_HAND} dstate_t;
    dstate_t     dst;
    logic [7:0]  cnt;			// {i, j, k}
    logic [3:0]  dwait;			// clocks waited for the MAC pipeline to drain
    logic [4:0]  mcu;			// MCU within the strip (0 .. MCUS-1)
    logic [1:0]  blk;			// block within the MCU: 0 Y0, 1 Y1, 2 Cb, 3 Cr
    logic        cbw;			// coefficient buffer DCT writes
    logic [1:0]  cb_full;		// coefficient buffer holds a block for the coder
    logic        cb_release;	// coder: done with buffer cbr
    logic        cbr;
    // Per coefficient buffer: component (0 Y, 1 Cb, 2 Cr) and the block's
    // frame-first / frame-last / bad tags.
    logic [1:0]  cb_comp0, cb_comp1;
    logic [1:0]  cb_firstf, cb_lastf, cb_badf;

    // pass-1 sample address: row y = cnt[7:5] of the strip, the MCU's 8 words
    // (16 pixels), then the word holding sample x = cnt[2:0].  Each word has
    // two Y samples but one Cb and one Cr, so Cb/Cr blocks read 8 words and
    // the Y blocks read 4 words each, two samples per word.
    always_comb begin
        sr_addr = 12'(enc_buf ? SWORDS : 0) + 12'(cnt[7:5]) * 12'(W / 2) + 12'(mcu) * 12'd8;
        if (blk[1]) sr_addr = sr_addr + 12'(cnt[2:0]);					// Cb / Cr: word x
        else        sr_addr = sr_addr + 12'(blk[0] ? 4 : 0) + 12'(cnt[2:1]);	// Y: word (blk*8 + x) / 2
    end

    // transpose buffer (pass 1 results): two banks, u < 4 and u >= 4, [y*4 + u%4]
    logic signed [15:0] tb_lo [0:31];
    logic signed [15:0] tb_hi [0:31];
    // coefficient buffers: [buf][v%4][u], banks v < 4 and v >= 4
    logic signed [11:0] cb_lo [0:63];
    logic signed [11:0] cb_hi [0:63];

    // MAC pipeline side band: s0 = issue, s1 = sample read, s2 = A/B regs,
    // s3 = M, s4 = P (accumulator), s5 = result
    logic       v1, v2, v3, v4;
    logic       f1, f2, f3, f4;		// first product of a sum
    logic       l1, l2, l3, l4;		// last product of a sum
    logic       ps1, ps2, ps3, ps4;	// pass 2
    logic [4:0] dst1, dst2, dst3, dst4;	// {i, j}: where the sums go
    logic [2:0] k1;					// pass 1: x (byte select)
    logic [1:0] blk1;				// pass 1: block (byte select)

    // Pass 2 reads the transpose buffer column-wise: R(y = k, u = i).
    logic signed [15:0] t_rd;		// pass 2 sample (transpose buffer, read at s0)
    assign t_rd = cnt[7] ? tb_hi[{cnt[2:0], cnt[6:5]}] : tb_lo[{cnt[2:0], cnt[6:5]}];

    logic signed [15:0] samp2_1;	// pass 2 sample at s1
    logic signed [13:0] c0_1, c1_1;	// coefficients at s1

    // DSP operands: a_r = sample (shared), b0_r/b1_r = cosine coefficients for
    // u (or v) = j and j+4; two products per clock into acc0 / acc1.
    logic signed [24:0] a_r;
    logic signed [17:0] b0_r, b1_r;
    (* use_dsp = "yes" *) logic signed [42:0] m0, m1;
    (* use_dsp = "yes" *) logic signed [47:0] acc0, acc1;

    logic issue;
    assign issue = (dst == D_P1) || (dst == D_P2);

    always_ff @(posedge i_clk) begin
        // s0 -> s1
        v1   <= issue && !abort;
        f1   <= (cnt[2:0] == 3'd0);
        l1   <= (cnt[2:0] == 3'd7);
        ps1  <= (dst == D_P2);
        dst1 <= cnt[7:3];
        k1   <= cnt[2:0];
        blk1 <= blk;
        samp2_1 <= t_rd;
        // pass 1: C[u][x], u = j / j+4, x = k; pass 2: C[v][y], v = j / j+4, y = k
        c0_1 <= dct_c({1'b0, cnt[4:3], cnt[2:0]});
        c1_1 <= dct_c({1'b1, cnt[4:3], cnt[2:0]});

        // s1 -> s2: sample (level shifted for pass 1)
        v2 <= v1; f2 <= f1; l2 <= l1; ps2 <= ps1; dst2 <= dst1;
        if (ps1)
            a_r <= 25'(samp2_1);
        else begin
            logic [7:0] s;
            s = blk1[1] ? (blk1[0] ? sr_word[31:24] : sr_word[23:16])
                      : (k1[0] ? sr_word[15:8] : sr_word[7:0]);
            a_r <= 25'($signed({1'b0, s}) - 9'sd128);
        end
        b0_r <= 18'(c0_1);
        b1_r <= 18'(c1_1);

        // s2 -> s3
        v3 <= v2; f3 <= f2; l3 <= l2; ps3 <= ps2; dst3 <= dst2;
        m0 <= a_r * b0_r;
        m1 <= a_r * b1_r;

        // s3 -> s4
        v4 <= v3; f4 <= f3; l4 <= l3; ps4 <= ps3; dst4 <= dst3;
        // f3 restarts the sum with the first of 8 products.
        if (v3) begin
            acc0 <= f3 ? 48'(m0) : acc0 + 48'(m0);
            acc1 <= f3 ? 48'(m1) : acc1 + 48'(m1);
        end
    end

    // s4 -> s5: results, rounded and scaled as in the header's fixed-point
    // notes (pass 1 keeps 2 fraction bits, pass 2 none).
    always_ff @(posedge i_clk) begin
        if (v4 && l4) begin
            if (!ps4) begin
                // R(y, u) with u = j and j+4: [y*4 + j]
                tb_lo[{dst4[4:2], dst4[1:0]}] <= 16'((acc0 + 48'sd1024) >>> 11);
                tb_hi[{dst4[4:2], dst4[1:0]}] <= 16'((acc1 + 48'sd1024) >>> 11);
            end
            else begin
                // F(v, u) with u = i, v = j and j+4: [buf][j][u]
                cb_lo[{cbw, dst4[1:0], dst4[4:2]}] <= 12'((acc0 + 48'sd16384) >>> 15);
                cb_hi[{cbw, dst4[1:0], dst4[4:2]}] <= 12'((acc1 + 48'sd16384) >>> 15);
            end
        end
    end

    // DCT sequencer: for each block of each MCU of the strip,
    //   D_P1 (256 issues) -> D_W1 (drain, wait for a free coefficient buffer)
    //   -> D_P2 (256 issues) -> D_W2 (drain) -> D_HAND (hand block to coder).
    assign enc_strip_done = (dst == D_HAND) && (blk == 2'd3) && (mcu == 5'(MCUS - 1));

    always_ff @(posedge i_clk) begin
        if (i_rst || abort) begin
            dst     <= D_IDLE;
            cnt     <= '0;
            dwait   <= '0;
            mcu     <= '0;
            blk     <= '0;
            enc_on  <= 1'b0;
            enc_buf <= 1'b0;
            cbw     <= 1'b0;
        end
        else begin
            case (dst)
                D_IDLE: begin
                    // enc_buf already points at the expected next strip; take
                    // the other one only if that is the one ready
                    if (s_ready[!enc_buf] && !s_ready[enc_buf]) begin
                        enc_buf <= !enc_buf;
                        enc_on  <= 1'b1;
                        mcu     <= '0;
                        blk     <= '0;
                        dst     <= D_P1;
                        cnt     <= '0;
                    end
                    else if (s_ready[enc_buf]) begin
                        enc_on  <= 1'b1;
                        mcu     <= '0;
                        blk     <= '0;
                        dst     <= D_P1;
                        cnt     <= '0;
                    end
                end
                D_P1: begin
                    cnt <= cnt + 8'd1;
                    if (cnt == 8'hFF) begin dst <= D_W1; dwait <= '0; end
                end
                D_W1: begin		// let the last pass-1 sums land (and wait for a free buffer)
                    dwait <= dwait + 4'd1;
                    if (dwait >= 4'd6 && !cb_full[cbw]) begin dst <= D_P2; cnt <= '0; end
                end
                D_P2: begin
                    cnt <= cnt + 8'd1;
                    if (cnt == 8'hFF) begin dst <= D_W2; dwait <= '0; end
                end
                D_W2: begin
                    dwait <= dwait + 4'd1;
                    if (dwait >= 4'd6) dst <= D_HAND;
                end
                D_HAND: begin
                    // hand the block to the coder, go on with the next one
                    cbw <= !cbw;
                    if (blk != 2'd3) begin
                        blk <= blk + 2'd1;
                        dst <= D_P1;
                        cnt <= '0;
                    end
                    else if (mcu != 5'(MCUS - 1)) begin
                        blk <= '0;
                        mcu <= mcu + 5'd1;
                        dst <= D_P1;
                        cnt <= '0;
                    end
                    else begin
                        enc_on  <= 1'b0;		// s_ready[enc_buf] clears now (enc_strip_done)
                        enc_buf <= !enc_buf;
                        dst     <= D_IDLE;
                    end
                end
                default: dst <= D_IDLE;
            endcase
        end
    end

    // block tags, handed over with the coefficient buffer
    logic blk_first, blk_last;
    assign blk_first = s_first[enc_buf] && mcu == '0 && blk == 2'd0;
    assign blk_last  = s_last[enc_buf]  && mcu == 5'(MCUS - 1) && blk == 2'd3;

    always_ff @(posedge i_clk) begin
        if (i_rst || abort) begin
            cb_full <= '0;
        end
        else begin
            if (dst == D_HAND) begin
                cb_full[cbw] <= 1'b1;
                if (cbw) begin
                    cb_comp1     <= blk[1] ? {1'b0, 1'b1} + {1'b0, blk[0]} : 2'd0;
                end
                else begin
                    cb_comp0     <= blk[1] ? {1'b0, 1'b1} + {1'b0, blk[0]} : 2'd0;
                end
                cb_firstf[cbw] <= blk_first;
                cb_lastf[cbw]  <= blk_last;
                cb_badf[cbw]   <= s_bad[enc_buf];
            end
            if (cb_release) cb_full[cbr] <= 1'b0;
        end
    end

    //==========================================================================
    // 3. Quantiser (zigzag order) -> qbuf, then the run-length / Huffman coder
    //==========================================================================
    // Reciprocal table written by software: [6] = chroma, [5:0] = zigzag
    // index (matching the order the coder reads the coefficients in).
    logic [15:0] qtab [0:127];
    always_ff @(posedge i_clk) if (i_q_we) qtab[i_q_addr] <= i_q_data;

    // E_IDLE  wait for a coefficient buffer;  E_Q  issue 64 quantiser reads;
    // E_QW    wait for them to land in qbuf, release the coefficient buffer;
    // E_ENC   walk qbuf emitting DC, AC (run/size), ZRL and EOB items;
    // E_FLUSH wait for the last item; flush the packer after the frame's
    //         last block (E_DONE waits for that flush).
    typedef enum logic [2:0] {E_IDLE, E_Q, E_QW, E_ENC, E_FLUSH, E_DONE} estate_t;
    estate_t     est;
    logic [6:0]  qk;			// quantiser index (issue)
    logic [5:0]  ek;			// coder index
    logic [1:0]  e_comp;
    logic        e_first, e_last, e_bad;
    logic signed [11:0] qbuf [0:63];	// quantised block, zigzag order
    logic signed [11:0] pred [0:2];	// previous DC per component (DC is coded as a difference)
    logic [5:0]  run;			// zeros since the last coefficient (up to 62)

    // quantiser pipeline: q0 issue (zigzag + buffer read), q1 regs, q2 DSP, q3 result
    // zz = natural-order position of zigzag index qk; [5:3] = row v, [2:0] = column u.
    logic [5:0]  zz;
    assign zz = zigzag(qk[5:0]);
    logic signed [11:0] f_rd;
    assign f_rd = zz[5] ? cb_hi[{cbr, zz[4:3], zz[2:0]}] : cb_lo[{cbr, zz[4:3], zz[2:0]}];

    logic        qv1, qv2, qv3;
    logic [5:0]  qi1, qi2, qi3;
    logic        qn1, qn2, qn3;		// negative
    logic [10:0] qa1;				// |F|
    logic [15:0] qr1;
    (* use_dsp = "yes" *) logic [26:0] qp2;
    logic [10:0] qm3;

    always_ff @(posedge i_clk) begin
        qv1 <= (est == E_Q) && !qk[6];
        qi1 <= qk[5:0];
        qn1 <= f_rd[11];
        qa1 <= f_rd[11] ? 11'(-f_rd) : 11'(f_rd);
        qr1 <= qtab[{e_comp != 2'd0, qk[5:0]}];

        qv2 <= qv1; qi2 <= qi1; qn2 <= qn1;
        qp2 <= 27'(qa1) * 27'(qr1);

        qv3 <= qv2; qi3 <= qi2; qn3 <= qn2;
        // q3: |F| * rcp / 65536, rounded; AC values are clamped to the
        // largest magnitude the Annex K tables can code (10 bits).
        begin
            logic [10:0] m;
            m = 11'((qp2 + 27'd32768) >> 16);
            if (qi2 != 6'd0 && m > 11'd1023) m = 11'd1023;
            qm3 <= m;
        end
        if (qv3)
            qbuf[qi3] <= qn3 ? -$signed({1'b0, qm3}) : $signed({1'b0, qm3});
    end

    // coder: one item per step into a two-stage pipeline (e0 decide, e1 ROM)
    logic signed [11:0] cq;
    assign cq = qbuf[ek];

    function automatic logic [3:0] cat(input logic [11:0] a);	// bits of |v| (a = |v|)
        for (int i = 11; i >= 0; i--) if (a[i]) return 4'(i + 1);
        return 4'd0;
    endfunction

    // JPEG value coding: "size" s = number of bits in |v|; the s value bits
    // are v itself if positive, else v - 1 (one's complement form).
    logic signed [12:0] dc_diff;
    logic [11:0] dc_abs, ac_abs;
    logic [3:0]  dc_s, ac_s;
    assign dc_diff = 13'(cq) - 13'(pred[e_comp]);
    assign dc_abs  = dc_diff[12] ? 12'(-dc_diff) : 12'(dc_diff);
    assign dc_s    = cat(dc_abs);
    assign ac_abs  = cq[11] ? 12'(-cq) : 12'(cq);
    assign ac_s    = cat(ac_abs);

    // e1 item: Huffman code from the DC function or the AC ROM, plus value bits
    logic        e1_v, e1_dc;
    logic [15:0] e1_dccode;		// {len, code} from dc_code()
    logic [3:0]  e1_s;
    logic [10:0] e1_bits;		// value bits (low e1_s bits)
    logic [20:0] ac_rom;
    logic        e0_go;			// an item leaves e0 this clock
    logic [8:0]  e0_rom_addr;
    logic        pk_ready;		// packer takes an item this clock
    logic        e1_free;
    assign e1_free = !e1_v || pk_ready;

    jpeg_enc_ac_rom u_ac (
        .i_clk  (i_clk),
        .i_en   (e0_go),
        .i_addr (e0_rom_addr),
        .o_data (ac_rom)
    );

    // item into the packer: {code, value bits}, length
    // (the Huffman code comes first, MSB-first, followed by the value bits)
    logic [26:0] it_bits;
    logic [4:0]  it_len;
    always_comb begin
        logic [15:0] code;
        logic [4:0]  clen;
        if (e1_dc) begin code = {5'd0, e1_dccode[10:0]}; clen = e1_dccode[15:11]; end
        else       begin code = ac_rom[15:0];            clen = ac_rom[20:16]; end
        it_bits = (27'(code) << e1_s) | 27'(e1_bits);
        it_len  = clen + 5'(e1_s);
    end

    // e0: decide the next item
    //   ek = 0:            DC difference
    //   non-zero AC:       {run, size} symbol, preceded by one ZRL (F0 = 16
    //                      zeros) per 16 zeros of run
    //   ek = 63 and zero:  EOB (00); trailing zeros are not coded
    logic        e0_item;		// there is an item to emit at ek this clock
    logic        e0_dc;
    logic [7:0]  e0_sym;
    logic [3:0]  e0_s;
    logic [11:0] e0_val;
    always_comb begin
        e0_item = 1'b0;
        e0_dc   = 1'b0;
        e0_sym  = 8'h00;
        e0_s    = 4'd0;
        e0_val  = '0;
        if (est == E_ENC) begin
            if (ek == 6'd0) begin
                e0_item = 1'b1;
                e0_dc   = 1'b1;
                e0_s    = dc_s;
                e0_val  = dc_diff[12] ? 12'(dc_diff - 13'sd1) : 12'(dc_diff);
            end
            else if (cq != 0) begin
                e0_item = 1'b1;
                if (run >= 6'd16) e0_sym = 8'hF0;			// ZRL first
                else begin
                    e0_sym = {run[3:0], ac_s};
                    e0_s   = ac_s;
                    e0_val = cq[11] ? 12'(cq - 12'sd1) : 12'(cq);
                end
            end
            else if (ek == 6'd63) begin
                e0_item = 1'b1;								// EOB
                e0_sym  = 8'h00;
            end
        end
    end
    assign e0_go       = e0_item && e1_free;
    assign e0_rom_addr = {e_comp != 2'd0, e0_sym};

    // packer state (declared here, used below)
    logic        pk_flush_req, pk_flush_done;

    always_ff @(posedge i_clk) begin
        cb_release    <= 1'b0;
        pk_flush_req  <= 1'b0;
        if (i_rst || abort) begin
            est    <= E_IDLE;
            cbr    <= 1'b0;
            qk     <= '0;
            ek     <= '0;
            run    <= '0;
            e1_v   <= 1'b0;
            e_first <= 1'b0;
            e_last  <= 1'b0;
            e_bad   <= 1'b0;
            e_comp  <= '0;
            pred[0] <= '0; pred[1] <= '0; pred[2] <= '0;
        end
        else begin
            if (pk_ready) e1_v <= 1'b0;
            // e1: hold the item while the AC ROM read completes.
            if (e0_go) begin
                e1_v      <= 1'b1;
                e1_dc     <= e0_dc;
                e1_dccode <= dc_code({e_comp != 2'd0, 4'(e0_s)});
                e1_s      <= e0_s;
                e1_bits   <= e0_val[10:0] & 11'((12'd1 << e0_s) - 12'd1);
            end

            case (est)
                E_IDLE: if (cb_full[cbr]) begin
                    e_comp  <= cbr ? cb_comp1 : cb_comp0;
                    e_first <= cb_firstf[cbr];
                    e_last  <= cb_lastf[cbr];
                    e_bad   <= cb_badf[cbr];
                    if (cb_firstf[cbr]) begin pred[0] <= '0; pred[1] <= '0; pred[2] <= '0; end
                    qk  <= '0;
                    est <= E_Q;
                end
                E_Q: begin
                    qk <= qk + 7'd1;
                    if (qk == 7'd63) est <= E_QW;
                end
                E_QW: if (!qv1 && !qv2 && !qv3) begin	// qbuf complete: release the coefficients
                    cb_release <= 1'b1;
                    ek  <= '0;
                    run <= '0;
                    est <= E_ENC;
                end
                E_ENC: begin
                    if (ek == 6'd0) begin
                        if (e0_go) begin
                            pred[e_comp] <= cq;
                            ek <= 6'd1;
                        end
                    end
                    else if (cq == 0) begin
                        run <= run + 6'd1;
                        if (ek != 6'd63) ek <= ek + 6'd1;
                        else if (e0_go) est <= E_FLUSH;		// EOB issued
                    end
                    else if (e0_go) begin
                        if (run >= 6'd16) run <= run - 6'd16;	// ZRL issued, same coefficient again
                        else begin
                            run <= '0;
                            if (ek != 6'd63) ek <= ek + 6'd1;
                            else est <= E_FLUSH;
                        end
                    end
                end
                E_FLUSH: begin
                    // block done: the frame's last block flushes the packer
                    if (!e1_v) begin
                        if (e_last) begin
                            pk_flush_req <= 1'b1;
                            est <= E_DONE;
                        end
                        else begin
                            cbr <= !cbr;
                            est <= E_IDLE;
                        end
                    end
                end
                E_DONE: if (pk_flush_done) begin
                    cbr <= !cbr;
                    est <= E_IDLE;
                end
                default: est <= E_IDLE;
            endcase
        end
    end

    //==========================================================================
    // 4. Bit packer, byte stuffing, word assembly, output FIFO
    //==========================================================================
    // pk_acc holds pending bits, newest at the bottom; bytes leave from the
    // top (bits [pk_n-1 : pk_n-8]).
    logic [34:0] pk_acc;
    logic [5:0]  pk_n;			// bits in pk_acc
    logic        pk_stuff;		// a 00 must follow the FF just sent
    logic        pk_flushing;
    logic [7:0]  pk_byte;
    logic        pk_byte_v;
    logic [31:0] wd;
    logic [1:0]  wd_n;
    logic        f_wr;
    logic [31:0] f_din;
    logic        f_full, f_empty;
    logic [23:0] fr_len;		// bytes of this frame so far
    logic        fr_ovf;
    logic        fr_bad_any;
    logic [21:0] fr_words;		// words of this frame written into the FIFO
    logic [1:0]  fin;			// frame end: reported 2 clocks later, once its last writes are in
    logic        fin_bad;		// ... and it was cut short

    // Accept a new item only when fewer than 8 bits wait and no stuffing
    // byte is pending (an item is at most 27 bits, so 35 bits always fit).
    assign pk_ready = e1_v && (pk_n < 6'd8) && !pk_stuff && !pk_flushing;

    always_ff @(posedge i_clk) begin
        pk_byte_v     <= 1'b0;
        pk_flush_done <= 1'b0;
        f_wr          <= 1'b0;
        o_done        <= 1'b0;
        if (i_rst) begin
            pk_acc <= '0; pk_n <= '0; pk_stuff <= 1'b0; pk_flushing <= 1'b0;
            wd <= '0; wd_n <= '0; fr_len <= '0; fr_ovf <= 1'b0; fr_bad_any <= 1'b0;
            o_bad <= 1'b0; o_len <= '0;
            fin <= '0; fin_bad <= 1'b0;
        end
        else if (abort) begin
            // drop the rest of the frame: report what was pushed (whole words)
            pk_acc <= '0; pk_n <= '0; pk_stuff <= 1'b0; pk_flushing <= 1'b0;
            if (wd_n != 2'd0) begin
                f_wr  <= !f_full;
                f_din <= wd;
            end
            wd_n    <= '0;
            fin     <= 2'd2;
            fin_bad <= 1'b1;
        end
        else begin
            // one byte out per clock
            if (pk_stuff) begin
                pk_byte_v <= 1'b1;
                pk_byte   <= 8'h00;
                pk_stuff  <= 1'b0;
            end
            else if (pk_n >= 6'd8) begin
                logic [7:0] b;
                b = 8'(pk_acc >> (pk_n - 6'd8));
                pk_byte_v <= 1'b1;
                pk_byte   <= b;
                pk_n      <= pk_n - 6'd8;
                pk_stuff  <= (b == 8'hFF);
            end
            else if (pk_ready) begin
                pk_acc <= (pk_acc << it_len) | 35'(it_bits);
                pk_n   <= pk_n + 6'(it_len);
            end
            else if (pk_flushing && !pk_byte_v) begin
                // pad the last byte with 1 bits, then end the frame
                if (pk_n != 6'd0) begin
                    pk_acc <= (pk_acc << (6'd8 - pk_n)) | 35'((8'hFF >> pk_n));
                    pk_n   <= 6'd8;
                end
                else begin
                    pk_flushing <= 1'b0;
                    // last partial word
                    if (wd_n != 2'd0) begin
                        f_wr  <= 1'b1;
                        f_din <= wd;
                        wd_n  <= '0;
                    end
                    fin           <= 2'd2;
                    fin_bad       <= 1'b0;
                    pk_flush_done <= 1'b1;
                end
            end
            // Report the frame.  A bad one's length is the words really
            // written (an overflow drops words, a cut-short frame stops early),
            // so software reading o_len / 4 words stays in step with the FIFO.
            if (fin != 2'd0) begin
                fin <= fin - 2'd1;
                if (fin == 2'd1) begin
                    o_done     <= 1'b1;
                    o_bad      <= fin_bad || fr_ovf || fr_bad_any;
                    o_len      <= (fin_bad || fr_ovf || fr_bad_any) ? {fr_words, 2'b00} : fr_len;
                    fr_len     <= '0;
                    fr_ovf     <= 1'b0;
                    fr_bad_any <= 1'b0;
                end
            end
            if (pk_flush_req) pk_flushing <= 1'b1;
            if (est == E_IDLE && cb_full[cbr] && cb_badf[cbr]) fr_bad_any <= 1'b1;

            // bytes -> words, first byte in [7:0]
            if (pk_byte_v) begin
                fr_len <= fr_len + 24'd1;
                wd[8 * wd_n +: 8] <= pk_byte;
                wd_n <= wd_n + 2'd1;
                if (wd_n == 2'd3) begin
                    f_wr  <= 1'b1;
                    f_din <= {pk_byte, wd[23:0]};
                end
            end
            if (f_wr && f_full) fr_ovf <= 1'b1;
        end
    end

    logic [31:0]     f_dout;
    logic [OUT_LG:0] f_level;
    logic            of_rd, f_fetch;

    lcd_fifo #(
        .W  (32),
        .LG (OUT_LG)
    ) u_out (
        .i_clk   (i_clk),
        .i_rst   (i_rst),
        .i_clr   (1'b0),
        .i_wr    (f_wr && !f_full),
        .i_din   (f_din),
        .i_rd    (of_rd),
        .o_dout  (f_dout),
        .o_full  (f_full),
        .o_empty (f_empty),
        .o_level (f_level)
    );

    // Words of the current frame actually written (for a bad frame's o_len).
    always_ff @(posedge i_clk) begin
        if (i_rst || (fin == 2'd1 && !abort)) fr_words <= '0;
        else if (f_wr && !f_full)            fr_words <= fr_words + 22'd1;
    end

    // first-word-fall-through stage, so a bus read returns the word at once
    assign of_rd = !f_empty && !f_fetch && (!o_rd_valid || (i_rd && o_rd_valid));
    always_ff @(posedge i_clk) begin
        if (i_rst) begin
            o_rd_valid <= 1'b0;
            f_fetch    <= 1'b0;
            o_rd_data  <= '0;
        end
        else begin
            f_fetch <= of_rd;
            if (f_fetch) begin
                o_rd_data  <= f_dout;
                o_rd_valid <= 1'b1;
            end
            else if (i_rd && o_rd_valid)
                o_rd_valid <= 1'b0;
        end
    end
    assign o_level = (OUT_LG+2)'(f_level) + (OUT_LG+2)'(o_rd_valid) + (OUT_LG+2)'(f_fetch);

    // Busy while any stage still holds part of a frame.
    assign o_busy = wr_on || enc_on || (dst != D_IDLE) || (est != E_IDLE) || pk_flushing;

endmodule: jpeg_enc
