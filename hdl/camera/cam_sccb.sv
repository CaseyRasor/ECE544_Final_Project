/**
 * @file	cam_sccb.sv
 * @brief	SCCB (camera I2C) master for 16-bit register addresses (OV5640)
 *
 * @date	03-Dec-2026
 * @version	1.0
 *
 * @detail
 * One register access per command, as in the OmniVision SCCB specification
 * and Waveshare's driver:
 *
 *   write: START  ID  REG[15:8]  REG[7:0]  DATA  STOP          (3-phase write, 16-bit address)
 *   read:  START  ID  REG[15:8]  REG[7:0]  STOP                 (2-phase write)
 *          START  ID|1  read DATA, master NACK  STOP            (2-phase read)
 *
 * ID is the 8-bit write address (0x78 for the OV5640).  The ninth bit of
 * every byte the master sends is the slave's ACK; a 1 there sets o_nack (the
 * transfer still completes).  SCCB allows the master to ignore it, but it is
 * the quickest way to see a missing or unpowered camera.
 *
 * Both lines are open drain: o_scl_low / o_sda_low = 1 pulls the line low,
 * 0 releases it to the pull-up (4.7k on the Waveshare board).  Each bit takes
 * four quarter periods of i_qdiv+1 clocks:  SCL = 100 MHz / (4 * (i_qdiv+1)).
 * i_qdiv = 249 gives 100 kHz (the OV5640 allows up to 400 kHz).
 */
 // SPDX-License-Identifier: MIT

