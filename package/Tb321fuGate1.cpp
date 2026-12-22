// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU Gunyah watchdog keepalive and dynamic timed return to Android.
// The Gunyah watchdog is pinged every 5 s; after tb321fu_autoreset_deadline_sec
// (unless dynamically disarmed via kern.tb321fu.control "autoreset=0"), Ramoops
// zones are flushed and PSCI SYSTEM_RESET returns cleanly to Android _b.
#include <stdint.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/libkern.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

extern "C" {
void tb321fu_ramoops_flush(void);
void tb321fu_warm_reset(void);
void tb321fu_gate1_start(void);
void tb321fu_set_autoreset_deadline(uint32_t seconds);
extern unsigned int processor_avail_count;
extern volatile uint32_t tb321fu_pac_probe_seen_mask;
volatile uint32_t tb321fu_autoreset_deadline_sec = 0;
volatile uint32_t tb321fu_autoreset_elapsed_sec = 0;
volatile uint32_t tb321fu_wdt_pings = 0;
}

namespace {

static uint64_t
tb321fu_smc_wdt(uint64_t fid, uint64_t a1, uint64_t a2)
{
	register uint64_t x0 __asm__("x0") = fid;
	register uint64_t x1 __asm__("x1") = a1;
	register uint64_t x2 __asm__("x2") = a2;
	register uint64_t x3 __asm__("x3") = 0;
	__asm__ volatile ("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
	    :: "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	return x0;
}

// System-wide clean Restart & Shut Down hook (PE_halt_restart):
// Enables Apple Menu -> Restart / Shut Down and 1-click Reboot to Android (kAERestart -> loginwindow -> reboot(2)).
// Because TB321FU boots macOS in RAM only without touching Android boot_b, PSCI SYSTEM_RESET boots directly to Android.
static int
tb321fu_pe_halt_restart(unsigned int type)
{
	if (type == kPERestartCPU) {
		printf("[TB321FU-GATE1] PE_halt_restart: kPERestartCPU -> PSCI SYSTEM_RESET (Android)\n");
		tb321fu_ramoops_flush();
		tb321fu_warm_reset();
		for (;;) {
			__asm__ volatile("wfi");
		}
	}
	if (type == kPEHaltCPU || type == kPEUPSDelayHaltCPU) {
		printf("[TB321FU-GATE1] PE_halt_restart: kPEHaltCPU (%u) -> PSCI SYSTEM_OFF\n", type);
		tb321fu_ramoops_flush();
		(void)tb321fu_smc_wdt(0x84000008ULL, 0ULL, 0ULL);
		for (;;) {
			__asm__ volatile("wfi");
		}
	}
	return -1;
}

static unsigned
deadline_seconds(void)
{
	uint32_t value = 0;
	if (PE_parse_boot_argn("tb321fu-capture-sec", &value, sizeof(value)) && value) {
		return value;
	}
	value = 0;
	if (PE_parse_boot_argn("autoreset", &value, sizeof(value)) && value) {
		return value;
	}
	return 0;
}

static bool
watchdog_requested(void)
{
	uint32_t value = 0;
	if (PE_parse_boot_argn("tb321fu-wdt-pet", &value, sizeof(value)) && value) {
		return true;
	}
	value = 0;
	if (PE_parse_boot_argn("uefi-watchdog", &value, sizeof(value)) && value) {
		return true;
	}
	return false;
}

static bool
gate1_hold_requested(void)
{
	uint32_t value = 0;
	return PE_parse_boot_argn("tb321fu-gate1-hold", &value, sizeof(value)) && value != 0;
}

static void
gate1_thread(void *, wait_result_t)
{
	thread_set_thread_name(current_thread(), "tb321fu_gate1");
	const bool pet = watchdog_requested();
	const unsigned initial_deadline = deadline_seconds();
	__atomic_store_n(&tb321fu_autoreset_deadline_sec, initial_deadline, __ATOMIC_RELEASE);
	__atomic_store_n(&tb321fu_autoreset_elapsed_sec, 0u, __ATOMIC_RELEASE);
	uint32_t ramoops_reset = 0;
	PE_parse_boot_argn("ramoops_reset", &ramoops_reset, sizeof(ramoops_reset));

	uint64_t dis = 0, pet_rc = 0;
	if (pet) {
		dis = tb321fu_smc_wdt(0x86000005ULL, 2ULL, 0ULL);
		pet_rc = tb321fu_smc_wdt(0x86000007ULL, 0ULL, 0ULL);
		__atomic_add_fetch(&tb321fu_wdt_pings, 1u, __ATOMIC_RELAXED);
	}
	printf("[TB321FU-GATE1] keepalive=%u dis=0x%llx pet=0x%llx deadline=%us ramoops_reset=%u avail_cpus=%u pac_mask=0x%02x\n",
	    pet ? 1U : 0U, (unsigned long long)dis, (unsigned long long)pet_rc, initial_deadline, ramoops_reset,
	    processor_avail_count, __atomic_load_n(&tb321fu_pac_probe_seen_mask, __ATOMIC_ACQUIRE));
	tb321fu_ramoops_flush();

	bool pet_error_reported = false;
	bool smp8_reported = false;
	for (;;) {
		const uint32_t elapsed_now = __atomic_load_n(&tb321fu_autoreset_elapsed_sec, __ATOMIC_ACQUIRE);
		if (!smp8_reported && processor_avail_count >= 8) {
			smp8_reported = true;
			printf("[TB321FU-SMP] 8/8 CPUs online at elapsed=%us pac_mask=0x%02x\n",
			    elapsed_now, __atomic_load_n(&tb321fu_pac_probe_seen_mask, __ATOMIC_ACQUIRE));
			tb321fu_ramoops_flush();
		}
		IOSleep(5000);
		const uint32_t elapsed = __atomic_add_fetch(&tb321fu_autoreset_elapsed_sec, 5u, __ATOMIC_ACQ_REL);
		if (pet) {
			const uint64_t rc = tb321fu_smc_wdt(0x86000007ULL, 0ULL, 0ULL);
			__atomic_add_fetch(&tb321fu_wdt_pings, 1u, __ATOMIC_RELAXED);
			if (rc && !pet_error_reported) {
				pet_error_reported = true;
				printf("[TB321FU-GATE1] watchdog ping returned 0x%llx\n", (unsigned long long)rc);
			}
		}
		tb321fu_ramoops_flush();
		const uint32_t deadline = __atomic_load_n(&tb321fu_autoreset_deadline_sec, __ATOMIC_ACQUIRE);
		if (deadline && elapsed >= deadline) {
			printf("[TB321FU-GATE1] deadline %us reached (elapsed=%us), flushing ramoops and resetting\n",
			    deadline, elapsed);
			tb321fu_ramoops_flush();
			IOSleep(50);
			tb321fu_warm_reset();
		}
	}
}

}  // namespace

extern "C" void
tb321fu_set_autoreset_deadline(uint32_t seconds)
{
	__atomic_store_n(&tb321fu_autoreset_elapsed_sec, 0u, __ATOMIC_RELEASE);
	__atomic_store_n(&tb321fu_autoreset_deadline_sec, seconds, __ATOMIC_RELEASE);
	printf("[TB321FU-GATE1] dynamic autoreset deadline updated -> %us (0 = disarmed)\n", seconds);
	tb321fu_ramoops_flush();
}

extern "C" void
tb321fu_gate1_start(void)
{
	if (PE_halt_restart == nullptr) {
		PE_halt_restart = tb321fu_pe_halt_restart;
	}
	static volatile int started = 0;
	if (__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL)) {
		return;
	}
	if (!watchdog_requested() && !deadline_seconds()) {
		return;
	}
	thread_t thread = nullptr;
	if (kernel_thread_start(gate1_thread, nullptr, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
		printf("[TB321FU-GATE1] thread started deadline=%us\n", deadline_seconds());
		if (gate1_hold_requested()) {
			printf("[TB321FU-GATE1] holding bsd_init before root mount\n");
			for (;;) {
				IOSleep(1000);
			}
		}
	} else {
		printf("[TB321FU-GATE1] thread start failed\n");
	}
}
