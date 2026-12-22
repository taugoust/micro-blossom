module microblossom_v80_clock_config_top (
    input  logic aclk,
    input  logic aresetn,
    output logic fast_aresetn,
    output logic slow_clk,
    output logic slow_aresetn
);

microblossom_v80_clock_config_application_scope inst_application_scope (
    .aclk(aclk),
    .aresetn(aresetn),
    .fast_aresetn(fast_aresetn),
    .slow_clk(slow_clk),
    .slow_aresetn(slow_aresetn)
);

endmodule

module microblossom_v80_clock_config_application_scope (
    input  logic aclk,
    input  logic aresetn,
    output logic fast_aresetn,
    output logic slow_clk,
    output logic slow_aresetn
);

microblossom_v80_clock_config_application_context inst_microblossom_qshell_application (
    .aclk(aclk),
    .aresetn(aresetn),
    .fast_aresetn(fast_aresetn),
    .slow_clk(slow_clk),
    .slow_aresetn(slow_aresetn)
);

endmodule

module microblossom_v80_clock_config_application_context (
    input  logic aclk,
    input  logic aresetn,
    output logic fast_aresetn,
    output logic slow_clk,
    output logic slow_aresetn
);

microblossom_qshell_clock_div2 inst_clock_divider (
    .aclk(aclk),
    .aresetn(aresetn),
    .fast_aresetn(fast_aresetn),
    .slow_clk(slow_clk),
    .slow_aresetn(slow_aresetn)
);

endmodule
