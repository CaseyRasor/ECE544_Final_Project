# Refresh only RTL/ROM file references; retain the already validated BD/IP.
set root [file normalize [file join [file dirname [info script]] ..]]
if {[info exists ::env(MBC_BOARD_REPO)]} {set_param board.repoPaths [list $::env(MBC_BOARD_REPO)]}
open_project [file join $root final_project.xpr]
add_files -norecurse [glob [file join $root Verilog-MobileNet rtl *.sv]]
add_files -norecurse [glob [file join $root Verilog-MobileNet rtl generated *.mem]]
set_property include_dirs [list [file join $root Verilog-MobileNet rtl generated]] [current_fileset]
close_project