`default_nettype none

module cam_sccb (
    input  wire logic        i_clk,
    input  wire logic        i_rst,

    input  wire logic [15:0] i_qdiv,		// quarter bit = i_qdiv+1 clocks
    input  wire logic [7:0]  i_id,		// 8-bit write address (0x78)

    input  wire logic        i_start,		// one cycle: start a command (ignored while busy)
    input  wire logic        i_read,		// 1: read, 0: write
    input  wire logic [15:0] i_reg,
    input  wire logic [7:0]  i_wdata,

    output logic             o_busy,
    output logic             o_nack,		// a byte was not acknowledged (last command)
    output logic [7:0]       o_rdata,		// data from the last read

    // open-drain pins
    output logic             o_scl_low,
    output logic             o_sda_low,
    input  wire logic        i_sda		// SDA pin (asynchronous)
);

    // SDA synchronizer
    (* ASYNC_REG = "TRUE" *) logic [1:0] sda_s;
    always_ff @(posedge i_clk) sda_s <= {sda_s[0], i_sda};

    // quarter-period tick
    logic [15:0] qcnt;
    logic        qtick;
    assign qtick = (qcnt == i_qdiv);

    typedef enum logic [2:0] {
        S_IDLE,
        S_START,	// SDA falls while SCL is high
        S_BIT,		// one of 9 bits of a byte
        S_STOP,		// SDA rises while SCL is high
        S_GAP		// bus idle between the two halves of a read
    } state_t;
    state_t state;

    logic [1:0] q;		// quarter within the current step
    logic [3:0] bitn;		// 0..8 (8 = ACK bit)
    logic [2:0] bidx;		// byte index within the current half
    logic [2:0] nbytes;		// bytes in the current half
    logic       half2;		// in the read half of a read
    logic       rd_cmd;		// the command is a read
    logic [7:0] tx;		// byte being sent, MSB first (shifted left per bit)
    logic [7:0] rx;		// byte being received, MSB first
    // command latched at i_start (inputs may change while busy)
    logic [15:0] reg_a;
    logic [7:0]  wdata;
    logic [7:0]  id;

    // the byte for index bidx of the current half
    function automatic logic [7:0] byte_at(input logic [2:0] k);
        if (half2) return id | 8'h01;
        case (k)
            3'd0:    return id;
            3'd1:    return reg_a[15:8];
            3'd2:    return reg_a[7:0];
            default: return wdata;
        endcase
    endfunction

    // in the read half, byte 1 is the data byte read from the slave
    logic reading;
    assign reading = half2 && (bidx == 3'd1);

    always_ff @(posedge i_clk) begin
        if (i_rst) begin
            state     <= S_IDLE;
            qcnt      <= '0;
            q         <= '0;
            o_scl_low <= 1'b0;
            o_sda_low <= 1'b0;
            o_busy    <= 1'b0;
            o_nack    <= 1'b0;
            o_rdata   <= '0;
            half2     <= 1'b0;
            bitn      <= '0;
            bidx      <= '0;
            nbytes    <= '0;
            rd_cmd    <= 1'b0;
            tx        <= '0;
            rx        <= '0;
            reg_a     <= '0;
            wdata     <= '0;
            id        <= '0;
        end
        else begin
            // Quarter-bit timer: runs only while a command is in progress.
            if (state == S_IDLE) qcnt <= '0;
            else                 qcnt <= qtick ? 16'd0 : qcnt + 16'd1;

            case (state)
                S_IDLE: begin
                    o_scl_low <= 1'b0;
                    o_sda_low <= 1'b0;
                    if (i_start) begin
                        o_busy <= 1'b1;
                        o_nack <= 1'b0;
                        rd_cmd <= i_read;
                        reg_a  <= i_reg;
                        wdata  <= i_wdata;
                        id     <= i_id;
                        half2  <= 1'b0;
                        // write: ID, REG hi, REG lo, DATA; read (first half):
                        // ID, REG hi, REG lo
                        nbytes <= i_read ? 3'd3 : 3'd4;
                        q      <= '0;
                        state  <= S_START;
                    end
                    else begin
                        o_busy <= 1'b0;
                    end
                end

                // q0: both released; q1: SDA low (SCL high); q2: hold; q3: SCL low
                S_START: if (qtick) begin
                    q <= q + 2'd1;
                    case (q)
                        2'd0: begin o_scl_low <= 1'b0; o_sda_low <= 1'b0; end
                        2'd1: o_sda_low <= 1'b1;
                        2'd2: ;
                        default: begin
                            o_scl_low <= 1'b1;
                            bidx  <= '0;
                            bitn  <= '0;
                            tx    <= byte_at(3'd0);
                            state <= S_BIT;
                        end
                    endcase
                end

                // q0: SCL low, set SDA; q1: SCL high; q2: sample; q3: SCL low
                S_BIT: if (qtick) begin
                    q <= q + 2'd1;
                    case (q)
                        2'd0: begin
                            o_scl_low <= 1'b1;
                            // released in the ACK slot (the slave ACKs a write; the
                            // master NACKs the read byte) and while the slave sends
                            if (bitn == 4'd8 || reading)
                                o_sda_low <= 1'b0;
                            else
                                o_sda_low <= !tx[7];
                        end
                        2'd1: o_scl_low <= 1'b0;
                        2'd2: begin
                            if (bitn == 4'd8) begin
                                if (!reading && sda_s[1]) o_nack <= 1'b1;
                            end
                            else if (reading) begin
                                rx <= {rx[6:0], sda_s[1]};
                            end
                        end
                        default: begin
                            o_scl_low <= 1'b1;
                            // After bit 7 comes the ACK slot (bitn 8); after
                            // the ACK, move to the next byte or STOP.
                            if (bitn != 4'd8) begin
                                tx   <= {tx[6:0], 1'b0};
                                bitn <= bitn + 4'd1;
                            end
                            else begin
                                bitn <= '0;
                                if (reading) o_rdata <= rx;
                                if (bidx + 3'd1 == nbytes) begin
                                    state <= S_STOP;
                                end
                                else begin
                                    bidx <= bidx + 3'd1;
                                    tx   <= byte_at(bidx + 3'd1);
                                end
                            end
                        end
                    endcase
                end

                // q0: SCL low, SDA low; q1: SCL high; q2: SDA high; q3: idle
                S_STOP: if (qtick) begin
                    q <= q + 2'd1;
                    case (q)
                        2'd0: begin o_scl_low <= 1'b1; o_sda_low <= 1'b1; end
                        2'd1: o_scl_low <= 1'b0;
                        2'd2: o_sda_low <= 1'b0;
                        default: begin
                            if (rd_cmd && !half2) state <= S_GAP;
                            else                  state <= S_IDLE;
                        end
                    endcase
                end

                // one bit time of idle bus, then START the read half
                S_GAP: if (qtick) begin
                    q <= q + 2'd1;
                    if (q == 2'd3) begin
                        half2  <= 1'b1;
                        nbytes <= 3'd2;	// ID|1, then the data byte
                        state  <= S_START;
                    end
                end

                default: state <= S_IDLE;
            endcase
        end
    end

endmodule: cam_sccb

`default_nettype wire
