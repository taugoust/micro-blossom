`timescale 1ns / 1ps

// The vFPGA bridge against a 32-bit register memory: narrow writes in either
// lane land at the folded accelerator address, and reads return the word in
// both lanes.
module microblossom_a72_vfpga_bridge_tb;

logic aclk = 0;
logic aresetn = 0;
always #2 aclk = ~aclk;

logic [63:0] s_awaddr, s_wdata, s_araddr, s_rdata;
logic [7:0]  s_wstrb;
logic s_awvalid, s_awready, s_wvalid, s_wready, s_bvalid, s_bready;
logic s_arvalid, s_arready, s_rvalid, s_rready;
logic [1:0] s_bresp, s_rresp;

logic [22:0] m_awaddr, m_araddr;
logic [31:0] m_wdata, m_rdata;
logic [3:0]  m_wstrb;
logic m_awvalid, m_awready, m_wvalid, m_wready, m_bvalid, m_bready;
logic m_arvalid, m_arready, m_rvalid, m_rready;

microblossom_a72_vfpga_bridge dut (.*, .m_bresp(2'b00), .m_rresp(2'b00));

// accelerator side: word memory indexed by the 23-bit byte address
logic [31:0] memory [logic [22:0]];
logic        aw_seen, w_seen;
logic [22:0] aw_address;
logic [31:0] w_word;

assign m_awready = !aw_seen;
assign m_wready  = !w_seen;
assign m_arready = !m_rvalid;

always_ff @(posedge aclk) begin
    if (!aresetn) begin
        aw_seen <= 0; w_seen <= 0; m_bvalid <= 0; m_rvalid <= 0;
    end else begin
        if (m_awvalid && m_awready) begin aw_seen <= 1; aw_address <= m_awaddr; end
        if (m_wvalid && m_wready) begin
            w_seen <= 1; w_word <= m_wdata;
            if (m_wstrb != 4'hf) $fatal(1, "narrow strobe %h", m_wstrb);
        end
        if (aw_seen && w_seen && !m_bvalid) begin
            memory[aw_address] = w_word; m_bvalid <= 1; aw_seen <= 0; w_seen <= 0;
        end
        if (m_bvalid && m_bready) m_bvalid <= 0;
        if (m_arvalid && m_arready) begin
            m_rvalid <= 1;
            m_rdata <= memory.exists(m_araddr) ? memory[m_araddr] : 32'hdead0000 | 32'(m_araddr[15:0]);
        end else if (m_rvalid && m_rready) m_rvalid <= 0;
    end
end

// Stimulus changes on the falling edge; a handshake completes on the next
// rising edge when valid and ready are both high at the falling edge.
task automatic write32(input logic [15:0] offset, input logic [31:0] value);
    logic aw_fire, w_fire;
    @(negedge aclk);
    s_awaddr = 64'(offset);
    s_wdata = offset[2] ? {value, 32'h0} : {32'h0, value};
    s_wstrb = offset[2] ? 8'hf0 : 8'h0f;
    s_awvalid = 1; s_wvalid = 1;
    while (s_awvalid || s_wvalid) begin
        aw_fire = s_awvalid && s_awready;
        w_fire = s_wvalid && s_wready;
        @(negedge aclk);
        if (aw_fire) s_awvalid = 0;
        if (w_fire) s_wvalid = 0;
    end
    s_bready = 1;
    while (!s_bvalid) @(negedge aclk);
    @(negedge aclk);
    s_bready = 0;
endtask

task automatic read32(input logic [15:0] offset, output logic [31:0] value);
    @(negedge aclk);
    s_araddr = 64'(offset);
    s_arvalid = 1;
    while (!s_arready) @(negedge aclk);
    @(negedge aclk);
    s_arvalid = 0;
    s_rready = 1;
    while (!s_rvalid) @(negedge aclk);
    value = offset[2] ? s_rdata[63:32] : s_rdata[31:0];
    if (s_rdata[63:32] != s_rdata[31:0]) $fatal(1, "lanes differ: %h", s_rdata);
    @(negedge aclk);
    s_rready = 0;
endtask

function automatic logic [22:0] folded(input logic [15:0] offset);
    return offset[15] ? 23'h20000 + 23'(offset[14:0]) : 23'(offset);
endfunction

initial begin
    logic [15:0] offsets [8] = '{16'h0000, 16'h0004, 16'h0018, 16'h2000, 16'h7ffc, 16'h8000, 16'h8024, 16'hfffc};
    logic [31:0] value;
    s_awvalid = 0; s_wvalid = 0; s_bready = 0; s_arvalid = 0; s_rready = 0;
    repeat (4) @(posedge aclk);
    aresetn = 1;
    repeat (2) @(posedge aclk);
    foreach (offsets[i]) write32(offsets[i], 32'hc0de0000 | 32'(i));
    foreach (offsets[i]) begin
        if (!memory.exists(folded(offsets[i])) || memory[folded(offsets[i])] != (32'hc0de0000 | 32'(i)))
            $fatal(1, "write to window %h did not land at %h", offsets[i], folded(offsets[i]));
        read32(offsets[i], value);
        if (value != (32'hc0de0000 | 32'(i))) $fatal(1, "read of window %h returned %h", offsets[i], value);
    end
    if (memory.num() != 8) $fatal(1, "%0d words written, expected 8", memory.num());
    $display("A72_VFPGA_BRIDGE_TB PASS words=%0d", memory.num());
    $finish;
end

endmodule
