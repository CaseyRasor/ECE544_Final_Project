# swap_smartconnect.tcl
#
# Replaces the AXI SmartConnect (microblaze_0_axi_periph, ~15.5k LUTs) in
# mbc_wb_embsys.bd with two classic AXI Interconnects, and removes the unused
# axi_gpio_0. Every address stays the same, so software is unchanged.
#
#   periph_ic (area mode): microblaze_0/M_AXI_DP -> INTC, timers, UART,
#                          axlite2wbsp (Wishbone), MDM, quad SPI   (100 MHz)
#   mem_ic:                microblaze_0/M_AXI_IC + M_AXI_DC -> MIG
#                          (100 MHz -> MIG ui_clk, 32 -> 128 bit)
#
# Usage: open final_project.xpr in Vivado, then in the Tcl console:
#   source scripts/swap_smartconnect.tcl
# Then: Generate Output Products (or just run synthesis), implement, export
# hardware with the bitstream, and update the Vitis platform.

open_bd_design [get_files mbc_wb_embsys.bd]

# --- 1. Remove the unused GPIO (outputs not connected in the top level) ---
delete_bd_objs [get_bd_cells axi_gpio_0]
delete_bd_objs [get_bd_intf_ports {GPIO_0 GPIO2_0}]

# --- 2. Remove the SmartConnect ---
delete_bd_objs [get_bd_cells microblaze_0_axi_periph]

set clk100   [get_bd_nets microblaze_0_Clk]
set rst100   [get_bd_nets rst_Clk_100M_peripheral_aresetn]
set clkmig   [get_bd_nets mig_7series_0_ui_clk]
set rstmig   [get_bd_nets rst_mig_7series_0_81M_peripheral_aresetn]

# --- 3. Peripheral interconnect: data port -> AXI-Lite peripherals ---
set p [create_bd_cell -type ip -vlnv xilinx.com:ip:axi_interconnect:2.1 periph_ic]
set_property -dict [list CONFIG.NUM_SI {1} CONFIG.NUM_MI {7} CONFIG.STRATEGY {1}] $p

connect_bd_intf_net [get_bd_intf_pins microblaze_0/M_AXI_DP] [get_bd_intf_pins periph_ic/S00_AXI]
set slaves {
    microblaze_0_axi_intc/s_axi
    axi_timer_0/S_AXI
    axi_timer_1/S_AXI
    axi_uartlite_0/S_AXI
    axlite2wbsp_0/s_axi
    mdm_1/S_AXI
    axi_quad_spi_0/AXI_LITE
}
set i 0
foreach s $slaves {
    connect_bd_intf_net [get_bd_intf_pins [format "periph_ic/M%02d_AXI" $i]] [get_bd_intf_pins $s]
    connect_bd_net -net $clk100 [get_bd_pins [format "periph_ic/M%02d_ACLK" $i]]
    connect_bd_net -net $rst100 [get_bd_pins [format "periph_ic/M%02d_ARESETN" $i]]
    incr i
}
connect_bd_net -net $clk100 [get_bd_pins periph_ic/ACLK] [get_bd_pins periph_ic/S00_ACLK]
connect_bd_net -net $rst100 [get_bd_pins periph_ic/ARESETN] [get_bd_pins periph_ic/S00_ARESETN]

# --- 4. Memory interconnect: I/D caches -> MIG (clock + width conversion) ---
set m [create_bd_cell -type ip -vlnv xilinx.com:ip:axi_interconnect:2.1 mem_ic]
set_property -dict [list CONFIG.NUM_SI {2} CONFIG.NUM_MI {1}] $m

connect_bd_intf_net [get_bd_intf_pins microblaze_0/M_AXI_IC] [get_bd_intf_pins mem_ic/S00_AXI]
connect_bd_intf_net [get_bd_intf_pins microblaze_0/M_AXI_DC] [get_bd_intf_pins mem_ic/S01_AXI]
connect_bd_intf_net [get_bd_intf_pins mem_ic/M00_AXI]        [get_bd_intf_pins mig_7series_0/S_AXI]

connect_bd_net -net $clk100 [get_bd_pins mem_ic/ACLK] [get_bd_pins mem_ic/S00_ACLK] [get_bd_pins mem_ic/S01_ACLK]
connect_bd_net -net $rst100 [get_bd_pins mem_ic/ARESETN] [get_bd_pins mem_ic/S00_ARESETN] [get_bd_pins mem_ic/S01_ARESETN]
connect_bd_net -net $clkmig [get_bd_pins mem_ic/M00_ACLK]
connect_bd_net -net $rstmig [get_bd_pins mem_ic/M00_ARESETN]

# --- 5. Addresses: identical to the SmartConnect design ---
proc map {space seg offset range} {
    assign_bd_address -offset $offset -range $range \
        -target_address_space [get_bd_addr_spaces $space] \
        [get_bd_addr_segs $seg] -force
}
set D microblaze_0/Data
set I microblaze_0/Instruction
map $D microblaze_0_axi_intc/S_AXI/Reg   0x41200000 64K
map $D axi_timer_0/S_AXI/Reg             0x41C00000 64K
map $D axi_timer_1/S_AXI/Reg             0x41C10000 64K
map $D axi_uartlite_0/S_AXI/Reg          0x40600000 64K
map $D axlite2wbsp_0/s_axi/reg0          0x80000000 512K
map $D mdm_1/S_AXI/Reg                   0x41400000 4K
map $D axi_quad_spi_0/AXI_LITE/Reg       0x44A00000 64K
map $D mig_7series_0/memmap/memaddr      0x88000000 128M
map $I mig_7series_0/memmap/memaddr      0x88000000 128M

# --- 6. Check and save ---
validate_bd_design
save_bd_design
puts "\nSwap done. Address map:"
foreach seg [get_bd_addr_segs -of_objects [get_bd_addr_spaces {microblaze_0/Data microblaze_0/Instruction}]] {
    puts [format "  %-55s %s" $seg [get_property OFFSET $seg]]
}
