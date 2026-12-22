if {$argc != 3} {
  error "usage: check_microblossom_v80_clock_config.tcl app_source ooc_top output_dir"
}
set app [file normalize [lindex $argv 0]]
set top [file normalize [lindex $argv 1]]
set out [file normalize [lindex $argv 2]]
set part xcv80-lsva4737-2MHP-e-S
set_param general.maxThreads 1
create_project -in_memory -part $part
source "$app/init_ip.tcl"
set defines [get_property verilog_define [current_fileset]]
if {[lsearch -exact $defines MICROBLOSSOM_VERSAL_HBM] < 0} {
  error "V80 application initializer did not enable MICROBLOSSOM_VERSAL_HBM"
}
set timing_xdc [file normalize "$app/microblossom_qshell_timing.xdc"]
if {[llength [get_files -quiet $timing_xdc]] != 1} {
  error "V80 application initializer did not load its timing XDC"
}
# The tiny clock-only fixture cannot contain accelerator CDC cells; remove
# the full app XDC before synthesis and separately assert the reset target.
remove_files -fileset [get_filesets constrs_1] $timing_xdc
read_verilog -sv "$app/hdl/microblossom_qshell_clock_div2.sv"
read_verilog -sv $top
synth_design -top microblossom_v80_clock_config_top -part $part -flatten_hierarchy none

set dividers [get_cells -hierarchical -filter {REF_NAME == BUFGCE_DIV}]
if {[llength $dividers] != 1} {
  error "expected exactly one divide-by-two clock primitive, got [llength $dividers]"
}
set divider [lindex $dividers 0]
set hard_sync [get_property HARDSYNC_CLR $divider]
set sim_device [get_property SIM_DEVICE $divider]
if {$hard_sync ne "TRUE" || $sim_device ne "VERSAL_HBM"} {
  error "V80 divider configuration mismatch: HARDSYNC_CLR=$hard_sync SIM_DEVICE=$sim_device"
}

set reset_clear_pins [get_pins -hierarchical -quiet -filter {
  NAME =~ */inst_microblossom*_application/inst_clock_divider/*_reset_sync_reg[*]/CLR
}]
if {[llength $reset_clear_pins] == 0} {
  error "application reset-clear XDC target did not match the intended clock-divider reset synchronizers"
}
set report [open "$out/configuration.txt" w]
puts $report "MICROBLOSSOM_V80_CLOCK_CONFIG_PASS"
puts $report "part=$part"
puts $report "divider=$divider"
puts $report "HARDSYNC_CLR=$hard_sync"
puts $report "SIM_DEVICE=$sim_device"
puts $report "matched_reset_clear_pins=[llength $reset_clear_pins]"
close $report
close_project
exit 0
