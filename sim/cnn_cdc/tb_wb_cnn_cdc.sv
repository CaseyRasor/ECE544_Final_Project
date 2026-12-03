`timescale 1ns/1ps
/**
 * @file	tb_wb_cnn_cdc.sv
 * @brief	wb_cnn through wb_cnn_cdc: 100 MHz bus, unrelated 150 MHz CNN clock
 *
 * Uses the CNN fixtures in Verilog-MobileNet/build/fixtures (made by
 * tools/compile_hardware.py, as for the CNN's own testbench).
 *  1. ID, ROM write protection, readback of the first 4,096 ROM words
 *  2. frame 0: image over Wishbone (as wb_mux presents it: one-clock STB,
 *     CYC held to ACK); BUSY protection while running
 *  3. frame 1: image through the stream port, in back-to-back word pairs
 *     (exercises the 2-entry crossing queue)
 *  every tensor byte is checked against TFLite, then scores, IRQ and W1C.
 */
module tb_wb_cnn_cdc;
    reg clk=0, cclk=0, reset=1;
    reg cyc=0, stb=0, we=0;
    reg [31:0] addr=0, data=0;
    reg [3:0] sel=4'hf;
    reg px_we=0;
    reg [31:0] px_word=0;
    wire ack, irq;
    wire [31:0] rd;
    always #5 clk=~clk;			// 100 MHz
    initial begin #1.7; forever #3.334 cclk=~cclk; end	// ~150 MHz, offset phase

    wb_cnn_cdc dut(.i_clk(clk),.i_reset(reset),.i_cnn_clk(cclk),
        .i_wb_cyc(cyc),.i_wb_stb(stb),.i_wb_we(we),.i_wb_addr(addr),.i_wb_data(data),.i_wb_sel(sel),
        .o_wb_ack(ack),.o_wb_data(rd),.o_irq(irq),.i_px_we(px_we),.i_px_word(px_word));

    localparam string FIX = "../../Verilog-MobileNet/build/fixtures/";
    reg [31:0] constants [0:54897];
    reg [31:0] image [0:12287];
    reg [7:0] golden [0:461059];
    reg [7:0] expect_scores [0:3];
    integer checked=0, frame=0, accesses=0, cycles_total=0;
    string path;
    reg [31:0] q;

    task automatic transfer(input bit write_en, input [31:0] a, d, output [31:0] r);
        integer timeout;
        begin
            @(negedge clk); cyc=1; stb=1; we=write_en; addr=32'h80050000+a; data=d;
            @(negedge clk); stb=0; timeout=0;
            while(!ack) begin
                @(negedge clk); timeout=timeout+1;
                if(timeout>40) $fatal(1,"Wishbone timeout %h",a);
            end
            r=rd; cycles_total=cycles_total+timeout+1; accesses=accesses+1;
            cyc=0; we=0;
        end
    endtask
    task automatic wr(input [31:0] a, d);
        reg [31:0] unused;
        transfer(1,a,d,unused);
    endtask

    always @(posedge cclk) if(dut.u_cnn.core.trace_valid) begin
        for(integer b=0;b<dut.u_cnn.core.trace_bytes;b=b+1) begin
            if(dut.u_cnn.core.trace_data[b*8 +: 8] !== golden[checked])
                $fatal(1,"frame=%0d layer=%0d addr=%0d expected=%h actual=%h",
                    frame,dut.u_cnn.core.trace_layer,dut.u_cnn.core.trace_addr+b,
                    golden[checked],dut.u_cnn.core.trace_data[b*8 +: 8]);
            checked=checked+1;
        end
    end

    initial begin
        $readmemh({FIX,"constants.mem"},constants);
        repeat(10) @(negedge clk); reset=0;
        repeat(10) @(negedge clk);
        transfer(0,0,0,q); if(q!==32'h434e4e34) $fatal(1,"ID %h",q);
        wr(48,0); wr(52,0); transfer(0,28,0,q); if(q!=7) $fatal(1,"ROM write protection %0d",q); wr(16,3);
        wr(48,0);
        for(integer i=0;i<4096;i=i+1) begin
            transfer(0,52,0,q); if(q!==constants[i]) $fatal(1,"ROM readback %0d %h",i,q);
        end
        $display("ROM readback ok: average %0d bus clocks per access",cycles_total/accesses);
        wr(12,3);
        for(frame=0;frame<2;frame=frame+1) begin
            $readmemh({FIX,$sformatf("image_%0d.mem",frame)},image);
            $readmemh({FIX,$sformatf("golden_%0d.mem",frame)},golden);
            $readmemh({FIX,$sformatf("scores_%0d.mem",frame)},expect_scores);
            checked=0;
            if(frame==0) for(integer i=0;i<12288;i=i+1) wr(4096+i*4,image[i]);
            else begin
                for(integer i=0;i<12288;i=i+2) begin
                    @(negedge clk); px_we=1; px_word=image[i];
                    @(negedge clk); px_word=image[i+1];
                    @(negedge clk); px_we=0;
                    repeat(30) @(negedge clk);
                end
                repeat(20) @(negedge clk);
            end
            wr(4,1);
            if(frame==0) begin
                wr(4096,0); transfer(0,28,0,q); if(q!=3) $fatal(1,"busy write %0d",q);
                wr(16,2);
            end
            fork
                begin wait(irq); end
                begin #20ms; $fatal(1,"no IRQ"); end
            join_any
            disable fork;
            transfer(0,8,0,q); if(q[2:0]!==2) $fatal(1,"completion status %h",q);
            for(integer i=0;i<4;i=i+1) begin
                transfer(0,256+i*4,0,q);
                if($signed(q)!=$signed(expect_scores[i])) $fatal(1,"frame %0d score %0d",frame,i);
            end
            transfer(0,24,0,q);
            if(checked != 461060) $fatal(1,"traced %0d bytes, expected 461060",checked);
            $display("FRAME %0d PASS: %0d tensor bytes match, %0d CNN cycles",frame,checked,q);
            wr(16,3);
            repeat(4) @(negedge clk);
            if(irq) $fatal(1,"IRQ still set after W1C");
        end
        $display("*** TEST PASSED ***"); $finish;
    end
    initial begin #100ms; $fatal(1,"global timeout"); end
endmodule
