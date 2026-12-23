// SPDX-License-Identifier: BSD-2-Clause-Patent
// ARM64 Linux boot protocol entry + position-independent copy-and-boot trampoline
// for TB321FU single-partition boot_b Dual-Boot Switcher.

.section .text.head, "ax"
.global _Head
_Head:
  /* Linux ARM64 Image header (64 bytes):
   * code0/code1: branch to _Entry; text_offset=0; image_size patched by packer;
   * flags=0xA (LE, 4K pages, anywhere); magic="ARM\x64". */
  b     _Entry          /* code0 */
  nop                   /* code1 */
  .quad 0               /* text_offset = 0 */
  .quad 0x10000         /* image_size (overwritten by packer to full boot_b payload) */
  .quad 0xA             /* flags: LE, 4K pages, place anywhere */
  .quad 0               /* res2 */
  .quad 0               /* res3 */
  .quad 0               /* res4 */
  .ascii "ARM\x64"      /* ARM64 magic at +56 */
  .long 0               /* res5 */

_Entry:
  /* Save ABL handoff registers: x0 = FDT PA, x1..x3 = 0 */
  mov   x19, x0
  adr   x20, _Head      /* x20 = runtime physical base address (expected 0xA8000000) */

  /* Set 16-byte aligned stack at base + 0xFC00 (grows down, ~24 KiB free above code) */
  add   x21, x20, #0xF000
  add   x21, x21, #0xC00
  mov   sp, x21

  /* Zero BSS if any (__bss_start..__bss_end are PC-relative within stub) */
  adr   x1, __bss_start
  adr   x2, __bss_end
1:
  cmp   x1, x2
  b.hs  2f
  str   xzr, [x1], #8
  b     1b
2:
  /* Call dualboot_main(uint64_t fdt_pa, uint64_t load_base) */
  mov   x0, x19
  mov   x1, x20
  bl    dualboot_main

_Halt:
  wfe
  b     _Halt

/* Pure position-independent trampoline copied to tramp_pa (> dst & src, < FDT).
 * Signature: void trampoline_copy_and_boot(uint64_t dst, uint64_t src,
 *                                          uint64_t len16, uint64_t fdt_pa)
 * Preconditions:
 *   - dst < src, both 16-byte aligned (4 KiB aligned in practice)
 *   - len16 > 0, multiple of 16 bytes
 *   - trampoline itself executes strictly above max(dst+len, src+len) */
.section .text.tramp, "ax"
.align 4
.global trampoline_copy_and_boot
.hidden trampoline_copy_and_boot
.global trampoline_copy_and_boot_end
.hidden trampoline_copy_and_boot_end
trampoline_copy_and_boot:
  mov   x19, x0         /* save dst (target kernel entry) */
  mov   x20, x2         /* save len */
  mov   x21, x3         /* save fdt_pa */

3:
  ldp   x4, x5, [x1], #16
  stp   x4, x5, [x0], #16
  subs  x2, x2, #16
  b.ne  3b

  /* Publish copied instructions across D-cache and I-cache */
  dsb   sy
  mrs   x9, ctr_el0
  ubfx  x9, x9, #16, #4
  mov   x10, #4
  lsl   x9, x10, x9     /* D-cache minimum line size in bytes */
  sub   x10, x9, #1
  bic   x8, x19, x10
  add   x7, x19, x20

4:
  dc    cvac, x8
  add   x8, x8, x9
  cmp   x8, x7
  b.lo  4b

  dsb   sy
  ic    iallu
  dsb   sy
  isb

  /* Jump to target kernel with exact Linux ARM64 boot protocol ABI */
  mov   x0, x21
  mov   x1, xzr
  mov   x2, xzr
  mov   x3, xzr
  br    x19

5:
  wfe
  b     5b
trampoline_copy_and_boot_end:
