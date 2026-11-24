# Reuse generated IP after editing RTL. Invoke once the prior run has finished.
set root [file normalize [file join [file dirname [info script]] ..]]
set out [file join $root build system]
file delete -force [file join $out timing_accepted.json]
if {[info exists ::env(MBC_BOARD_REPO)]} {set_param board.repoPaths [list $::env(MBC_BOARD_REPO)]}
exec py -3.11 -I [file join $root scripts sync_generated_ip.py] $root
open_project [file join $out cnn_system.xpr]
add_files -norecurse [glob [file join $root Verilog-MobileNet rtl *.sv]]
add_files -norecurse [glob [file join $root Verilog-MobileNet rtl generated *.mem]]
reset_run synth_1
launch_runs synth_1 -jobs 4
wait_on_run synth_1
open_run synth_1
report_utilization -file [file join $out utilization.rpt]
report_timing_summary -file [file join $out timing_synth.rpt]
write_hw_platform -fixed -force -file [file join $out cnn_synth.xsa]
launch_runs impl_1 -to_step write_bitstream -jobs 4
wait_on_run impl_1
open_run impl_1
report_utilization -file [file join $out utilization_routed.rpt]
report_timing_summary -file [file join $out timing_routed.rpt]
set setup [get_property SLACK [get_timing_paths -delay_type max -max_paths 1]]
set hold [get_property SLACK [get_timing_paths -delay_type min -max_paths 1]]
puts "CNN_TIMING_ACCEPTANCE setup=$setup hold=$hold"
if {$setup<0 || $hold<0} {error "Routed timing does not meet acceptance"}
write_hw_platform -fixed -include_bit -force -file [file join $out cnn_system.xsa]
set marker [open [file join $out timing_accepted.txt] w]
puts $marker "setup=$setup hold=$hold"
close $marker
exec py -3.11 -I [file join $root scripts validate_cnn_build.py] $root --record $setup $hold
