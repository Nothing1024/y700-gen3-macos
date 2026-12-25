/* SPDX-License-Identifier: BSD-2-Clause-Patent */
.section .text.entry, "ax"
.global _stub_start
_stub_start:
    /* Save ARM64 Linux boot protocol registers (x0=FDT, x1..x3=0) on local stack at _stub_start + 0xF000 */
    adr     x9, _stub_start
    add     x10, x9, #0xf000
    mov     sp, x10
    stp     x0, x1, [sp, #-64]!
    stp     x2, x3, [sp, #16]
    stp     x18, x30, [sp, #32]
    str     x9, [sp, #48]

    mov     x1, x9          /* arg2: runtime address of _stub_start */
    bl      stub_main       /* patches FDT initrd + bootargs in-place */

    ldr     x9, [sp, #48]
    adrp    x16, g_params
    add     x16, x16, :lo12:g_params
    ldr     x17, [x16, #0]  /* g_params.stock_entry_delta */
    add     x16, x9, x17

    ldp     x18, x30, [sp, #32]
    ldp     x2, x3, [sp, #16]
    ldp     x0, x1, [sp], #64
    br      x16
