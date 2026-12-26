#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan+UBSan test of the "sheng-peek" log line in dyld_pager_peek() (tb321fu-macos27-core.patch).

vm_fault_page() returns no top page when the page is resident in the first object itself. The log line must cope with it.
The function is new in the patch, so the test takes it from there and needs no XNU source.
"""
from __future__ import annotations

from pathlib import Path
import re
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[1]
PATCH = REPO / "patches/xnu-12377/tb321fu-macos27-core.patch"

HARNESS = r"""
#include <mach/boolean.h>
#include <mach/kern_return.h>
#include <mach/vm_prot.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#undef PAGE_SIZE
#undef PAGE_SHIFT
#undef assert
#define assert(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); return 1; } } while (0)
#define PAGE_SIZE 4096
#define PAGE_SHIFT 12
#define VM_PAGE_NULL ((vm_page_t)0)
#define VM_OBJECT_NULL ((vm_object_t)0)
#define VM_PAGE_OBJECT(p) ((p)->object)
#define VM_PAGE_GET_PHYS_PAGE(p) ((p)->phys)
#define VM_PAGE_FREE(p) ((p)->busy = false)

typedef struct vm_object { int locked, paging; bool code_signed; } *vm_object_t;
typedef struct vm_page { vm_object_t object; unsigned phys; bool busy, vmp_cs_tainted; } *vm_page_t;
typedef uint64_t vm_object_offset_t, pmap_paddr_t;
struct vm_object_fault_info { int interruptible; uint64_t lo_offset, hi_offset; };
typedef enum { VM_FAULT_SUCCESS, VM_FAULT_RETRY, VM_FAULT_INTERRUPTED, VM_FAULT_MEMORY_SHORTAGE,
    VM_FAULT_MEMORY_ERROR, VM_FAULT_SUCCESS_NO_VM_PAGE, VM_FAULT_BUSY } vm_fault_return_t;

static struct vm_object top = { .code_signed = true }, file = { .code_signed = true };
static struct vm_page page, placeholder;
static uint8_t ram[PAGE_SIZE];
static bool in_top, tainted_page;

static void vm_object_lock(vm_object_t o) { o->locked++; }
static void vm_object_unlock(vm_object_t o) { o->locked--; }
static void vm_object_paging_begin(vm_object_t o) { o->paging++; }
static void vm_object_paging_end(vm_object_t o) { o->paging--; }
static void vm_page_grab_prime(void) {}
static bool vm_page_wait(int interruptible) { (void)interruptible; return false; }
static void vm_page_wakeup_done(vm_object_t o, vm_page_t p) { (void)o; p->busy = false; }
static uintptr_t phystokv(pmap_paddr_t a) { return (uintptr_t)ram + a; }
static void vm_page_validate_cs_mapped(vm_page_t p, int size, int off, const void *v) {
    (void)size; (void)off; (void)v; p->vmp_cs_tainted = tainted_page;
}
static vm_fault_return_t vm_fault_page(vm_object_t o, vm_object_offset_t off, vm_prot_t type, int resident, int lookup,
    vm_prot_t *prot, vm_page_t *result, vm_page_t *top_page, int *fault_type, kern_return_t *error, int no_zero_fill,
    struct vm_object_fault_info *info, void *ctx) {
    (void)off; (void)type; (void)resident; (void)lookup; (void)prot; (void)fault_type; (void)error; (void)no_zero_fill; (void)info; (void)ctx;
    if (!in_top) {                          // found in the file: a busy placeholder keeps the reference on the top object
        placeholder = (struct vm_page){ .object = o, .busy = true };
        vm_object_unlock(o); vm_object_lock(&file); vm_object_paging_begin(&file);
    }
    page = (struct vm_page){ .object = in_top ? o : &file, .busy = true };
    *result = &page; *top_page = in_top ? VM_PAGE_NULL : &placeholder;
    return VM_FAULT_SUCCESS;
}
static char line[256];
#define printf(...) snprintf(line, sizeof(line), __VA_ARGS__)
#include "peek.inc"
#undef printf

int main(int argc, char **argv) {
    (void)argc;
    static uint8_t buffer[PAGE_SIZE], untouched[PAGE_SIZE];
    in_top = argv[1][0] == '1'; tainted_page = argv[2][0] == '1';
    memset(ram, 0x5a, sizeof(ram));
    struct vm_object_fault_info info = { 0 };
    const kern_return_t kr = dyld_pager_peek(&top, 0x5000, buffer, &info);
    assert(kr == (tainted_page ? KERN_CODESIGN_ERROR : KERN_SUCCESS));
    assert(!memcmp(buffer, tainted_page ? untouched : ram, PAGE_SIZE));
    assert(!top.locked && !file.locked && !top.paging && !file.paging && !page.busy && !placeholder.busy);
    char want[64];
    snprintf(want, sizeof(want), "page_obj=%p top_obj=%p\n", (void *)(in_top ? &top : &file), (void *)(in_top ? NULL : &top));
    assert(strstr(line, "sheng-peek[0]: off=0x5000 ") == line && strstr(line, want));
    return 0;
}
"""


class TestDyldPeekLog(unittest.TestCase):
    def test_log_line_without_top_page(self) -> None:
        added = "\n".join(l[1:] for l in PATCH.read_text(encoding="utf-8").splitlines() if l.startswith("+"))
        found = re.findall(r"^static kern_return_t\ndyld_pager_peek\(\n.*?^}\n", added, re.M | re.S)
        self.assertEqual(len(found), 1)
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            (work / "peek.inc").write_text(found[0], encoding="utf-8")
            (work / "peek.c").write_text(HARNESS, encoding="utf-8")
            binary = work / "peek"
            subprocess.run(["clang", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            "-fno-sanitize-recover=all", str(work / "peek.c"), "-o", str(binary)], check=True)
            for in_top in (False, True):
                for bad_signature in (False, True):
                    with self.subTest(in_top_object=in_top, bad_signature=bad_signature):
                        run = subprocess.run([str(binary), str(int(in_top)), str(int(bad_signature))], capture_output=True, text=True)
                        self.assertEqual(run.returncode, 0, (run.stdout + run.stderr)[:600])


if __name__ == "__main__":
    unittest.main()
