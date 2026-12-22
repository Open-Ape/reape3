ENTRY(_start)
SECTIONS {
    .text 0 : { *(.text) }
    /DISCARD/ : { *(.MIPS.abiflags) *(.reginfo) *(.pdr) *(.gnu.attributes) }
}
