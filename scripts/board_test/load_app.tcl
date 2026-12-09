# Load final_application over JTAG (board_test.py --load): the platform's
# bitstream, then the ELF, then run.   xsdb scripts/board_test/load_app.tcl
set root [file normalize [file join [file dirname [info script]] .. ..]]
connect
fpga -file [file join $root ddr2_final_platform hw sdt mbc_wb_nexys4DDR.bit]
after 2000
targets -set -filter {name =~ "*MicroBlaze*#0"}
rst -processor
after 500
dow [file join $root final_application build final_application.elf]
con
after 500
puts "state: [state]"
disconnect
