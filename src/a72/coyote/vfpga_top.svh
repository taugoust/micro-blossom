/**
 * MicroBlossom vFPGA for a V80 shell with the A72 and the R5 co-processor
 * provider (Coyote example 14's static/shell configuration).
 *
 *   axi_ctrl (64 KiB user window)  ->  MicroBlossom accelerator, 32-bit MMIO
 *
 * Example 14's R5 co-processor slave and host-stream loopback stay in place,
 * so the R5 provider firmware and the shell see the same vFPGA behaviour as in
 * example 14. The co-processor slave's verdict mirror, which example 14 puts
 * on axi_ctrl, is left unconnected.
 */

import lynxTypes::*;

microblossom_a72_application inst_microblossom_a72_application (
    .aclk      (aclk),
    .aresetn   (aresetn),
    .s_awaddr  (64'(axi_ctrl.awaddr)),
    .s_awvalid (axi_ctrl.awvalid),
    .s_awready (axi_ctrl.awready),
    .s_wdata   (axi_ctrl.wdata),
    .s_wstrb   (axi_ctrl.wstrb),
    .s_wvalid  (axi_ctrl.wvalid),
    .s_wready  (axi_ctrl.wready),
    .s_bresp   (axi_ctrl.bresp),
    .s_bvalid  (axi_ctrl.bvalid),
    .s_bready  (axi_ctrl.bready),
    .s_araddr  (64'(axi_ctrl.araddr)),
    .s_arvalid (axi_ctrl.arvalid),
    .s_arready (axi_ctrl.arready),
    .s_rdata   (axi_ctrl.rdata),
    .s_rresp   (axi_ctrl.rresp),
    .s_rvalid  (axi_ctrl.rvalid),
    .s_rready  (axi_ctrl.rready)
);

// host memory => vFPGA (+1 per 32-bit word) => host memory, as in example 14
perf_local inst_host_link (
    .axis_in    (axis_host_recv[0]),
    .axis_out   (axis_host_send[0]),
    .aclk       (aclk),
    .aresetn    (aresetn)
);

// R5 <-> vFPGA co-processor slave, as in example 14, with an idle control port
AXI4L verdict_ctrl (.aclk(aclk), .aresetn(aresetn));
always_comb verdict_ctrl.tie_off_m();

coprocessor_slave inst_coprocessor (
    .aclk       (aclk),
    .aresetn    (aresetn),
    .axis_recv  (axis_coprocessor_recv[0]),
    .axis_send  (axis_coprocessor_send[0]),
    .axis_mmio  (s_axi_coprocessor_mmio[0]),
    .axi_ctrl   (verdict_ctrl)
);

always_comb notify.tie_off_m();
always_comb sq_rd.tie_off_m();
always_comb sq_wr.tie_off_m();
always_comb cq_rd.tie_off_s();
always_comb cq_wr.tie_off_s();
