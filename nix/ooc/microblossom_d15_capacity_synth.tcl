if {$argc != 4} {
  error "usage: microblossom_d15_capacity_synth.tcl source_dir output_dir part graph_id_hex"
}
set src [file normalize [lindex $argv 0]]
set out [file normalize [lindex $argv 1]]
set part [lindex $argv 2]
set graph_id [lindex $argv 3]
if {![regexp {^[0-9a-fA-F]{64}$} $graph_id]} {
  error "graph id must be exactly 64 hexadecimal digits"
}
set_param general.maxThreads 1
create_project -in_memory -part $part
# Reuse the actual app project initializer so V80 primitive configuration and
# CDC/reset constraints follow the application build rather than a copy here.
source "$src/init_ip.tcl"

set hdl "$src/hdl"
set original_pwd [pwd]
cd $hdl
foreach source [list \
  MicroBlossomBus.v \
  microblossom_qshell_frontend.sv \
  microblossom_qshell_core.sv \
  microblossom_qshell_clock_div2.sv \
  microblossom_qshell_envelope.sv \
  microblossom_qshell_application.sv \
  @OOC_TOP@] {
  read_verilog -sv $source
}
cd $original_pwd
synth_design -top microblossom_d15_capacity_ooc_top \
  -part $part -flatten_hierarchy none \
  -generic "GRAPH_ID=256'h$graph_id"

# The app initializer adds the actual CDC/reset XDC. This is a synthesis-
# capacity experiment only: no placement, routing, shell validation, bitstream,
# or timing acceptance occurs.
report_utilization -file "$out/utilization.rpt"
report_utilization -hierarchical -file "$out/utilization-hierarchical.rpt"
report_exceptions -file "$out/exceptions.rpt"
write_checkpoint -force "$out/application-ooc-synth.dcp"
close_project
exit 0
