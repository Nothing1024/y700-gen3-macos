#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan+UBSan test: a signal during a neighbour-page read in the 4 KiB fixup pagers must not become SIGBUS.

Applies the queued patches that touch the pagers to the pinned XNU source and runs the real data requests of both
pagers. vm_fault_page() is a stub that follows its lock and paging-reference contract and fails the first neighbour read.
Skipped when `unixnu fetch` has not provided the XNU source yet.
"""
from __future__ import annotations

from pathlib import Path
import re
import subprocess
import tempfile
import tomllib
import unittest

REPO = Path(__file__).resolve().parents[1]
UNIXNU = REPO.parent / "refs/UniXNU"
SERIES = REPO / "patches/xnu-12377/series"
SLIDE = UNIXNU / "patches/xnu-12377/native-4k-shared-region-slide.patch"  # earlier in the arm64e series
PROFILE = UNIXNU / "profiles/os/macos-27.3-26C5035r/profile.toml"
FUNCTIONS = {
    "osfmk/vm/vm_dyld_pager.c": ("dyld_pager_peek", "dyld_pager_data_request"),
    "osfmk/vm/vm_shared_region_pager.c": (
        "shared_region_pager_peek", "shared_region_pager_slide_part", "shared_region_pager_data_request"),
}

HARNESS = r"""
#include <assert.h>
#include <mach/kern_return.h>
#include <mach/message.h>
#include <mach/vm_prot.h>
#include <mach/vm_types.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#undef PAGE_SIZE
#undef PAGE_SHIFT
#undef assert
#define assert(x) ((x) ? (void)0 : (printf("line %d: %s\n", __LINE__, #x), exit(1)))
#define PAGE_SIZE 4096ul
#define PAGE_SHIFT 12
enum { FIXUP_PAGE = 16384, PARTS = 4, WANTED = 1, DST = PARTS };    // part 1 is requested, the others are neighbours

// Kernel types and macros, reduced to what the pagers use.
typedef struct vm_object { int locked, paging_in_progress, refs; bool code_signed; } *vm_object_t;
typedef struct vm_page { vm_object_t object; unsigned phys; bool vmp_busy, vmp_cs_validated, vmp_cs_tainted, vmp_cs_nx; int vmp_q_state; } *vm_page_t;
typedef struct upl { uint64_t u_offset; uint32_t u_size; } *kernel_upl_t;
#define upl_t kernel_upl_t                                          // user space has another upl_t
typedef struct { int unused; } upl_page_info_t;
typedef uint32_t upl_size_t, memory_object_cluster_size_t, ppnum_t;
typedef uint64_t vm_object_offset_t, memory_object_offset_t, pmap_paddr_t;
typedef void *memory_object_t, *memory_object_control_t;
typedef uintptr_t memory_object_fault_info_t;
struct vm_object_fault_info { int interruptible; uint64_t lo_offset, hi_offset; bool stealth, io_sync, mark_zf_absent, batch_pmap_op; };
struct pager_header { memory_object_control_t mo_control; };
struct mwl_info_hdr { uint32_t mwli_page_size; };
typedef struct {
    struct pager_header dyld_header; int dyld_ref_count; bool dyld_is_ready, dyld_is_mapped; void *dyld_link_info;
    vm_object_t dyld_backing_object; uint32_t dyld_num_range; uint64_t dyld_file_offset[1], dyld_address[1], dyld_size[1];
} *dyld_pager_t;
typedef struct { uint32_t version, page_size, page_starts_count; uint16_t page_starts[1]; } *vm_shared_region_slide_info_entry_v5_t;
typedef struct { uint32_t version, page_size; __typeof__(*(vm_shared_region_slide_info_entry_v5_t)0) v5; } slide_entry_t;
typedef struct { uint64_t si_start, si_end, si_slid_address; slide_entry_t *si_slide_info_entry; } *vm_shared_region_slide_info_t;
typedef struct {
    struct pager_header srp_header; int srp_ref_count; bool srp_is_ready, srp_is_mapped; vm_object_t srp_backing_object;
    uint64_t srp_backing_offset; vm_shared_region_slide_info_t srp_slide_info; uint16_t *srp_part_starts; vm_size_t srp_part_bytes;
} *shared_region_pager_t;
typedef enum { VM_FAULT_SUCCESS, VM_FAULT_RETRY, VM_FAULT_INTERRUPTED, VM_FAULT_MEMORY_SHORTAGE,
    VM_FAULT_MEMORY_ERROR, VM_FAULT_SUCCESS_NO_VM_PAGE, VM_FAULT_BUSY } vm_fault_return_t;
