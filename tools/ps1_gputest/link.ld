ENTRY(_start)
SECTIONS { . = 0x80010000; .text : { *(.text.startup) *(.text*) } .rodata : { *(.rodata*) } .data : { *(.data*) *(.sdata*) } .bss : { *(.bss*) *(.sbss*) *(COMMON) } }
