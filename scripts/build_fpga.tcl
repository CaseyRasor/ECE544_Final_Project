# vivado -mode batch -source scripts/build_fpga.tcl -tclargs <axlite2wbsp ip_repo> ?output-directory? ?board-repo?
#
# Scripted bitstream build, independent of the machine the project was made on:
#   1. copy the Vivado project (final_project.xpr + .srcs) into a scratch
#      folder under the output directory and point it at this checkout,
#      the given IP repository (axlite2wbsp) and, optionally, a board repo;
#   2. regenerate the block design and clock wizard output products;
#   3. synthesize, implement and write the bitstream;
#   4. save timing / bus-skew / utilization reports, the .bit, and an .xsa
#      hardware platform (with the bitstream) for Vitis.
# Default output: build/fpga128/impl.

# Repository root (one level above this script).
set root [file normalize [file join [file dirname [info script]] ..]]
if {[llength $argv] < 1 || ![file isdirectory [lindex $argv 0]]} {
    error "Pass the mbc_wb custom IP repository directory as the first argument"
}
set ip_repo [file normalize [lindex $argv 0]]
set out [expr {[llength $argv] > 1 ? [file normalize [lindex $argv 1]] : [file join $root build fpga128 impl]}]
file mkdir $out
set board_repo ""
if {[llength $argv] > 2} {
    set board_repo [file normalize [lindex $argv 2]]
    set_param board.repoPaths [list $board_repo]
}

# Open a clean copy so stale generated IP on the source machine cannot lock
# the block design. Keep the HDL and constraints referenced in place.
proc xml_value {value} {
    return [string map {& &amp; < &lt; > &gt; \" &quot;} $value]
}
set project [file join $out project-[pid]]
file mkdir $project
file copy [file join $root final_project.srcs] $project
set config [open [file join $root final_project.xpr] r]
set xpr [read $config]
close $config
# Rewrite the project file: project-relative source paths become absolute
# paths into this checkout, and the IP / board repository settings are
# replaced with the ones given on the command line.
set path_prefix {Path="$PPRDIR/}
set xpr [string map [list $path_prefix "Path=\"[xml_value $root]/"] $xpr]
foreach {option value} [list IPRepoPath $ip_repo BoardPartRepoPaths $board_repo] {
    set pattern [format {Name="%s" Val="[^"]*"} $option]
    if {[regexp $pattern $xpr old]} {
        set xpr [string map [list $old [format {Name="%s" Val="%s"} $option [xml_value $value]]] $xpr]
    }
}
set project_file [file join $project final_project.xpr]
set config [open $project_file w]
puts -nonewline $config $xpr
close $config
open_project $project_file
# The CNN RTL `includes its generated ROM / profile files from here.
set generated [file join $root Verilog-MobileNet rtl generated]
set_property include_dirs [list $generated] [get_filesets sources_1]
generate_target all [get_files *.bd]
generate_target all [get_files */clk_wiz_0.xci]
# Full rebuild through write_bitstream; fail loudly if it does not complete.
reset_run synth_1
launch_runs impl_1 -to_step write_bitstream -jobs 2
wait_on_run impl_1
set run [get_runs impl_1]
if {![string match "*Complete*" [get_property STATUS $run]]} {
    error "Bitstream build failed: [get_property STATUS $run]"
}
# Reports and deliverables.
open_run impl_1
report_timing_summary -file [file join $out timing_summary.rpt]
report_bus_skew -file [file join $out bus_skew.rpt]
report_utilization -file [file join $out utilization.rpt]
set bit [glob -directory [get_property DIRECTORY $run] *.bit]
file copy -force [lindex $bit 0] [file join $out mbc_wb_nexys4DDR_128.bit]
write_hw_platform -fixed -include_bit -force -file [file join $out mbc_wb_nexys4DDR_128.xsa]
