# make_flash_mcs.tcl - build the QSPI flash image for standalone boot.
#
#   1. Merge the bootloader ELF (sw/apps/flash_bootloader.c, built in Vitis) into
#      the implemented bitstream's local BRAM (updatemem), so the MicroBlaze runs
#      it straight after configuration.
#   2. Turn the application ELF into the bootloader's image format
#      (scripts/make_flash_app_image.py).
#   3. Write one .mcs for the 16 MB S25FL128S: the bitstream at 0x0 and the
#      application image at 0x0080_0000 (FLASH_APP_OFFSET in flash_bootloader.c).
#      An app-only .mcs is written as well, for updating just the application.
#
# Run from the project directory (C:/Users/casey/Vivado/final_project), either
#   Vivado Tcl console:  source scripts/make_flash_mcs.tcl
#   or a shell:          vivado -mode batch -source scripts/make_flash_mcs.tcl
# Optional overrides (set before sourcing, or -tclargs boot_elf app_elf):
#   flash_boot_elf  bootloader ELF   (default: flash_boot/build/flash_boot.elf)
#   flash_app_elf   application ELF  (default: final_application/build/final_application.elf)
#
# Outputs in flash/:
#   mbc_wb_nexys4DDR_boot.bit  bitstream with the bootloader in BRAM
#   app_image.bin              application image
#   flash_full.mcs             bitstream + application  -> program this
#   flash_app_only.mcs         application only (bitstream region untouched)

# The project folder is the one above this script, wherever Vivado's current
# directory is (the Tcl console starts in AppData, not in the project).
set proj_dir   [file normalize [file join [file dirname [info script]] ..]]
set impl_dir   [file join $proj_dir final_project.runs impl_1]
set bit_in     [file join $impl_dir mbc_wb_nexys4DDR.bit]
set mmi        [file join $impl_dir mbc_wb_nexys4DDR.mmi]
set proc_path  u_embsys/microblaze_0
set app_offset 0x00800000
set flash_mb   16

if {[llength $argv] >= 2} {
    set flash_boot_elf [lindex $argv 0]
    set flash_app_elf  [lindex $argv 1]
}
if {![info exists flash_boot_elf]} { set flash_boot_elf [file join $proj_dir flash_boot build flash_boot.elf] }
if {![info exists flash_app_elf]}  { set flash_app_elf  [file join $proj_dir final_application build final_application.elf] }
# Use the overrides once: a later source in the same Vivado session starts
# from the defaults again instead of reusing these paths.
set boot_elf $flash_boot_elf
set app_elf  $flash_app_elf
unset flash_boot_elf flash_app_elf

set out_dir   [file join $proj_dir flash]
set bit_boot  [file join $out_dir mbc_wb_nexys4DDR_boot.bit]
set app_bin   [file join $out_dir app_image.bin]
set mcs_full  [file join $out_dir flash_full.mcs]
set mcs_app   [file join $out_dir flash_app_only.mcs]

foreach f [list $bit_in $mmi $boot_elf $app_elf] {
    if {![file exists $f]} { error "missing input: $f" }
}
file mkdir $out_dir
# Remove old outputs, so a failed step can't leave a stale file behind that a
# later step (or the person programming the flash) would pick up.
foreach f [list $bit_boot $app_bin $mcs_full $mcs_app] { file delete -force $f }

# 1. Bootloader into the bitstream's local BRAM.
#    updatemem exits with status 0 even when it fails, so check its output file.
puts "== updatemem: $boot_elf -> $bit_boot"
catch {exec updatemem -force -meminfo $mmi -bit $bit_in -data $boot_elf \
    -proc $proc_path -out $bit_boot >@ stdout 2>@ stderr}
if {![file exists $bit_boot]} {
    error "updatemem failed (see above). If it says the ELF is mapped to 0x88000000,\
the bootloader was linked into DDR2: flash_boot must use\
sw/apps/flash_bootloader_lscript.ld (USER_LINKER_SCRIPT in flash_boot/src/UserConfig.cmake)."
}

# 2. Application image.  Python 3 from PATH ("python" on Windows, else "python3").
puts "== application image: $app_elf -> $app_bin"
set py [expr {[auto_execok python] ne "" ? "python" : "python3"}]
exec $py [file join $proj_dir scripts make_flash_app_image.py] $app_elf $app_bin \
    >@ stdout 2>@ stderr

# 3. Flash images.  The bitstream ends well before 0x80_0000 (about 3.8 MB
#    uncompressed); write_cfgmem reports an overlap if that ever changes.
puts "== write_cfgmem: $mcs_full"
write_cfgmem -force -format mcs -size $flash_mb -interface SPIx4 \
    -loadbit  "up 0x00000000 $bit_boot" \
    -loaddata "up $app_offset $app_bin" \
    -file $mcs_full

puts "== write_cfgmem: $mcs_app"
write_cfgmem -force -format mcs -size $flash_mb -interface SPIx4 \
    -loaddata "up $app_offset $app_bin" \
    -file $mcs_app

puts ""
puts "Done.  Program $mcs_full into the s25fl128sxxxxxx0-spi-x1_x2_x4 configuration"
puts "memory (Hardware Manager), set JP1 to QSPI and power-cycle the board."
puts "After an application-only change, programming $mcs_app is enough."
