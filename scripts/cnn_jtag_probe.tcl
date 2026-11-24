# Read-only JTAG inventory; does not program the board.
open_hw_manager
connect_hw_server
puts "CNN_JTAG_TARGETS: [get_hw_targets]"
open_hw_target
puts "CNN_JTAG_DEVICES: [get_hw_devices]"
foreach dev [get_hw_devices] {puts "CNN_JTAG_PART: [get_property PART $dev]"}
close_hw_target
disconnect_hw_server
close_hw_manager
