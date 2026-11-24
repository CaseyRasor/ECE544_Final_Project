# Direct MMIO verification after cnn_board_test.tcl has passed.
try {
    set root [file normalize [file join [file dirname [info script]] ..]]
    connect -url TCP:127.0.0.1:3121
    targets -set -filter {name =~ "MicroBlaze #0"}
    if {![string match "Stopped*" [state]]} {stop}
    # COMMAND at +4 is write-only; skip it to avoid setting sticky ERROR.
    set regs [list [mrd -value 0x80050000] 0]
    set regs [concat $regs [mrd -value 0x80050008 6]]
    if {[lindex $regs 0]!=0x434e4e33 || [lindex $regs 2]!=8 ||
        [lindex $regs 3]!=0 || [lindex $regs 4]!=0 || [lindex $regs 7]!=0} {
        error "Unexpected CNN control registers: $regs"
    }
    set scores {}
    foreach value [mrd -value 0x80050100 4] {
        set byte [expr {$value & 255}]
        lappend scores [expr {$byte>=128 ? $byte-256 : $byte}]
    }
    set fixtures [file join $root Verilog-MobileNet build fixtures]
    set f [open [file join $fixtures count.txt]]
    set last [expr {[string trim [read $f]]-1}]; close $f
    set f [open [file join $fixtures golden_${last}.mem]]
    set raw [read $f]; close $f
    set expected {}
    foreach word [lrange [regexp -all -inline {\S+} $raw] end-3 end] {
        set byte [expr 0x$word]
        lappend expected [expr {$byte>=128 ? $byte-256 : $byte}]
    }
    if {$scores ne $expected} {error "Direct JTAG score mismatch: $scores vs $expected"}
    set winner 0
    for {set i 1} {$i<4} {incr i} {
        if {[lindex $scores $i]>[lindex $scores $winner]} {set winner $i}
    }
    if {[lindex $regs 5]!=$winner || [lindex $regs 6]!=17938797} {
        error "Direct JTAG class/cycle mismatch: $regs"
    }
    set line [format "CNN_DIRECT_JTAG_PASS ID=0x%08x STATUS=0x%08x IRQ_ENABLE=0 IRQ_STATUS=0 CLASS=%d CYCLES=%d ERROR=0 SCORES=%s" \
        [lindex $regs 0] [lindex $regs 2] [lindex $regs 5] [lindex $regs 6] $scores]
    puts $line
    set f [open [file join $root build board_registers.txt] w]
    puts $f $line; close $f
    if {[string match "Stopped*" [state]]} {con}
    disconnect
} on error {message options} {
    puts stderr "CNN_DIRECT_JTAG_FAILED: $message"
    puts stderr [dict get $options -errorinfo]
    catch {disconnect}
    exit 1
}
exit 0
