`timescale 1ns / 1ps

// MicroBlossom accelerator behind a Coyote vFPGA user control window, driven
// by 32-bit MMIO (from the Versal A72 or the host). The accelerator's slow
// domain runs at half the vFPGA clock from an application-local BUFGCE_DIV.
module microblossom_a72_application (
    input  logic        aclk,
    input  logic        aresetn,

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
    input  logic        s_rready
);

logic fast_aresetn, slow_clk, slow_aresetn;

microblossom_qshell_clock_div2 inst_clock_divider (
    .aclk         (aclk),
    .aresetn      (aresetn),
    .fast_aresetn (fast_aresetn),
    .slow_clk     (slow_clk),
    .slow_aresetn (slow_aresetn)
);

logic [22:0] awaddr, araddr;
logic        awvalid, awready, wvalid, wready, bvalid, bready;
logic        arvalid, arready, rvalid, rready;
logic [31:0] wdata, rdata;
logic [3:0]  wstrb;
logic [1:0]  bresp, rresp;

microblossom_a72_vfpga_bridge inst_bridge (
    .aclk      (aclk),
    .aresetn   (fast_aresetn),
    .s_awaddr  (s_awaddr),
    .s_awvalid (s_awvalid),
    .s_awready (s_awready),
    .s_wdata   (s_wdata),
    .s_wstrb   (s_wstrb),
    .s_wvalid  (s_wvalid),
    .s_wready  (s_wready),
    .s_bresp   (s_bresp),
    .s_bvalid  (s_bvalid),
    .s_bready  (s_bready),
    .s_araddr  (s_araddr),
    .s_arvalid (s_arvalid),
    .s_arready (s_arready),
    .s_rdata   (s_rdata),
    .s_rresp   (s_rresp),
    .s_rvalid  (s_rvalid),
    .s_rready  (s_rready),
    .m_awaddr  (awaddr),
    .m_awvalid (awvalid),
    .m_awready (awready),
    .m_wdata   (wdata),
    .m_wstrb   (wstrb),
    .m_wvalid  (wvalid),
    .m_wready  (wready),
    .m_bresp   (bresp),
    .m_bvalid  (bvalid),
    .m_bready  (bready),
    .m_araddr  (araddr),
    .m_arvalid (arvalid),
    .m_arready (arready),
    .m_rdata   (rdata),
    .m_rresp   (rresp),
    .m_rvalid  (rvalid),
    .m_rready  (rready)
);

MicroBlossomBus inst_accelerator (
    .s0_awvalid (awvalid),
    .s0_awready (awready),
    .s0_awaddr  (awaddr),
    .s0_awprot  (3'b000),
    .s0_wvalid  (wvalid),
    .s0_wready  (wready),
    .s0_wdata   (wdata),
    .s0_wstrb   (wstrb),
    .s0_bvalid  (bvalid),
    .s0_bready  (bready),
    .s0_bresp   (bresp),
    .s0_arvalid (arvalid),
    .s0_arready (arready),
    .s0_araddr  (araddr),
    .s0_arprot  (3'b000),
    .s0_rvalid  (rvalid),
    .s0_rready  (rready),
    .s0_rdata   (rdata),
    .s0_rresp   (rresp),
    .slow_clk   (slow_clk),
    .slow_reset (!slow_aresetn),
    .clk        (aclk),
    .reset      (!fast_aresetn)
);

endmodule
