# Recreate a relocatable combined project; all generated files remain under build/.
set root [file normalize [file join [file dirname [info script]] ..]]
set out [file join $root build system]
set sources [file join $root build system_sources]
file mkdir $out
file delete -force [file join $out timing_accepted.json]
exec py -3.11 -I [file join $root scripts prepare_cnn_sources.py] $root
set_param board.repoPaths [list $::env(MBC_BOARD_REPO)]
create_project -force cnn_system $out -part xc7a100tcsg324-1
set_property board_part digilentinc.com:nexys-a7-100t:part0:1.2 [current_project]
set_property ip_repo_paths [list $::env(MBC_WB_IP_REPO)] [current_project]
update_ip_catalog
add_files [glob [file join $root hdl */*.sv]]
add_files [glob [file join $root hdl */*.v]]
remove_files [get_files -quiet *vga*]
remove_files [get_files -quiet *font_rom*]
add_files [file join $root hdl mbc_wb_nexys4DDR.sv]
add_files [glob [file join $root Verilog-MobileNet rtl *.sv]]
add_files [glob [file join $root Verilog-MobileNet rtl generated *.mem]]
set_property include_dirs [list [file join $root Verilog-MobileNet rtl generated]] [current_fileset]
add_files -fileset constrs_1 [file join $root constraints mbc_wb_nexys4DDR_lcd.xdc]
add_files [file join $sources sources_1 ip clk_wiz_0 clk_wiz_0.xci]
add_files [file join $sources sources_1 bd mbc_wb_embsys mbc_wb_embsys.bd]
set bd [get_files */mbc_wb_embsys.bd]
open_bd_design $bd
catch {upgrade_ip [get_ips -all]} upgrade_message
puts $upgrade_message
catch {upgrade_ip $bd} bd_upgrade_message
puts $bd_upgrade_message
set concat [get_bd_cells microblaze_0_xlconcat]
set_property CONFIG.NUM_PORTS 7 $concat
if {![llength [get_bd_ports -quiet wb_irq3]]} {
    set irq [create_bd_port -dir I -type intr wb_irq3]
    set_property CONFIG.SENSITIVITY LEVEL_HIGH $irq
    connect_bd_net $irq [get_bd_pins $concat/In6]
}
set_property CONFIG.C_KIND_OF_INTR 0xFFFFFFBC [get_bd_cells -filter {VLNV =~ "*:axi_intc:*"}]
if {[info exists ::env(CNN_CPU_128K)]} {
    assign_bd_address -force -offset 0 -range 128K -target_address_space [get_bd_addr_spaces microblaze_0/Data] [get_bd_addr_segs microblaze_0_local_memory/dlmb_bram_if_cntlr/SLMB/Mem]
    assign_bd_address -force -offset 0 -range 128K -target_address_space [get_bd_addr_spaces microblaze_0/Instruction] [get_bd_addr_segs microblaze_0_local_memory/ilmb_bram_if_cntlr/SLMB/Mem]
}
validate_bd_design
save_bd_design
generate_target all $bd
exec py -3.11 -I [file join $root scripts sync_generated_ip.py] $root
generate_target all [get_ips clk_wiz_0]
set_property synth_checkpoint_mode None $bd
set_property top mbc_wb_nexys4DDR [current_fileset]
update_compile_order -fileset sources_1
launch_runs synth_1 -jobs 4
wait_on_run synth_1
open_run synth_1
report_utilization -file [file join $out utilization.rpt]
report_timing_summary -file [file join $out timing_synth.rpt]
launch_runs impl_1 -to_step write_bitstream -jobs 4
wait_on_run impl_1
open_run impl_1
report_utilization -file [file join $out utilization_routed.rpt]
report_timing_summary -file [file join $out timing_routed.rpt]
set worst_setup [get_property SLACK [get_timing_paths -delay_type max -max_paths 1]]
set worst_hold [get_property SLACK [get_timing_paths -delay_type min -max_paths 1]]
puts "CNN_TIMING_ACCEPTANCE setup=$worst_setup hold=$worst_hold"
if {$worst_setup < 0 || $worst_hold < 0} {error "Routed timing does not meet acceptance; XSA not exported"}
write_hw_platform -fixed -include_bit -force -file [file join $out cnn_system.xsa]
set marker [open [file join $out timing_accepted.txt] w]
puts $marker "setup=$worst_setup hold=$worst_hold"
close $marker
exec py -3.11 -I [file join $root scripts validate_cnn_build.py] $root --record $worst_setup $worst_hold
