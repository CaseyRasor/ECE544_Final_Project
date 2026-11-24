# Final physical optimization of a fully routed, otherwise valid build.
set root [file normalize [file join [file dirname [info script]] ..]]
set out [file join $root build system]
if {[info exists ::env(MBC_BOARD_REPO)]} {set_param board.repoPaths [list $::env(MBC_BOARD_REPO)]}
open_project [file join $out cnn_system.xpr]
open_run impl_1
phys_opt_design -directive AggressiveExplore
route_design -directive Explore
report_timing_summary -file [file join $out timing_postroute_opt.rpt]
set setup [get_property SLACK [get_timing_paths -delay_type max -max_paths 1]]
set hold [get_property SLACK [get_timing_paths -delay_type min -max_paths 1]]
puts "CNN_TIMING_ACCEPTANCE setup=$setup hold=$hold"
if {$setup<0 || $hold<0} {error "Postroute optimization did not close timing"}
write_checkpoint -force [file join $out cnn_system.runs impl_1 mbc_wb_nexys4DDR_routed.dcp]
write_bitstream -force [file join $out cnn_system.runs impl_1 mbc_wb_nexys4DDR.bit]
report_utilization -file [file join $out utilization_routed.rpt]
report_timing_summary -file [file join $out timing_routed.rpt]
write_hw_platform -fixed -include_bit -force -file [file join $out cnn_system.xsa]
exec py -3.11 -I [file join $root scripts validate_cnn_build.py] $root --record $setup $hold