enum { KDBG_TRIAGE_DYLD_PAGER_NO_UPL, KDBG_TRIAGE_DYLD_PAGER_MEMORY_SHORTAGE, KDBG_TRIAGE_DYLD_PAGER_RANGE_NOT_FOUND,
    KDBG_TRIAGE_DYLD_PAGER_SLIDE_ERROR, KDBG_TRIAGE_SHARED_REGION_NO_UPL, KDBG_TRIAGE_SHARED_REGION_PAGER_MEMORY_SHORTAGE,
    KDBG_TRIAGE_SHARED_REGION_SLIDE_ERROR };
enum { UPL_RET_ONLY_ABSENT, UPL_SET_LITE, UPL_NO_SYNC, UPL_CLEAN_IN_PLACE, UPL_SET_INTERNAL, UPL_COMMIT_CS_VALIDATED,
    UPL_COMMIT_WRITTEN_BY_KERNEL, VM_KERN_MEMORY_SECURITY, Z_WAITOK };
#define OS_FALLTHROUGH __attribute__((fallthrough))
#define VM_PAGE_NULL ((vm_page_t)0)
#define VM_OBJECT_NULL ((vm_object_t)0)
#define VM_PAGE_OBJECT(p) ((p)->object)
#define VM_PAGE_GET_PHYS_PAGE(p) ((p)->phys)
#define VM_PAGE_FREE(p) ((p)->vmp_busy = false)
#define VM_PAGE_ON_SPECULATIVE_Q 1
#define UPL_GET_INTERNAL_PAGE_LIST(u) ((void)(u), &upl_pages)
#define UPL_SET_CS_VALIDATED(l, i, v) ((void)(l), (void)(v))
#define UPL_SET_CS_TAINTED(l, i, v) ((void)(l), (void)(v))
#define UPL_SET_CS_NX(l, i, v) ((void)(l), (void)(v))
#define KDBG_TRIAGE_EVENTID(subsystem, class, code) (code)
#define ktriage_record(thread, event, arg) ((void)(arg), slide_errors += (event) == KDBG_TRIAGE_DYLD_PAGER_SLIDE_ERROR)
#define PAGER_DEBUG(level, args)
#define PAGE_SIZE_FOR_SR_SLIDE 4096
#define DYLD_CACHE_SLIDE_V5_PAGE_ATTR_NO_REBASE 0xFFFF
#define VM_SR_PART_NONE 0xFFFFu
#define SRP_PART_UNKNOWN 0xFFFEu
#define assertf(x, ...) assert(x)
#define panic(...) assert(!"panic")
#define page_aligned(x) (((x) & (PAGE_SIZE - 1)) == 0)
#define os_ref_get_count_raw(r) (*(r))
#define os_atomic_load(p, order) (*(p))
#define os_atomic_store(p, v, order) (*(p) = (v))
#define os_atomic_cmpxchg(p, old, new, order) (*(p) == (old) && (*(p) = (new), true))

