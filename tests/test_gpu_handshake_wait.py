# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the generated GMU handshake wait at deterministic completion points."""
from __future__ import annotations

import ast
from pathlib import Path
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[1]
GENERATOR = REPO / "scripts/build-tb321fu-adreno750.py"

# Single-threaded mock: the worker runs to completion at one chosen point of the parent's wait.
HARNESS = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>

struct IOService {};
struct StartContext { IOService *nub; volatile uint32_t *core; uint32_t *e; };
using event_t = volatile uint32_t *;
using thread_t = int;
using wait_result_t = int;
inline constexpr int KERN_SUCCESS = 0, THREAD_NULL = 0, THREAD_UNINT = 0, THREAD_AWAKENED = 0;
inline constexpr decltype(nullptr) THREAD_CONTINUE_NULL = nullptr;

enum Point { DURING_START, BEFORE_ARM, AFTER_ARM, BEFORE_PARK, BLOCKED, BLOCKED_AFTER_SPURIOUS_WAKE };
struct Mock {
    Point point;
    void (*fn)(void *, wait_result_t) = nullptr;
    void *arg = nullptr;
    event_t event = nullptr;  // armed wait, null when none
    bool ownerDone = false;
    unsigned blocks = 0;
};
Mock m;

void complete() { assert(!m.ownerDone); m.fn(m.arg, 0); }

namespace Nt01GmuMapping {
struct { bool io = true; } activeWalk;
struct { unsigned registers = 0; } fault;
}
namespace Nt01GfxOwner {
bool withGfxOwner(unsigned, unsigned, bool (*next)(void *), void *arg) { return next(arg); }
}
unsigned loadGpuClock(volatile uint32_t *core) { return *core; }
bool startWithScratch(void *arg) {
    static_cast<StartContext *>(arg)->e[0] = 1u;
    m.ownerDone = true;
    return true;
}
int kernel_thread_start(void (*fn)(void *, wait_result_t), void *arg, thread_t *th) {
    m.fn = fn;
    m.arg = arg;
    *th = 1;
    if (m.point == DURING_START) complete();
    return KERN_SUCCESS;
}
void thread_deallocate(thread_t) {}
void kprintf(const char *) { assert(!"worker start failed"); }
void IOSleep(unsigned) {
    std::fputs("parent polls on a timer\n", stderr);
    std::exit(1);
}
void assert_wait(event_t event, int) {
    assert(!m.event);
    if (m.point == BEFORE_ARM) complete();
    m.event = event;
    if (m.point == AFTER_ARM) complete();
}
void thread_wakeup(event_t event) {
    assert(*event == 1u && "woken before completion was published");
    if (m.event == event) m.event = nullptr;
}
int current_thread() { return 1; }
void clear_wait(int, int) { m.event = nullptr; }
int thread_block(decltype(nullptr)) {
    // A wake after the second load may clear the wait before the parent parks.
    if (m.point == BEFORE_PARK) complete();
    if (!m.event) {
        assert(m.ownerDone && m.point == BEFORE_PARK);
        return THREAD_AWAKENED;
    }
    ++m.blocks;
    if (m.point == BLOCKED_AFTER_SPURIOUS_WAKE && m.blocks == 1u) { m.event = nullptr; return THREAD_AWAKENED; }
    assert(!m.ownerDone && "lost wakeup: nothing is left to wake the parent");
    complete();
    assert(!m.event && "completion did not wake the parent");
    return THREAD_AWAKENED;
}

#include "handshake.inc"

int main() {
    for (Point p : {DURING_START, BEFORE_ARM, AFTER_ARM, BEFORE_PARK,
                    BLOCKED, BLOCKED_AFTER_SPURIOUS_WAKE}) {
        m = Mock{p};
        IOService nub;
        volatile uint32_t core = 1u;
        uint32_t evidence[1] = {0u};
        tryHandshake(&nub, &core, evidence);
        assert(m.ownerDone && evidence[0] == 1u && "parent returned before the owner finished");
        assert(!m.event && "parent returned with a wait still armed");
        if (p == BLOCKED_AFTER_SPURIOUS_WAKE) assert(m.blocks == 2u);
    }
    std::puts("PASS: gpu_handshake_wait_asan_ubsan");
    return 0;
}
"""


def generated_handshake() -> str:
    # The generator needs the full source workspace to import, so read its literal instead.
    tree = ast.parse(GENERATOR.read_text(encoding="utf-8"))
    blocks = [ast.literal_eval(n.value) for n in ast.walk(tree)
              if isinstance(n, ast.Assign) and isinstance(n.targets[0], ast.Name) and n.targets[0].id == "new_try"]
    if len(blocks) != 1:
        raise AssertionError(f"expected one new_try block in {GENERATOR.name}, found {len(blocks)}")
    return blocks[0]


class GpuHandshakeWaitTests(unittest.TestCase):
    def test_parent_waits_on_event_without_timer(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "harness.cpp"
            exe = Path(td) / "harness"
            src.write_text(HARNESS)
            (Path(td) / "handshake.inc").write_text(generated_handshake())
            subprocess.check_call([
                "clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer",
                "-I", td, str(src), "-o", str(exe),
            ])
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("PASS: gpu_handshake_wait_asan_ubsan", run.stdout)


if __name__ == "__main__":
    unittest.main()
