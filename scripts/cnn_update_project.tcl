# Apply the tested BD/IP and add submodule RTL to the existing main project.
# Run after scripts/cnn_system.tcl has generated and validated the combined BD.
set root [file normalize [file join [file dirname [info script]] ..]]
exec py -3.11 -I [file join $root scripts sync_cnn_project.py] $root
set_param board.repoPaths [list $::env(MBC_BOARD_REPO)]
open_project [file join $root final_project.xpr]
set_property board_part digilentinc.com:nexys-a7-100t:part0:1.2 [current_project]
set_property ip_repo_paths [list $::env(MBC_WB_IP_REPO)] [current_project]
update_ip_catalog
add_files -norecurse [glob [file join $root Verilog-MobileNet rtl *.sv]]
add_files -norecurse [glob [file join $root Verilog-MobileNet rtl generated *.mem]]
set_property include_dirs [list [file join $root Verilog-MobileNet rtl generated]] [current_fileset]
set bd [get_files */mbc_wb_embsys.bd]
open_bd_design $bd
catch {upgrade_ip [get_ips -all]} upgrade_message
puts $upgrade_message
catch {upgrade_ip $bd} bd_upgrade_message
puts $bd_upgrade_message
validate_bd_design
save_bd_design
generate_target all $bd
close_project
