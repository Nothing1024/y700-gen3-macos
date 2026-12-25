/* SPDX-License-Identifier: BSD-2-Clause-Patent */
ENTRY(_stub_start)
SECTIONS {
  . = 0x0;
  .text : {
    *(.text.entry)
    *(.text*)
  }
  .rodata : {
    *(.rodata*)
  }
  . = ALIGN(8);
  .params : {
    *(.params)
  }
  .data : {
    *(.data*)
  }
  .bss : {
    *(.bss*)
    *(COMMON)
  }
  /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
