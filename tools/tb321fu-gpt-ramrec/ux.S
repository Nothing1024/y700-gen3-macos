/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure Linux AArch64 static PID 1 shim: unlinkat("/init"), symlinkat("/system/bin/init", "/init"), execve("/system/bin/init") */
.section .text
.global _start
_start:
    /* unlinkat(AT_FDCWD=-100, "/init", 0) -> syscall 35 */
    mov     x0, #-100
    adr     x1, str_init
    mov     x2, #0
    mov     x8, #35
    svc     #0

    /* symlinkat("/system/bin/init", AT_FDCWD=-100, "/init") -> syscall 36 */
    adr     x0, str_sys_init
    mov     x1, #-100
    adr     x2, str_init
    mov     x8, #36
    svc     #0

    /* execve("/system/bin/init", argv, envp) -> syscall 221 */
    adr     x0, str_sys_init
    sub     sp, sp, #32
    str     x0, [sp, #0]
    str     xzr, [sp, #8]
    str     xzr, [sp, #16]
    mov     x1, sp          /* argv = { "/system/bin/init", NULL } */
    add     x2, sp, #16     /* envp = { NULL } */
    mov     x8, #221
    svc     #0

    /* exit_group(1) -> syscall 94 */
    mov     x0, #1
    mov     x8, #94
    svc     #0

.balign 8
str_init:     .asciz "/init"
str_sys_init: .asciz "/system/bin/init"
