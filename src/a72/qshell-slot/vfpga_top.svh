/**
 * MicroBlossom in a QShell slot of a V80 shell with the A72.
 *
 *   axi_ctrl (the slot's 64 KiB user window)  ->  MicroBlossom accelerator,
 *                                                  32-bit MMIO from the A72
 *
 * The A72 runs the primal phase and drives the accelerator through the slot's
 * user window (A72 0x4_0010_0000 + 0x40000 * slot + 0x20000). The slot takes
 * part in no QShell record route: host-stream input is accepted and dropped,
 * so the slot never back-pressures the QShell service, and it sends nothing.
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

for (genvar strm = 0; strm < N_STRM_AXI; strm++) begin : gen_host_streams
    always_comb begin
        axis_host_recv[strm].tready = 1'b1;
        axis_host_send[strm].tie_off_m();
    end
end

always_comb notify.tie_off_m();
always_comb sq_rd.tie_off_m();
always_comb sq_wr.tie_off_m();
always_comb cq_rd.tie_off_s();
always_comb cq_wr.tie_off_s();
