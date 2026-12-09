flash_boot: sw/apps/flash_bootloader.c, the QSPI flash bootloader (standalone
domain of ddr2_final_platform, linked into local BRAM with
flash_bootloader_lscript.ld). It copies the application image (default
final_application) from flash offset 0x80_0000 into DDR2 and starts it.
Build the flash image with scripts/make_flash_mcs.tcl; see docs/flash-boot.md.
