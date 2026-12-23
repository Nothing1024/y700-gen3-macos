/* SPDX-License-Identifier: BSD-2-Clause-Patent */
ENTRY(_Head)

SECTIONS
{
  . = 0x0;
  .text : {
    KEEP(*(.text.head))
    *(.text .text.*)
  }
  .rodata : ALIGN(8) {
    *(.rodata .rodata.*)
  }
  .data : ALIGN(8) {
    *(.data .data.*)
  }
  .bss : ALIGN(8) {
    __bss_start = .;
    *(.bss .bss.* COMMON)
    . = ALIGN(8);
    __bss_end = .;
  }
  /DISCARD/ : {
    *(.comment)
    *(.note*)
    *(.eh_frame*)
  }
}
