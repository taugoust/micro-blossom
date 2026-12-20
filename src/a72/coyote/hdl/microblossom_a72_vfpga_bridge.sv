`timescale 1ns / 1ps

// Coyote vFPGA user control window (AXI4-Lite, 64-bit data) to the 32-bit
// AXI4-Lite register map of a MicroBlossom accelerator.
//
// The A72 and the host reach the vFPGA through a 64 KiB user window and issue
// aligned 32-bit accesses. The accelerator decodes a 256 KiB map: registers
// and the instruction array below 0x8000, and per-context readout blocks from
// 0x20000. The window is folded onto that map:
//
//   window 0x0000..0x7fff -> accelerator 0x00000..0x07fff
//   window 0x8000..0xffff -> accelerator 0x20000..0x27fff (readout, 256 contexts)
//
// One access is in flight at a time. A write waits for both its address and
// data, takes the 32-bit lane its strobes select and sets address bit 2 to
// match it, so a narrow write is correct whatever the upstream width
// converter did with the low address bits. A read returns the 32-bit word in
// both lanes.
module microblossom_a72_vfpga_bridge #(
    parameter int WINDOW_ADDR_BITS = 16,
    parameter int ACCEL_ADDR_BITS = 23
) (
    input  logic        aclk,
    input  logic        aresetn,

    // vFPGA user control window (slave)
    input  logic [63:0] s_awaddr,
    input  logic        s_awvalid,
    output logic        s_awready,
    input  logic [63:0] s_wdata,
    input  logic [7:0]  s_wstrb,
    input  logic        s_wvalid,
    output logic        s_wready,
    output logic [1:0]  s_bresp,
    output logic        s_bvalid,
    input  logic        s_bready,
    input  logic [63:0] s_araddr,
    input  logic        s_arvalid,
    output logic        s_arready,
    output logic [63:0] s_rdata,
    output logic [1:0]  s_rresp,
    output logic        s_rvalid,
    input  logic        s_rready,

    // accelerator register map (master)
    output logic [ACCEL_ADDR_BITS-1:0] m_awaddr,
    output logic        m_awvalid,
    input  logic        m_awready,
    output logic [31:0] m_wdata,
    output logic [3:0]  m_wstrb,
    output logic        m_wvalid,
    input  logic        m_wready,
    input  logic [1:0]  m_bresp,
    input  logic        m_bvalid,
    output logic        m_bready,
    output logic [ACCEL_ADDR_BITS-1:0] m_araddr,
    output logic        m_arvalid,
    input  logic        m_arready,
    input  logic [31:0] m_rdata,
    input  logic [1:0]  m_rresp,
    input  logic        m_rvalid,
    output logic        m_rready
);

function automatic logic [ACCEL_ADDR_BITS-1:0] fold(input logic [WINDOW_ADDR_BITS-1:0] offset);
    logic [ACCEL_ADDR_BITS-1:0] address;
    address = '0;
    address[WINDOW_ADDR_BITS-2:0] = offset[WINDOW_ADDR_BITS-2:0];
    address[17] = offset[WINDOW_ADDR_BITS-1];
    return address;
endfunction

// ---------------------------------------------------------------- writes
typedef enum logic [1:0] {W_IDLE, W_ISSUE, W_RESP} write_state_t;
write_state_t write_state;
logic aw_held, w_held;
logic [WINDOW_ADDR_BITS-1:0] aw_offset;
logic [63:0] w_data;
logic [7:0] w_strb;
logic aw_done, w_done;
logic upper_lane;

assign upper_lane = |w_strb[7:4];
assign s_awready = (write_state == W_IDLE) && !aw_held;
assign s_wready  = (write_state == W_IDLE) && !w_held;

assign m_awaddr  = {fold(aw_offset)} | (upper_lane ? ACCEL_ADDR_BITS'(4) : ACCEL_ADDR_BITS'(0));
assign m_awvalid = (write_state == W_ISSUE) && !aw_done;
assign m_wdata   = upper_lane ? w_data[63:32] : w_data[31:0];
assign m_wstrb   = upper_lane ? w_strb[7:4] : w_strb[3:0];
assign m_wvalid  = (write_state == W_ISSUE) && !w_done;
assign m_bready  = (write_state == W_RESP) && !s_bvalid;

always_ff @(posedge aclk) begin
    if (!aresetn) begin
        write_state <= W_IDLE;
        aw_held <= 1'b0;
        w_held <= 1'b0;
        aw_done <= 1'b0;
        w_done <= 1'b0;
        s_bvalid <= 1'b0;
        s_bresp <= 2'b00;
        aw_offset <= '0;
        w_data <= '0;
        w_strb <= '0;
    end else begin
        case (write_state)
            W_IDLE: begin
                if (s_awvalid && s_awready) begin
                    aw_held <= 1'b1;
                    aw_offset <= {s_awaddr[WINDOW_ADDR_BITS-1:3], 3'b000};
                end
                if (s_wvalid && s_wready) begin
                    w_held <= 1'b1;
                    w_data <= s_wdata;
                    w_strb <= s_wstrb;
                end
                if ((aw_held || (s_awvalid && s_awready)) && (w_held || (s_wvalid && s_wready))) begin
                    write_state <= W_ISSUE;
                    aw_done <= 1'b0;
                    w_done <= 1'b0;
                end
            end
            W_ISSUE: begin
                if (m_awvalid && m_awready) aw_done <= 1'b1;
                if (m_wvalid && m_wready) w_done <= 1'b1;
                if ((aw_done || m_awready) && (w_done || m_wready)) write_state <= W_RESP;
            end
            W_RESP: begin
                if (m_bvalid && m_bready) begin
                    s_bvalid <= 1'b1;
                    s_bresp <= m_bresp;
                end
                if (s_bvalid && s_bready) begin
                    s_bvalid <= 1'b0;
                    aw_held <= 1'b0;
                    w_held <= 1'b0;
                    write_state <= W_IDLE;
                end
            end
            default: write_state <= W_IDLE;
        endcase
    end
end

// ----------------------------------------------------------------- reads
typedef enum logic [1:0] {R_IDLE, R_ISSUE, R_WAIT, R_RESP} read_state_t;
read_state_t read_state;
logic [WINDOW_ADDR_BITS-1:0] ar_offset;

assign s_arready = (read_state == R_IDLE);
assign m_araddr  = fold(ar_offset);
assign m_arvalid = (read_state == R_ISSUE);
assign m_rready  = (read_state == R_WAIT);
assign s_rvalid  = (read_state == R_RESP);

always_ff @(posedge aclk) begin
    if (!aresetn) begin
        read_state <= R_IDLE;
        ar_offset <= '0;
        s_rdata <= '0;
        s_rresp <= 2'b00;
    end else begin
        case (read_state)
            R_IDLE: if (s_arvalid) begin
                ar_offset <= {s_araddr[WINDOW_ADDR_BITS-1:2], 2'b00};
                read_state <= R_ISSUE;
            end
            R_ISSUE: if (m_arready) read_state <= R_WAIT;
            R_WAIT: if (m_rvalid) begin
                s_rdata <= {m_rdata, m_rdata};
                s_rresp <= m_rresp;
                read_state <= R_RESP;
            end
            R_RESP: if (s_rready) read_state <= R_IDLE;
            default: read_state <= R_IDLE;
        endcase
    end
end

endmodule