static const struct { const char *name; vm_fault_return_t fault; bool tainted, memory_freed; kern_return_t want; } cases[] = {
    { "no failure",                       VM_FAULT_SUCCESS,            false, false, KERN_SUCCESS },
    { "retry",                            VM_FAULT_RETRY,              false, false, KERN_SUCCESS },
    { "memory short, then freed",         VM_FAULT_MEMORY_SHORTAGE,    false, true,  KERN_SUCCESS },
    { "interrupted read",                 VM_FAULT_INTERRUPTED,        false, false, MACH_SEND_INTERRUPTED },
    { "interrupted wait for memory",      VM_FAULT_MEMORY_SHORTAGE,    false, false, MACH_SEND_INTERRUPTED },
    { "busy page, caller must not wait",  VM_FAULT_BUSY,               false, false, KERN_ALREADY_WAITING },
    { "I/O error",                        VM_FAULT_MEMORY_ERROR,       false, false, KERN_MEMORY_ERROR },
    { "no VM page",                       VM_FAULT_SUCCESS_NO_VM_PAGE, false, false, KERN_MEMORY_ERROR },
    { "bad signature",                    VM_FAULT_SUCCESS,            true,  false, KERN_CODESIGN_ERROR },
}, *now;
static struct vm_object top, file = { .code_signed = true }, dst;
static struct vm_page page, placeholder;
static struct upl the_upl;
static upl_page_info_t upl_pages;
static _Alignas(16384) uint8_t ram[PARTS + 1][PAGE_SIZE];           // the file's pages, then the destination page
static int faults, slide_errors, allocations, upls, aborted, committed;
static int panic_on_dyld_issue, shared_region_pager_data_request_debug;
static uint64_t shared_region_pager_copied, shared_region_pager_slid, shared_region_pager_slid_error;

static void vm_object_lock(vm_object_t o) { assert(!o->locked); o->locked = 1; }
static void vm_object_unlock(vm_object_t o) { assert(o->locked); o->locked = 0; }
static void vm_object_paging_begin(vm_object_t o) { assert(o->locked); o->paging_in_progress++; }
static void vm_object_paging_end(vm_object_t o) { assert(o->locked && o->paging_in_progress > 0); o->paging_in_progress--; }
static void vm_object_reference(vm_object_t o) { o->refs++; }
static void vm_object_deallocate(vm_object_t o) { o->refs--; }
static void vm_page_grab_prime(void) {}
static void vm_page_lockspin_queues(void) {}
static void vm_page_unlock_queues(void) {}
static void vm_page_speculate(vm_page_t p, int new) { (void)new; p->vmp_q_state = VM_PAGE_ON_SPECULATIVE_Q; }
static void vm_page_wakeup_done(vm_object_t o, vm_page_t p) { assert(o->locked && p->object == o); p->vmp_busy = false; }
static bool vm_page_wait(int interruptible) { (void)interruptible; return now->memory_freed; }
static uintptr_t phystokv(pmap_paddr_t a) { assert(a < sizeof(ram)); return (uintptr_t)ram + a; }
static void *kalloc_data(vm_size_t n, int flags) { (void)flags; allocations++; return malloc(n); }
static void kfree_data(void *p, vm_size_t n) { (void)n; allocations--; free(p); }
static void vm_page_validate_cs_mapped(vm_page_t p, vm_size_t size, int off, const void *v) {
    (void)size; (void)off; (void)v; p->vmp_cs_tainted = faults == 2 && now->tainted;
}
static kern_return_t memory_object_upl_request(memory_object_control_t c, uint64_t offset, upl_size_t size, upl_t *u,
    void *list, void *count, int flags, int tag) {
    (void)c; (void)list; (void)count; (void)flags; (void)tag;
    the_upl = (struct upl){ offset, size }; *u = &the_upl; upls++;
    return KERN_SUCCESS;
}
static vm_object_t memory_object_control_to_vm_object(memory_object_control_t c) { (void)c; return &dst; }
static bool upl_page_present(upl_page_info_t *l, int i) { (void)l; return i == 0; }
static ppnum_t upl_phys_page(upl_page_info_t *l, int i) { (void)l; (void)i; return DST; }
static void upl_clear_dirty(upl_t u, int value) { (void)u; (void)value; }
static void upl_abort(upl_t u, int error) { (void)u; (void)error; aborted++; }
static void upl_commit_range(upl_t u, int offset, uint32_t size, int flags, upl_page_info_t *l, unsigned count, boolean_t *empty) {
    (void)u; (void)offset; (void)size; (void)flags; (void)l; (void)count; (void)empty; committed++;
}
static void upl_deallocate(upl_t u) { (void)u; upls--; }
static dyld_pager_t dyld_pager_lookup(memory_object_t m) { return m; }
static shared_region_pager_t shared_region_pager_lookup(memory_object_t m) { return m; }
static kern_return_t fixup_page(vm_offset_t contents, uint64_t va, dyld_pager_t pager) {
    (void)va; (void)pager;
    assert(!memcmp((void *)contents, ram, FIXUP_PAGE));             // all four parts were read, in order
    return KERN_SUCCESS;
}
static kern_return_t vm_shared_region_slide_part_v5(vm_shared_region_slide_info_t si, vm_offset_t contents, mach_vm_offset_t va,
    uint32_t part, uint32_t start, bool apply, uint32_t *next, uint64_t key) {
    (void)si; (void)va; (void)start; (void)apply; (void)key;
    assert(!memcmp((void *)contents, ram[part], PAGE_SIZE));
    *next = part + 1 < PARTS ? (part + 1) * PAGE_SIZE : VM_SR_PART_NONE;    // a rebase at the start of every part
    return KERN_SUCCESS;
}
static kern_return_t vm_shared_region_slide_page(vm_shared_region_slide_info_t si, vm_offset_t contents, mach_vm_offset_t va,
    uint32_t page_index, uint64_t key) {
    (void)si; (void)contents; (void)va; (void)page_index; (void)key;
    assert(!"slide pages of one kernel page are not used here");
    return KERN_FAILURE;
}
static vm_fault_return_t vm_fault_page(vm_object_t o, vm_object_offset_t off, vm_prot_t type, int resident, int lookup,
    vm_prot_t *prot, vm_page_t *result, vm_page_t *top_page, int *fault_type, kern_return_t *error, int no_zero_fill,
    struct vm_object_fault_info *info, void *ctx) {
    (void)type; (void)resident; (void)lookup; (void)prot; (void)fault_type; (void)error; (void)no_zero_fill; (void)info; (void)ctx;
    assert(o == &top && o->locked && o->paging_in_progress == 1 && off < FIXUP_PAGE);
    assert(!page.vmp_busy && !file.paging_in_progress);             // a page still held here can deadlock the read
    const vm_fault_return_t r = ++faults == 2 ? now->fault : VM_FAULT_SUCCESS;  // 1: the wanted page, 2: first neighbour
    if (r == VM_FAULT_SUCCESS_NO_VM_PAGE) return r;                 // lock and paging reference stay with the caller
    vm_object_unlock(o);
    if (r != VM_FAULT_SUCCESS) { o->paging_in_progress--; return r; }   // both are consumed
    placeholder = (struct vm_page){ .object = o, .vmp_busy = true };    // it keeps the paging reference on the top object
    vm_object_lock(&file); vm_object_paging_begin(&file);
    page = (struct vm_page){ .object = &file, .phys = (unsigned)(off / PAGE_SIZE), .vmp_busy = true };
    *result = &page; *top_page = &placeholder;
    return r;
}
#define printf(...) (0 ? printf(__VA_ARGS__) : 0)                   // kernel log lines
#include "pagers.inc"
#undef printf

