ENTRY(_start)
SECTIONS {
  . = 0x40010000;
  .text : { *(.text.start) *(.text*) }
  .rodata : { *(.rodata*) }
  .perf_kernel ALIGN(64) : {
    __perf_kernel_start = .;
    KEEP(*(.perf_kernel))
    __perf_kernel_end = .;
  }
  .data : { *(.data*) }
  .bss : {
    __bss_start = .;
    *(.bss*) *(COMMON)
    __bss_end = .;
  }
  . = ALIGN(16);
  . = . + 131072;
  _stack_top = .;
}
