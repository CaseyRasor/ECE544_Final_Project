# Program a timing-accepted build and read the autonomous FreeRTOS regression.
# CNN_ELF and CNN_REPORT (cnn_test_report address from mb-nm) are required.
try {
    set root [file normalize [file join [file dirname [info script]] ..]]
    set elf $::env(CNN_ELF)
    set address [expr {$::env(CNN_REPORT)}]
    set bit [file join $root build system cnn_system.runs impl_1 mbc_wb_nexys4DDR.bit]
    puts [exec py -3.11 -I [file join $root scripts validate_cnn_build.py] $root]
    set transcript [open [file join $root build board_results.txt] w]
    proc report {s} {global transcript; puts $s; puts $transcript $s; flush $transcript}
    connect -url TCP:127.0.0.1:3121
    targets -set -filter {name =~ "xc7a100t"}
    fpga -file $bit
    report "CNN_FPGA_PROGRAMMED"
    after 1000
    targets -set -filter {name =~ "MicroBlaze #0"}
    rst -processor
    dow $elf
    report "CNN_FREERTOS_ELF_DOWNLOADED"
    con
    set done 0
    for {set attempt 0} {$attempt<6} {incr attempt} {
        after 5000
        stop
        set done [mrd -value [expr {$address+4}]]
        if {[expr {$done}]==1} {break}
        con
    }
    if {[expr {$done}]!=1} {error "Autonomous FreeRTOS test did not finish"}
    set fixtures [file join $root Verilog-MobileNet build fixtures]
    set f [open [file join $fixtures count.txt]]
    set count [string trim [read $f]]; close $f
    set words [mrd -value $address [expr {8+18*$count}]]
    if {[lindex $words 0]!=0x434e5433 || [lindex $words 1]!=1 || [lindex $words 6]!=0x434e4e33} {
        error "Invalid FreeRTOS report or stale symbol address: [lrange $words 0 7]"
    }
    report "CNN_BOARD_ID [format 0x%08x [lindex $words 6]]"
    report "CNN_FREERTOS_READY report=[format 0x%08x $address]"
    if {[lindex $words 2]!=0} {error "Firmware self-test failed: result=[lindex $words 2] cases=[lindex $words 5]"}
    set f [open [file join $root Verilog-MobileNet models mobilenet025-cifar4 integer constants.bin] rb]
    set expected_crc [zlib crc32 [read $f]]; close $f
    if {[lindex $words 3]!=$expected_crc} {error "ROM CRC mismatch"}
    report "CNN_BUILT_IN_MODEL_CRC32_VERIFIED bytes=219592 crc=[format 0x%08x $expected_crc]"
    if {[lindex $words 5]!=2*$count} {error "Incomplete case count"}
    foreach mode {0 1} {
        for {set frame 0} {$frame<$count} {incr frame} {
            set base [expr {8+9*($mode*$count+$frame)}]
            set row [lrange $words $base [expr {$base+8}]]
            if {[lindex $row 0]!=0 || ([lindex $row 1]&13)!=8} {error "Failed case mode=$mode frame=$frame: $row"}
            set actual {}
            foreach value [lrange $row 4 7] {
                set v [expr {$value & 255}]
                lappend actual [expr {$v>=128 ? $v-256 : $v}]
            }
            set f [open [file join $fixtures golden_${frame}.mem]]
            set raw [read $f]; close $f
            set expected {}
            foreach word [lrange [regexp -all -inline {\S+} $raw] end-3 end] {
                set v [expr 0x$word]; lappend expected [expr {$v>=128 ? $v-256 : $v}]
            }
            if {$actual ne $expected} {error "Score mismatch mode=$mode frame=$frame expected=$expected actual=$actual"}
            set winner 0
            for {set i 1} {$i<4} {incr i} {
                if {[lindex $expected $i]>[lindex $expected $winner]} {set winner $i}
            }
            if {[lindex $row 3]!=$winner || [lindex $row 2]!=17938797} {error "Class/cycle mismatch: $row"}
            set expected_irqs [expr {$mode ? $frame+1 : 0}]
            if {[lindex $row 8]!=$expected_irqs} {error "Case IRQ count mismatch: $row"}
            report "CNN_BOARD_PASS irq=$mode frame=$frame scores=$actual class=$winner cycles=[lindex $row 2]"
        }
    }
    if {[lindex $words 4]!=$count} {error "Interrupt delivery count mismatch"}
    report "CNN_BOARD_TEST_PASSED irq_count=[lindex $words 4]"
    con
    close $transcript
    disconnect
} on error {message options} {
    puts stderr "CNN_BOARD_TEST_FAILED: $message"
    puts stderr [dict get $options -errorinfo]
    if {[info exists transcript]} {
        catch {puts $transcript "CNN_BOARD_TEST_FAILED: $message"; close $transcript}
    }
    catch {disconnect}
    exit 1
}
exit 0
