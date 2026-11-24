set root [file normalize [file join [file dirname [info script]] ..]]
open_checkpoint [file join $root build system cnn_system.runs impl_1 mbc_wb_nexys4DDR_placed.dcp]
report_timing -max_paths 12 -file [file join $root build system placed_paths.rpt]