int main(int argc, char **argv) {
    if (argc < 3) { for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) puts(cases[i].name); return 0; }
    const bool dyld = !strcmp(argv[1], "dyld");
    now = &cases[atoi(argv[2])];
    for (int i = 0; i < PARTS; i++) memset(ram[i], i + 1, PAGE_SIZE);

    struct mwl_info_hdr hdr = { FIXUP_PAGE };
    __typeof__(*(dyld_pager_t)0) dp = { .dyld_ref_count = 2, .dyld_is_ready = true, .dyld_is_mapped = true, .dyld_link_info = &hdr,
        .dyld_backing_object = &top, .dyld_num_range = 1, .dyld_address = { 0x100000000 }, .dyld_size = { FIXUP_PAGE } };
    slide_entry_t entry = { 5, FIXUP_PAGE, { 5, FIXUP_PAGE, 1, { 0 } } };
    __typeof__(*(vm_shared_region_slide_info_t)0) si = { .si_end = FIXUP_PAGE, .si_slide_info_entry = &entry };
    __typeof__(*(shared_region_pager_t)0) sp = { .srp_ref_count = 2, .srp_is_ready = true, .srp_is_mapped = true,
        .srp_backing_object = &top, .srp_slide_info = &si };
    struct vm_object_fault_info info = { .hi_offset = FIXUP_PAGE };

    kern_return_t want = now->want;
    if (!dyld && want == KERN_CODESIGN_ERROR) want = KERN_MEMORY_ERROR;     // this pager has one result for all fatal errors
    const bool again = want == MACH_SEND_INTERRUPTED || want == KERN_ALREADY_WAITING;
    for (int attempt = 0; attempt < 1 + again; attempt++) {         // the second one is the fault taken again
        if (attempt) want = KERN_SUCCESS;
        aborted = committed = 0;
        const kern_return_t kr = dyld ?
            dyld_pager_data_request(&dp, WANTED * PAGE_SIZE, PAGE_SIZE, VM_PROT_READ, (memory_object_fault_info_t)&info) :
            shared_region_pager_data_request(&sp, WANTED * PAGE_SIZE, PAGE_SIZE, VM_PROT_READ, (memory_object_fault_info_t)&info);
        if (kr != want) { printf("request %d returned 0x%x, expected 0x%x\n", attempt + 1, kr, want); return 1; }
        assert(committed == (kr == KERN_SUCCESS) && aborted == (kr != KERN_SUCCESS) && !upls);
        assert(kr != KERN_SUCCESS || !memcmp(ram[DST], ram[WANTED], PAGE_SIZE));
        assert(slide_errors + (int)shared_region_pager_slid_error == (kr != KERN_SUCCESS && !again));
        assert(!top.locked && !file.locked && !top.paging_in_progress && !file.paging_in_progress && !top.refs);
        assert(!page.vmp_busy && !placeholder.vmp_busy && allocations == (sp.srp_part_starts != NULL));
    }
    free(sp.srp_part_starts);
    return 0;
}
"""


def queued_patches() -> list[Path]:
    """The patches that touch the pagers, in the order the kernel build applies them."""
    names = [l.strip() for l in SERIES.read_text(encoding="utf-8").splitlines() if l.strip() and not l.startswith("#")]
    board = [SERIES.parent / n for n in names]
    return [SLIDE] + [p for p in board if any(f"+++ b/{f}" in p.read_text(encoding="utf-8") for f in FUNCTIONS)]


class TestPagerInterruptedPeek(unittest.TestCase):
    def test_neighbour_read_results(self) -> None:
        feeds = sorted((UNIXNU / "out/feeds").glob("xnu-*"))
        if not PROFILE.is_file() or not feeds:
            self.skipTest("XNU source not fetched")
        revision = tomllib.loads(PROFILE.read_text(encoding="utf-8"))["os"]["xnu_revision"]
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            for path in FUNCTIONS:
                shown = [subprocess.run(["git", "-C", str(f), "show", f"{revision}:{path}"], capture_output=True) for f in feeds]
                source = next((s.stdout for s in shown if s.returncode == 0), None)
                if source is None:
                    self.skipTest(f"XNU {revision[:12]} not fetched")
                (work / path).parent.mkdir(parents=True, exist_ok=True)
                (work / path).write_bytes(source)
            for patch in queued_patches():
                subprocess.run(["git", "apply", *[f"--include={f}" for f in FUNCTIONS], str(patch)], cwd=work, check=True)
            code = []
            for path, names in FUNCTIONS.items():
                text = (work / path).read_text(encoding="utf-8")
                for name in names:
                    found = re.findall(rf"^(?:static )?kern_return_t\n{name}\(\n.*?^}}\n", text, re.M | re.S)
                    self.assertEqual(len(found), 1, name)
                    code += found
            (work / "pagers.inc").write_text("\n".join(code), encoding="utf-8")
            (work / "pagers.c").write_text(HARNESS, encoding="utf-8")
            binary = work / "pagers"
            subprocess.run(["clang", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                            "-fno-sanitize-recover=all", str(work / "pagers.c"), "-o", str(binary)], check=True)
            cases = subprocess.run([str(binary)], check=True, capture_output=True, text=True).stdout.splitlines()
            for pager in ("dyld", "shared_region"):
                for i, case in enumerate(cases):
                    with self.subTest(pager=pager, case=case):
                        run = subprocess.run([str(binary), pager, str(i)], capture_output=True, text=True)
                        self.assertEqual(run.returncode, 0, (run.stdout + run.stderr)[:600])


if __name__ == "__main__":
    unittest.main()
