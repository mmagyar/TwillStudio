ENTRY(_start)
SECTIONS {
  . = 0x40010000;
  .perf_interpolation ALIGN(64) : {
    __perf_interpolation_start = .;
    *(.text*render_sampler* .text*twill4neon6sample*)
    *(.perf_support)
    *libm.a:*(.text .text.*)
    *libgcc.a:*(.text .text.*)
    __perf_interpolation_end = .;
  }
  .perf_mix ALIGN(64) : {
    __perf_mix_start = .;
    *(.perf_mix .text*twill4neon3pan* .text*twill4neon5Mixer*)
    __perf_mix_end = .;
  }
  .text : { *(.text.start) *(.text .text.*) }
  .rodata : { *(.rodata .rodata.*) }
  .data : { *(.data .data.*) }
  .guarded ALIGN(256) : {
    __guard_mono_low_start = .;
    . = . + 256;
    __guard_mono_low_end = .;
    KEEP(*(.guarded.mono))
    __guard_mono_high_start = .;
    . = . + 256;
    __guard_mono_high_end = .;
    KEEP(*(.guarded.stereo))
    __guard_stereo_high_start = .;
    . = . + 256;
    __guard_stereo_high_end = .;
  }
  .bss : {
    __bss_start = .;
    *(.bss .bss.*) *(COMMON)
    __bss_end = .;
  }
  . = ALIGN(16);
  . = . + 131072;
  _stack_top = .;
}
