// SPDX-License-Identifier: BSD-2-Clause-Patent
// TB321FU kernel-to-userspace live telemetry & control sysctl interface:
//   - kern.tb321fu.telemetry_json (read-only JSON snapshot of all board subsystems)
//   - kern.tb321fu.perf           (read-only human/JSON-embeddable report of CPU DVFS, TSENS, mTPL, RPMh, Iris, WiFi, BT, Audio, Battery)
//   - kern.tb321fu.control        (write string: "autoreset=0", "autoreset=<N>", "ramoops_flush", "warm_reset")
#include <stdint.h>
#include <string.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <libkern/libkern.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>

extern "C" {
extern unsigned int processor_avail_count;
extern volatile uint32_t tb321fu_pac_probe_seen_mask;
extern volatile uint32_t tb321fu_autoreset_deadline_sec;
extern volatile uint32_t tb321fu_autoreset_elapsed_sec;
extern volatile uint32_t tb321fu_wdt_pings;
void tb321fu_set_autoreset_deadline(uint32_t seconds);
void tb321fu_ramoops_flush(void);
void tb321fu_warm_reset(void);

// CPU DVFS, TSENS Thermal, mTPL, RPMh, Iris33, Wi-Fi, BT, ADSP, Audio, Battery
void tb321fu_thermal_start(void);
void tb321fu_cpufreq_start(void);
unsigned tb321fu_cpufreq_report(char *out, size_t size);
unsigned tb321fu_thermal_report(char *out, size_t size);
extern volatile uint32_t tb321fu_lpm_enabled;
extern volatile uint32_t tb321fu_cpu_speed_limit_pct;
extern volatile uint32_t tb321fu_thermal_crit_active;
unsigned opd2404_rpmh_report(char *out, size_t size);
unsigned tb321fu_dpu_power_report(char *out, size_t size) __attribute__((weak_import));
unsigned tb321fu_iris33_report(char *out, size_t size) __attribute__((weak_import));
unsigned tb321fu_wifi_power_report(char *out, size_t size) __attribute__((weak_import));
unsigned opd2404_wifi_sysctl_report(char *out, size_t size) __attribute__((weak_import));
unsigned tb321fu_bluetooth_report(char *out, size_t size) __attribute__((weak_import));
unsigned tb321fu_adsp_report(char *out, size_t size) __attribute__((weak_import));
unsigned tb321fu_sensors_report(char *out, size_t size) __attribute__((weak_import));
int32_t tb321fu_sensors_get_lux_mlux(void) __attribute__((weak_import));
unsigned tb321fu_audio_report(char *out, size_t size) __attribute__((weak_import));
unsigned tb321fu_battery_perf_report(char *out, size_t size) __attribute__((weak_import));
int tb321fu_battery_set_charge_limit(uint32_t pct) __attribute__((weak_import));
uint32_t tb321fu_battery_get_charge_limit(void) __attribute__((weak_import));
void tb321fu_rtc_init(void) __attribute__((weak_import));
void tb321fu_rtc_set_offset(int64_t offsetSec) __attribute__((weak_import));
int64_t tb321fu_rtc_get_offset(void) __attribute__((weak_import));
uint32_t tb321fu_rtc_get_seconds(void) __attribute__((weak_import));
unsigned tb321fu_rtc_perf_report(char *out, size_t size) __attribute__((weak_import));
void tb321fu_power_idle_init(void) __attribute__((weak_import));
int tb321fu_display_set_sleep(bool asleep) __attribute__((weak_import));
unsigned tb321fu_power_idle_report(char *out, size_t size) __attribute__((weak_import));
void tb321fu_dualc_init(void) __attribute__((weak_import));
int tb321fu_dualc_event(uint32_t port, uint32_t role) __attribute__((weak_import));
unsigned tb321fu_dualc_report(char *out, size_t size) __attribute__((weak_import));
void tb321fu_dp_init(void) __attribute__((weak_import));
unsigned tb321fu_dp_report(char *out, size_t size) __attribute__((weak_import));
void tb321fu_dpu_pcc_init(void) __attribute__((weak_import));
int tb321fu_dpu_pcc_set_warmth(uint32_t pct) __attribute__((weak_import));
uint32_t tb321fu_dpu_pcc_get_warmth(void) __attribute__((weak_import));
unsigned tb321fu_dpu_pcc_report(char *out, size_t size) __attribute__((weak_import));
void tb321fu_cam_probe_init(void) __attribute__((weak_import));
unsigned tb321fu_cam_report(char *out, size_t size) __attribute__((weak_import));
typedef unsigned (*tb321fu_perf_reporter_t)(char *out, size_t size);
void tb321fu_register_perf_reporter(tb321fu_perf_reporter_t fn);

// Display / Framebuffer
extern volatile uint32_t native_legacy_stage __attribute__((weak_import));
extern volatile uint32_t native_legacy_frame_count __attribute__((weak_import));
extern volatile uint32_t native_legacy_swap_accepted_count __attribute__((weak_import));
extern volatile uint32_t native_legacy_swap_rejected_count __attribute__((weak_import));
extern volatile uint32_t native_legacy_rej_reason __attribute__((weak_import));
extern volatile uint32_t native_legacy_rej_state[3] __attribute__((weak_import));
extern volatile uint32_t native_legacy_rej_options[3] __attribute__((weak_import));
extern volatile uint32_t native_legacy_rej_size[2] __attribute__((weak_import));
extern volatile uint32_t native_legacy_rej_rects[2][4] __attribute__((weak_import));
extern volatile uint64_t native_legacy_rej_surface[7] __attribute__((weak_import));
extern volatile uint32_t native_legacy_transfer_calls __attribute__((weak_import));

// Backlight
extern volatile int32_t tb321fu_bl_stage_live __attribute__((weak_import));
extern volatile uint32_t tb321fu_bl_shown_live __attribute__((weak_import));
extern volatile uint32_t tb321fu_bl_writes_live __attribute__((weak_import));

// Touch & Buttons & HID
extern volatile uint32_t native_touch_stage_done __attribute__((weak_import));
extern volatile int native_touch_error __attribute__((weak_import));
extern volatile uint32_t native_touch_frames __attribute__((weak_import));
extern volatile uint32_t native_touch_hid_reports __attribute__((weak_import));
extern volatile uint32_t native_touch_irq_stats[4] __attribute__((weak_import));
extern volatile int32_t native_buttons_stats[10] __attribute__((weak_import));
extern volatile uint32_t native_hid_stage __attribute__((weak_import));
extern volatile uint32_t tb321fu_ptr_ready __attribute__((weak_import));
extern volatile uint32_t tb321fu_ptr_downs __attribute__((weak_import));
extern volatile uint32_t tb321fu_ptr_ups __attribute__((weak_import));
extern volatile uint32_t tb321fu_ptr_scrolls __attribute__((weak_import));
extern volatile uint32_t tb321fu_ptr_rclicks __attribute__((weak_import));
extern volatile uint32_t tb321fu_ptr_errors __attribute__((weak_import));
extern volatile uint32_t tb321fu_screen_ready __attribute__((weak_import));
extern volatile uint32_t tb321fu_screen_uuid_on_svc __attribute__((weak_import));
extern volatile uint32_t tb321fu_screen_reports __attribute__((weak_import));
extern volatile uint32_t tb321fu_screen_downs __attribute__((weak_import));
extern volatile uint32_t tb321fu_screen_ups __attribute__((weak_import));
extern volatile uint32_t tb321fu_screen_cancels __attribute__((weak_import));
extern volatile uint32_t tb321fu_screen_max_fingers __attribute__((weak_import));
extern volatile uint32_t tb321fu_screen_errors __attribute__((weak_import));
extern volatile uint32_t tb321fu_touch_mode __attribute__((weak_import));
extern volatile uint32_t tb321fu_touch_rot __attribute__((weak_import));
extern void tb321fu_touch_set_mode(uint32_t mode) __attribute__((weak_import));
extern void tb321fu_touch_set_rot(uint32_t deg) __attribute__((weak_import));
extern bool tb321fu_touch_pop_action(uint32_t *seq, uint8_t *action, int16_t *arg) __attribute__((weak_import));
extern unsigned tb321fu_touch_gesture_report(char *out, size_t cap) __attribute__((weak_import));

// Adreno 750v2 GPU & Metal
extern volatile uint32_t tb321fu_gpu_stage __attribute__((weak_import));
extern volatile uint32_t tb321fu_gpu_prereq_mask __attribute__((weak_import));
extern volatile uint64_t nt01_hw_split_gpu[6] __attribute__((weak_import));
uint32_t native_adreno_publish_stats(uint32_t *closed) __attribute__((weak_import));
bool native_adreno_fences(uint32_t *submitted, uint32_t *retired) __attribute__((weak_import));

// Addon & Boot Shims
extern volatile int native_gpu_addon_files __attribute__((weak_import));
extern volatile int native_gpu_addon_written __attribute__((weak_import));
extern volatile int native_gpu_addon_same __attribute__((weak_import));
extern volatile int native_gpu_addon_failed __attribute__((weak_import));
extern volatile int native_gpu_addon_stage __attribute__((weak_import));
extern volatile int native_gpu_addon_status __attribute__((weak_import));
extern volatile int native_gpu_bundle_protected __attribute__((weak_import));
extern volatile int native_gpu_bundle_system_view __attribute__((weak_import));
extern volatile int native_owner_boot_shim_stage __attribute__((weak_import));
extern volatile int native_owner_boot_shim_status __attribute__((weak_import));
extern volatile int native_owner_library_apple_stage __attribute__((weak_import));
extern volatile int native_owner_library_apple_status __attribute__((weak_import));

// ShengEthernet & USB
extern volatile int sheng_ethernet_state __attribute__((weak_import));
extern volatile int32_t tb321fu_usb27_stage __attribute__((weak_import));
extern volatile uint32_t tb321fu_usb27_irqs __attribute__((weak_import));
extern volatile uint32_t tb321fu_usb27_power_ons __attribute__((weak_import));
extern volatile uint32_t tb321fu_usb27_resets __attribute__((weak_import));
extern volatile uint32_t tb321fu_usb27_maps __attribute__((weak_import));
extern volatile uint32_t native_ufs_dpu_state __attribute__((weak_import));
extern volatile uint32_t native_legacy_formats[10] __attribute__((weak_import));
extern volatile uint32_t native_legacy_direct[14] __attribute__((weak_import));
extern void native_legacy_dpu_irq_stats(uint32_t out[8]) __attribute__((weak_import));
extern void native_legacy_direct_snapshot(void) __attribute__((weak_import));
}

namespace {

#ifndef TB321FU_BUILD_ID
#define TB321FU_BUILD_ID "unknown"
#endif

static char gLastControl[64] = "init";
static const char kTb321fuBuildId[] = TB321FU_BUILD_ID;

static uint32_t opt_u32(const volatile uint32_t *p) { return p ? *p : 0u; }
static int32_t opt_i32(const volatile int32_t *p) { return p ? *p : -999; }
static int opt_int(const volatile int *p) { return p ? *p : -999; }

static int
sysctl_tb321fu_telemetry SYSCTL_HANDLER_ARGS
{
	(void)oidp;
	(void)arg1;
	(void)arg2;
	static char buf[2048];
	uint32_t gpuClosed = 0, gpuOpened = &native_adreno_publish_stats ? native_adreno_publish_stats(&gpuClosed) : 0;
	uint32_t fSub = 0, fRet = 0;
	if (&native_adreno_fences) {
		(void)native_adreno_fences(&fSub, &fRet);
	}
	const int len = snprintf(buf, sizeof(buf),
	    "{"
	    "\"build_id\":\"%s\","
	    "\"avail_cpus\":%u,"
	    "\"pac_mask\":%u,"
	    "\"wdt_pings\":%u,"
	    "\"autoreset_deadline_sec\":%u,"
	    "\"autoreset_elapsed_sec\":%u,"
	    "\"last_control\":\"%s\","
	    "\"display\":{\"stage\":%u,\"frames\":%u,\"transfers\":%u,\"swaps_accepted\":%u,\"swaps_rejected\":%u},"
	    "\"backlight\":{\"stage\":%d,\"shown\":%u,\"writes\":%u,\"als_mlux\":%d},"
	    "\"touch\":{\"stage\":%u,\"error\":%d,\"frames\":%u,\"hid_reports\":%u,\"irqs\":%u},"
	    "\"touch_screen\":{\"ready\":%u,\"uuid_on_svc\":%u,\"reports\":%u,\"downs\":%u,\"ups\":%u,\"cancels\":%u,\"max_fingers\":%u,\"errors\":%u},"
	    "\"pointer\":{\"ready\":%u,\"downs\":%u,\"ups\":%u,\"scrolls\":%u,\"rclicks\":%u,\"errors\":%u},"
	    "\"buttons\":{\"stage\":%d,\"irqs\":%d,\"reports\":%d},"
	    "\"hid_stage\":%u,"
	    "\"gpu\":{\"stage\":%u,\"prereq_mask\":%u,\"clients_opened\":%u,\"clients_closed\":%u,\"fence_submitted\":%u,\"fence_retired\":%u},"
	    "\"addon\":{\"files\":%d,\"written\":%d,\"same\":%d,\"failed\":%d,\"stage\":%d,\"status\":%d,\"protected\":%d,\"system_view\":%d,\"boot_shim_stage\":%d,\"boot_shim_status\":%d},"
	    "\"library_apple\":{\"stage\":%d,\"status\":%d},"
	    "\"ethernet_state\":%d,"
	    "\"usb\":{\"stage\":%d,\"irqs\":%u,\"power_ons\":%u,\"resets\":%u,\"dma_maps\":%u}"
	    "}",
	    kTb321fuBuildId,
	    processor_avail_count,
	    __atomic_load_n(&tb321fu_pac_probe_seen_mask, __ATOMIC_ACQUIRE),
	    __atomic_load_n(&tb321fu_wdt_pings, __ATOMIC_RELAXED),
	    __atomic_load_n(&tb321fu_autoreset_deadline_sec, __ATOMIC_ACQUIRE),
	    __atomic_load_n(&tb321fu_autoreset_elapsed_sec, __ATOMIC_ACQUIRE),
	    gLastControl,
	    opt_u32(&native_legacy_stage),
	    opt_u32(&native_legacy_frame_count),
	    opt_u32(&native_legacy_transfer_calls),
	    opt_u32(&native_legacy_swap_accepted_count),
	    opt_u32(&native_legacy_swap_rejected_count),
	    opt_i32(&tb321fu_bl_stage_live),
	    opt_u32(&tb321fu_bl_shown_live),
	    opt_u32(&tb321fu_bl_writes_live),
	    (&tb321fu_sensors_get_lux_mlux) ? tb321fu_sensors_get_lux_mlux() : -1,
	    opt_u32(&native_touch_stage_done),
	    opt_int(&native_touch_error),
	    opt_u32(&native_touch_frames),
	    opt_u32(&native_touch_hid_reports),
	    &native_touch_irq_stats[0] ? native_touch_irq_stats[1] : 0u,
	    opt_u32(&tb321fu_screen_ready),
	    opt_u32(&tb321fu_screen_uuid_on_svc),
	    opt_u32(&tb321fu_screen_reports),
	    opt_u32(&tb321fu_screen_downs),
	    opt_u32(&tb321fu_screen_ups),
	    opt_u32(&tb321fu_screen_cancels),
	    opt_u32(&tb321fu_screen_max_fingers),
	    opt_u32(&tb321fu_screen_errors),
	    opt_u32(&tb321fu_ptr_ready),
	    opt_u32(&tb321fu_ptr_downs),
	    opt_u32(&tb321fu_ptr_ups),
	    opt_u32(&tb321fu_ptr_scrolls),
	    opt_u32(&tb321fu_ptr_rclicks),
	    opt_u32(&tb321fu_ptr_errors),
	    &native_buttons_stats[0] ? native_buttons_stats[0] : -999,
	    &native_buttons_stats[0] ? native_buttons_stats[1] : 0,
	    &native_buttons_stats[0] ? native_buttons_stats[2] : 0,
	    opt_u32(&native_hid_stage),
	    opt_u32(&tb321fu_gpu_stage),
	    opt_u32(&tb321fu_gpu_prereq_mask),
	    gpuOpened, gpuClosed, fSub, fRet,
	    opt_int(&native_gpu_addon_files),
	    opt_int(&native_gpu_addon_written),
	    opt_int(&native_gpu_addon_same),
	    opt_int(&native_gpu_addon_failed),
	    opt_int(&native_gpu_addon_stage),
	    opt_int(&native_gpu_addon_status),
	    opt_int(&native_gpu_bundle_protected),
	    opt_int(&native_gpu_bundle_system_view),
	    opt_int(&native_owner_boot_shim_stage),
	    opt_int(&native_owner_boot_shim_status),
	    opt_int(&native_owner_library_apple_stage),
	    opt_int(&native_owner_library_apple_status),
	    opt_int(&sheng_ethernet_state),
	    opt_i32(&tb321fu_usb27_stage),
	    opt_u32(&tb321fu_usb27_irqs),
	    opt_u32(&tb321fu_usb27_power_ons),
	    opt_u32(&tb321fu_usb27_resets),
	    opt_u32(&tb321fu_usb27_maps));
	if (len <= 0) {
		return EINVAL;
	}
	const size_t out_len = (static_cast<size_t>(len) >= sizeof(buf))
	    ? (sizeof(buf) - 1u)
	    : static_cast<size_t>(len);
	return SYSCTL_OUT(req, buf, out_len + 1u);
}

static tb321fu_perf_reporter_t gExtraReporters[12];
static volatile uint32_t gExtraReporterCount = 0;

static int
sysctl_tb321fu_perf SYSCTL_HANDLER_ARGS
{
	(void)oidp;
	(void)arg1;
	(void)arg2;
	static char buf[16384];
	size_t used = 0;
	buf[0] = '\0';
	if (used + 128 < sizeof(buf)) used += tb321fu_cpufreq_report(buf + used, sizeof(buf) - used);
	if (used + 128 < sizeof(buf)) used += tb321fu_thermal_report(buf + used, sizeof(buf) - used);
	if (used + 128 < sizeof(buf)) used += opd2404_rpmh_report(buf + used, sizeof(buf) - used);
	if (&tb321fu_iris33_report && used + 128 < sizeof(buf)) used += tb321fu_iris33_report(buf + used, sizeof(buf) - used);
	if (&tb321fu_wifi_power_report && used + 128 < sizeof(buf)) used += tb321fu_wifi_power_report(buf + used, sizeof(buf) - used);
	if (&opd2404_wifi_sysctl_report && used + 128 < sizeof(buf)) used += opd2404_wifi_sysctl_report(buf + used, sizeof(buf) - used);
	if (&tb321fu_bluetooth_report && used + 128 < sizeof(buf)) used += tb321fu_bluetooth_report(buf + used, sizeof(buf) - used);
	if (&tb321fu_adsp_report && used + 128 < sizeof(buf)) used += tb321fu_adsp_report(buf + used, sizeof(buf) - used);
	if (&tb321fu_sensors_report && used + 128 < sizeof(buf)) used += tb321fu_sensors_report(buf + used, sizeof(buf) - used);
	if (&tb321fu_audio_report && used + 128 < sizeof(buf)) used += tb321fu_audio_report(buf + used, sizeof(buf) - used);
	if (&tb321fu_battery_perf_report && used + 128 < sizeof(buf)) used += tb321fu_battery_perf_report(buf + used, sizeof(buf) - used);
	if (&tb321fu_rtc_perf_report && used + 128 < sizeof(buf)) used += tb321fu_rtc_perf_report(buf + used, sizeof(buf) - used);
	if (&tb321fu_power_idle_report && used + 128 < sizeof(buf)) used += tb321fu_power_idle_report(buf + used, sizeof(buf) - used);
	if (&tb321fu_dualc_report && used + 128 < sizeof(buf)) used += tb321fu_dualc_report(buf + used, sizeof(buf) - used);
	if (&tb321fu_dp_report && used + 128 < sizeof(buf)) used += tb321fu_dp_report(buf + used, sizeof(buf) - used);
	if (&tb321fu_dpu_pcc_report && used + 128 < sizeof(buf)) used += tb321fu_dpu_pcc_report(buf + used, sizeof(buf) - used);
	if (&tb321fu_cam_report && used + 128 < sizeof(buf)) used += tb321fu_cam_report(buf + used, sizeof(buf) - used);
	if (&tb321fu_touch_gesture_report && used + 128 < sizeof(buf)) used += tb321fu_touch_gesture_report(buf + used, sizeof(buf) - used);
	if (used + 256 < sizeof(buf)) {
		uint32_t ds[8] = {};
		if (&native_legacy_dpu_irq_stats) native_legacy_dpu_irq_stats(ds);
		const uint32_t dpuSt = (&native_ufs_dpu_state) ? native_ufs_dpu_state : 0u;
		const uint32_t dFlips = (&native_legacy_direct) ? native_legacy_direct[0] : 0u;
		const uint32_t dMaps = (&native_legacy_direct) ? native_legacy_direct[1] : 0u;
		const uint32_t dFail = (&native_legacy_direct) ? native_legacy_direct[2] : 0u;
		const uint32_t dLate = (&native_legacy_direct) ? native_legacy_direct[3] : 0u;
		const uint32_t dMaxUs = (&native_legacy_direct) ? native_legacy_direct[4] : 0u;
		const uint32_t dCpuFb = (&native_legacy_direct) ? native_legacy_direct[7] : 0u;
		const uint32_t dWait = (&native_legacy_direct) ? native_legacy_direct[9] : 0u;
		const int n = snprintf(buf + used, sizeof(buf) - used,
		    "TB321FU dpu-scanout: state=0x%x flips=%u maps=%u fail=%u late=%u max_latch_us=%u cpu_fb=%u gpu_wait=%u "
		    "vblank_irq=(en=%u cnt=%u emp=%u storm=%u hit=%u)\n",
		    dpuSt, dFlips, dMaps, dFail, dLate, dMaxUs, dCpuFb, dWait,
		    ds[4], ds[0], ds[1], ds[2], ds[3]);
		if (n > 0) used += (static_cast<size_t>(n) < sizeof(buf) - used) ? static_cast<size_t>(n) : (sizeof(buf) - used - 1u);
	}
	if (&tb321fu_dpu_power_report && used + 128 < sizeof(buf)) used += tb321fu_dpu_power_report(buf + used, sizeof(buf) - used);
	if (&native_legacy_swap_rejected_count && native_legacy_swap_rejected_count > 0 && used + 256 < sizeof(buf)) {
		const int n = snprintf(buf + used, sizeof(buf) - used,
		    "TB321FU legacy-rej: cnt=%u reason=%u st=(%#x,%#x,%#x) opt=(%#x,%#x,%#x) dim=%ux%u "
		    "r0=(%u,%u,%u,%u) r1=(%u,%u,%u,%u) surf=%llux%llu fmt=%#llx pl=%llu str=%llu\n",
		    native_legacy_swap_rejected_count,
		    opt_u32(&native_legacy_rej_reason),
		    &native_legacy_rej_state[0] ? native_legacy_rej_state[0] : 0u,
		    &native_legacy_rej_state[0] ? native_legacy_rej_state[1] : 0u,
		    &native_legacy_rej_state[0] ? native_legacy_rej_state[2] : 0u,
		    &native_legacy_rej_options[0] ? native_legacy_rej_options[0] : 0u,
		    &native_legacy_rej_options[0] ? native_legacy_rej_options[1] : 0u,
		    &native_legacy_rej_options[0] ? native_legacy_rej_options[2] : 0u,
		    &native_legacy_rej_size[0] ? native_legacy_rej_size[0] : 0u,
		    &native_legacy_rej_size[0] ? native_legacy_rej_size[1] : 0u,
		    &native_legacy_rej_rects[0][0] ? native_legacy_rej_rects[0][0] : 0u,
		    &native_legacy_rej_rects[0][0] ? native_legacy_rej_rects[0][1] : 0u,
		    &native_legacy_rej_rects[0][0] ? native_legacy_rej_rects[0][2] : 0u,
		    &native_legacy_rej_rects[0][0] ? native_legacy_rej_rects[0][3] : 0u,
		    &native_legacy_rej_rects[0][0] ? native_legacy_rej_rects[1][0] : 0u,
		    &native_legacy_rej_rects[0][0] ? native_legacy_rej_rects[1][1] : 0u,
		    &native_legacy_rej_rects[0][0] ? native_legacy_rej_rects[1][2] : 0u,
		    &native_legacy_rej_rects[0][0] ? native_legacy_rej_rects[1][3] : 0u,
		    &native_legacy_rej_surface[0] ? (unsigned long long)native_legacy_rej_surface[0] : 0ULL,
		    &native_legacy_rej_surface[0] ? (unsigned long long)native_legacy_rej_surface[1] : 0ULL,
		    &native_legacy_rej_surface[0] ? (unsigned long long)native_legacy_rej_surface[2] : 0ULL,
		    &native_legacy_rej_surface[0] ? (unsigned long long)native_legacy_rej_surface[3] : 0ULL,
		    &native_legacy_rej_surface[0] ? (unsigned long long)native_legacy_rej_surface[4] : 0ULL);
		if (n > 0) used += (static_cast<size_t>(n) < sizeof(buf) - used) ? static_cast<size_t>(n) : (sizeof(buf) - used - 1u);
	}
	const uint32_t count = __atomic_load_n(&gExtraReporterCount, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < count && i < 12u; ++i) {
		tb321fu_perf_reporter_t fn = gExtraReporters[i];
		if (fn && used + 128 < sizeof(buf)) {
			used += fn(buf + used, sizeof(buf) - used);
		}
	}
	// Append complete rows only, including the final NUL in fixed-size readers' budgets.
	const size_t limit = req->oldptr && req->oldlen < sizeof(buf) ? req->oldlen : sizeof(buf);
	// Completed CPU copies. cpu_fb counts direct-slot fallthroughs.
	if (&native_legacy_formats && used < limit) {
		const int n = snprintf(buf + used, limit - used,
		    "TB321FU dpu-copy: cpu8=%u cpu_half=%u\n",
		    native_legacy_formats[8], native_legacy_formats[9]);
		if (n > 0 && static_cast<size_t>(n) < limit - used) used += static_cast<size_t>(n);
	}
	// Timed successful retirements with a registered server VM. Other VMs exclude ASID 0.
	if (nt01_hw_split_gpu && used < limit) {
		const int n = snprintf(buf + used, limit - used,
		    "TB321FU adreno-timed: server_vm=%llu other_vm=%llu\n",
		    (unsigned long long)__atomic_load_n(&nt01_hw_split_gpu[0], __ATOMIC_RELAXED),
		    (unsigned long long)__atomic_load_n(&nt01_hw_split_gpu[3], __ATOMIC_RELAXED));
		if (n > 0 && static_cast<size_t>(n) < limit - used) used += static_cast<size_t>(n);
	}
	if (used < limit) buf[used] = '\0'; // Discard any partial last row.
	return SYSCTL_OUT(req, buf, used + 1u);
}

static int
sysctl_tb321fu_control SYSCTL_HANDLER_ARGS
{
	(void)oidp;
	(void)arg1;
	(void)arg2;
	char cmd[64];
	strlcpy(cmd, gLastControl, sizeof(cmd));
	int err = sysctl_handle_string(oidp, cmd, sizeof(cmd), req);
	if (err || !req->newptr) {
		return err;
	}
	if (!strncmp(cmd, "autoreset=", 10)) {
		uint32_t sec = 0;
		const char *p = cmd + 10;
		if (!*p) return EINVAL;
		for (; *p; ++p) {
			if (*p < '0' || *p > '9') return EINVAL;
			sec = sec * 10u + static_cast<uint32_t>(*p - '0');
			if (sec > 86400u) return EINVAL;
		}
		strlcpy(gLastControl, cmd, sizeof(gLastControl));
		tb321fu_set_autoreset_deadline(sec);
		return 0;
	}
	if (!strcmp(cmd, "ramoops_flush")) {
		strlcpy(gLastControl, cmd, sizeof(gLastControl));
		tb321fu_ramoops_flush();
		return 0;
	}
	if (!strcmp(cmd, "display_sleep=1") || !strcmp(cmd, "display_sleep=0")) {
		strlcpy(gLastControl, cmd, sizeof(gLastControl));
		if (&tb321fu_display_set_sleep) {
			return tb321fu_display_set_sleep(cmd[14] == '1') == 0 ? 0 : EIO;
		}
		return ENODEV;
	}
	if (!strncmp(cmd, "dualc=", 6) && (cmd[6] == 'a' || cmd[6] == 'b') && cmd[7] == ':') {
		uint32_t port = (cmd[6] == 'b') ? 1u : 0u;
		uint32_t role = 99u;
		const char *rs = cmd + 8;
		if (!strcmp(rs, "none")) role = 0u;
		else if (!strcmp(rs, "pd")) role = 1u;
		else if (!strcmp(rs, "device")) role = 2u;
		else if (!strcmp(rs, "host")) role = 3u;
		else if (!strcmp(rs, "dp")) role = 4u;
		else if (!strcmp(rs, "dp+usb")) role = 5u;
		if (role > 5u) return EINVAL;
		strlcpy(gLastControl, cmd, sizeof(gLastControl));
		if (&tb321fu_dualc_event) return tb321fu_dualc_event(port, role) == 0 ? 0 : EIO;
		return ENODEV;
	}
	if (!strcmp(cmd, "warm_reset")) {
		strlcpy(gLastControl, cmd, sizeof(gLastControl));
		printf("[TB321FU-CTRL] warm_reset requested via sysctl\n");
		tb321fu_ramoops_flush();
		tb321fu_warm_reset();
		return 0;
	}
	return EINVAL;
}

static IOMemoryMap *gFbPreviewMap = nullptr;
static const volatile uint8_t *gFbPreviewBase = nullptr;

static int
sysctl_tb321fu_fb_preview SYSCTL_HANDLER_ARGS
{
	(void)oidp;
	(void)arg1;
	(void)arg2;
	constexpr uint32_t kSrcH = 2560u, kSrcStride = 6400u;
	constexpr uint32_t kOutW = 800u, kOutH = 1280u;
	constexpr size_t kHdrBytes = 16u;
	constexpr size_t kRowBytes = kOutW * 3u;
	constexpr size_t kTotalBytes = kHdrBytes + static_cast<size_t>(kOutH) * kRowBytes;

	if (!req->oldptr) {
		req->oldidx = kTotalBytes;
		return 0;
	}
	// When zero-copy DPU direct scanout is active, refresh boot GOP memory from the live on-screen surface.
	if (&native_legacy_direct_snapshot) {
		native_legacy_direct_snapshot();
	}
	if (!gFbPreviewBase) {
		IODeviceMemory *mem = IODeviceMemory::withRange(0xD5100000ULL, static_cast<uint64_t>(kSrcH) * kSrcStride);
		if (!mem) return ENOMEM;
		IOMemoryMap *m = mem->map(kIOMapAnywhere | kIOMapWriteCombineCache);
		mem->release();
		if (!m) return ENOMEM;
		gFbPreviewMap = m;
		gFbPreviewBase = reinterpret_cast<const volatile uint8_t *>(m->getVirtualAddress());
	}
	const uint32_t hdr[4] = { 0x42464254u /* 'TBFB' */, kOutW, kOutH, 1u /* RGB24 */ };
	int err = SYSCTL_OUT(req, hdr, sizeof(hdr));
	if (err) return err;

	static uint8_t row[kRowBytes];
	for (uint32_t y = 0; y < kOutH; ++y) {
		const volatile uint32_t *src = reinterpret_cast<const volatile uint32_t *>(
		    gFbPreviewBase + static_cast<size_t>(y * 2u) * kSrcStride);
		for (uint32_t x = 0; x < kOutW; ++x) {
			const uint32_t px = src[x * 2u];
			// Framebuffer is BGRA8888 (0xAARRGGBB in little-endian u32)
			row[x * 3u + 0u] = static_cast<uint8_t>((px >> 16) & 0xffu);
			row[x * 3u + 1u] = static_cast<uint8_t>((px >> 8) & 0xffu);
			row[x * 3u + 2u] = static_cast<uint8_t>(px & 0xffu);
		}
		err = SYSCTL_OUT(req, row, kRowBytes);
		if (err) return err;
	}
	return 0;
}

static int
sysctl_tb321fu_lpm SYSCTL_HANDLER_ARGS
{
	(void)arg1;
	(void)arg2;
	int val = static_cast<int>(__atomic_load_n(&tb321fu_lpm_enabled, __ATOMIC_ACQUIRE));
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err || !req->newptr) return err;
	if (val != 0 && val != 1) return EINVAL;
	__atomic_store_n(&tb321fu_lpm_enabled, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
	printf("[TB321FU-THERMAL] Low Power Mode -> %d\n", val);
	return 0;
}

static int
sysctl_tb321fu_build_id SYSCTL_HANDLER_ARGS
{
	(void)oidp;
	(void)arg1;
	(void)arg2;
	return SYSCTL_OUT(req, kTb321fuBuildId, sizeof(kTb321fuBuildId));
}

static int
sysctl_tb321fu_touch_mode SYSCTL_HANDLER_ARGS
{
	(void)arg1;
	(void)arg2;
	int val = (&tb321fu_touch_mode) ? static_cast<int>(__atomic_load_n(&tb321fu_touch_mode, __ATOMIC_ACQUIRE)) : 0;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err || !req->newptr) return err;
	if (val != 0 && val != 1) return EINVAL;
	if (&tb321fu_touch_set_mode) tb321fu_touch_set_mode(static_cast<uint32_t>(val));
	return 0;
}

static int
sysctl_tb321fu_touch_rot SYSCTL_HANDLER_ARGS
{
	(void)arg1;
	(void)arg2;
	int val = (&tb321fu_touch_rot) ? static_cast<int>(__atomic_load_n(&tb321fu_touch_rot, __ATOMIC_ACQUIRE)) : 0;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err || !req->newptr) return err;
	if (val != 0 && val != 90 && val != 180 && val != 270) return EINVAL;
	if (&tb321fu_touch_set_rot) tb321fu_touch_set_rot(static_cast<uint32_t>(val));
	return 0;
}

static int
sysctl_tb321fu_touch_action SYSCTL_HANDLER_ARGS
{
	(void)oidp;
	(void)arg1;
	(void)arg2;
	if (!req->oldptr) {
		// Size query: never pop/discard queued events.
		req->oldidx = 48u;
		return 0;
	}
	uint32_t seq = 0;
	uint8_t act = 0;
	int16_t arg = 0;
	if (&tb321fu_touch_pop_action && tb321fu_touch_pop_action(&seq, &act, &arg)) {
		char line[48];
		const int n = snprintf(line, sizeof(line), "%u %u %d", seq, static_cast<unsigned>(act), static_cast<int>(arg));
		return SYSCTL_OUT(req, line, (n > 0 && static_cast<size_t>(n) < sizeof(line)) ? static_cast<size_t>(n) + 1u : 1u);
	}
	static const char kEmpty[] = "0 0 0";
	return SYSCTL_OUT(req, kEmpty, sizeof(kEmpty));
}

static int
sysctl_tb321fu_touch_gestures SYSCTL_HANDLER_ARGS
{
	(void)oidp;
	(void)arg1;
	(void)arg2;
	char line[256];
	line[0] = '\0';
	unsigned len = 0;
	if (&tb321fu_touch_gesture_report) {
		len = tb321fu_touch_gesture_report(line, sizeof(line));
	}
	return SYSCTL_OUT(req, line, len + 1u);
}

static int
sysctl_tb321fu_charge_limit SYSCTL_HANDLER_ARGS
{
	(void)arg1;
	(void)arg2;
	int val = (&tb321fu_battery_get_charge_limit) ? static_cast<int>(tb321fu_battery_get_charge_limit()) : 0;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err || !req->newptr) return err;
	if (val != 0 && (val < 55 || val > 100)) return EINVAL;
	if (&tb321fu_battery_set_charge_limit) {
		return tb321fu_battery_set_charge_limit(static_cast<uint32_t>(val)) == 0 ? 0 : EINVAL;
	}
	return 0;
}

static int
sysctl_tb321fu_rtc_offset SYSCTL_HANDLER_ARGS
{
	(void)arg1;
	(void)arg2;
	int64_t val = (&tb321fu_rtc_get_offset) ? tb321fu_rtc_get_offset() : 0;
	int err = sysctl_handle_quad(oidp, &val, 0, req);
	if (err || !req->newptr) return err;
	if (val < -2600000000LL || val > 2600000000LL) return EINVAL;
	if (&tb321fu_rtc_set_offset) tb321fu_rtc_set_offset(val);
	return 0;
}

static int
sysctl_tb321fu_rtc_seconds SYSCTL_HANDLER_ARGS
{
	(void)arg1;
	(void)arg2;
	uint32_t sec = (&tb321fu_rtc_get_seconds) ? tb321fu_rtc_get_seconds() : 0u;
	return sysctl_handle_int(oidp, &sec, 0, req);
}

static int
sysctl_tb321fu_nightshift SYSCTL_HANDLER_ARGS
{
	(void)arg1;
	(void)arg2;
	int val = (&tb321fu_dpu_pcc_get_warmth) ? static_cast<int>(tb321fu_dpu_pcc_get_warmth()) : 0;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err || !req->newptr) return err;
	if (val < 0 || val > 100) return EINVAL;
	if (&tb321fu_dpu_pcc_set_warmth) {
		return tb321fu_dpu_pcc_set_warmth(static_cast<uint32_t>(val)) == 0 ? 0 : EIO;
	}
	return ENODEV;
}

// Explicit dynamic CTLFLAG_OID2 nodes (no CTLFLAG_PERMANENT, as required by XNU 12377 sysctl_register_oid).
static struct sysctl_oid_list tb321fu_children;
static struct sysctl_oid tb321fu_node_oid;
static struct sysctl_oid tb321fu_telemetry_oid;
static struct sysctl_oid tb321fu_perf_oid;
static struct sysctl_oid tb321fu_control_oid;
static struct sysctl_oid tb321fu_fb_preview_oid;
static struct sysctl_oid tb321fu_lpm_oid;
static struct sysctl_oid tb321fu_build_id_oid;
static struct sysctl_oid tb321fu_touch_mode_oid;
static struct sysctl_oid tb321fu_touch_rot_oid;
static struct sysctl_oid tb321fu_touch_action_oid;
static struct sysctl_oid tb321fu_touch_gestures_oid;
static struct sysctl_oid tb321fu_charge_limit_oid;
static struct sysctl_oid tb321fu_rtc_offset_oid;
static struct sysctl_oid tb321fu_rtc_seconds_oid;
static struct sysctl_oid tb321fu_nightshift_oid;

}  // namespace

extern "C" void
tb321fu_register_perf_reporter(tb321fu_perf_reporter_t fn)
{
	if (!fn) return;
	const uint32_t slot = __atomic_fetch_add(&gExtraReporterCount, 1u, __ATOMIC_ACQ_REL);
	if (slot < 12u) {
		gExtraReporters[slot] = fn;
	}
}

extern "C" void
tb321fu_diag_sysctl_init(void)
{
	static volatile int registered = 0;
	if (__atomic_exchange_n(&registered, 1, __ATOMIC_ACQ_REL)) {
		return;
	}
	SLIST_INIT(&tb321fu_children);

	tb321fu_node_oid.oid_parent = &sysctl__kern_children;
	tb321fu_node_oid.oid_number = OID_AUTO;
	tb321fu_node_oid.oid_kind = int(CTLTYPE_NODE | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
	tb321fu_node_oid.oid_arg1 = &tb321fu_children;
	tb321fu_node_oid.oid_name = "tb321fu";
	tb321fu_node_oid.oid_fmt = "N";
	tb321fu_node_oid.oid_descr = "TB321FU live telemetry and control";
	tb321fu_node_oid.oid_version = SYSCTL_OID_VERSION;
	sysctl_register_oid(&tb321fu_node_oid);

	tb321fu_telemetry_oid.oid_parent = &tb321fu_children;
	tb321fu_telemetry_oid.oid_number = OID_AUTO;
	/* Omit CTLFLAG_LOCKED so XNU serializes access to the static formatting buffer. */
	tb321fu_telemetry_oid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_OID2);
	tb321fu_telemetry_oid.oid_name = "telemetry_json";
	tb321fu_telemetry_oid.oid_handler = sysctl_tb321fu_telemetry;
	tb321fu_telemetry_oid.oid_fmt = "A";
	tb321fu_telemetry_oid.oid_descr = "TB321FU subsystem telemetry JSON";
	tb321fu_telemetry_oid.oid_version = SYSCTL_OID_VERSION;
	sysctl_register_oid(&tb321fu_telemetry_oid);

	tb321fu_perf_oid.oid_parent = &tb321fu_children;
	tb321fu_perf_oid.oid_number = OID_AUTO;
	/* Omit CTLFLAG_LOCKED so XNU serializes access to the static 16 KiB perf buffer. */
	tb321fu_perf_oid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_OID2);
	tb321fu_perf_oid.oid_name = "perf";
	tb321fu_perf_oid.oid_handler = sysctl_tb321fu_perf;
	tb321fu_perf_oid.oid_fmt = "A";
	tb321fu_perf_oid.oid_descr = "TB321FU subsystem detailed performance and peripheral report";
	tb321fu_perf_oid.oid_version = SYSCTL_OID_VERSION;
	sysctl_register_oid(&tb321fu_perf_oid);

	tb321fu_control_oid.oid_parent = &tb321fu_children;
	tb321fu_control_oid.oid_number = OID_AUTO;
	tb321fu_control_oid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_OID2);
	tb321fu_control_oid.oid_name = "control";
	tb321fu_control_oid.oid_handler = sysctl_tb321fu_control;
	tb321fu_control_oid.oid_fmt = "A";
	tb321fu_control_oid.oid_descr = "TB321FU dynamic runtime control";
	tb321fu_control_oid.oid_version = SYSCTL_OID_VERSION;
	sysctl_register_oid(&tb321fu_control_oid);

	tb321fu_fb_preview_oid.oid_parent = &tb321fu_children;
	tb321fu_fb_preview_oid.oid_number = OID_AUTO;
	/* Omit CTLFLAG_LOCKED so XNU serializes static row buffer and lazy gFbPreviewMap init. */
	tb321fu_fb_preview_oid.oid_kind = int(CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_OID2);
	tb321fu_fb_preview_oid.oid_name = "fb_preview";
	tb321fu_fb_preview_oid.oid_handler = sysctl_tb321fu_fb_preview;
	tb321fu_fb_preview_oid.oid_fmt = "S";
	tb321fu_fb_preview_oid.oid_descr = "TB321FU 800x1280 RGB24 hardware scanout framebuffer preview";
	tb321fu_fb_preview_oid.oid_version = SYSCTL_OID_VERSION;
	sysctl_register_oid(&tb321fu_fb_preview_oid);

	tb321fu_lpm_oid.oid_parent = &tb321fu_children;
	tb321fu_lpm_oid.oid_number = OID_AUTO;
	tb321fu_lpm_oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2);
	tb321fu_lpm_oid.oid_name = "lpm";
	tb321fu_lpm_oid.oid_handler = sysctl_tb321fu_lpm;
	tb321fu_lpm_oid.oid_fmt = "I";
	tb321fu_lpm_oid.oid_descr = "TB321FU Low Power Mode ceiling toggle (0/1)";
	tb321fu_lpm_oid.oid_version = SYSCTL_OID_VERSION;
	sysctl_register_oid(&tb321fu_lpm_oid);

	tb321fu_build_id_oid.oid_parent = &tb321fu_children;
	tb321fu_build_id_oid.oid_number = OID_AUTO;
	tb321fu_build_id_oid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
	tb321fu_build_id_oid.oid_name = "build_id";
	tb321fu_build_id_oid.oid_handler = sysctl_tb321fu_build_id;
	tb321fu_build_id_oid.oid_fmt = "A";
	tb321fu_build_id_oid.oid_descr = "TB321FU embedded Git build identifier";
	tb321fu_build_id_oid.oid_version = SYSCTL_OID_VERSION;
	sysctl_register_oid(&tb321fu_build_id_oid);

	tb321fu_touch_mode_oid.oid_parent = &tb321fu_children;
	tb321fu_touch_mode_oid.oid_number = OID_AUTO;
	tb321fu_touch_mode_oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2);
	tb321fu_touch_mode_oid.oid_name = "touch_mode";
	tb321fu_touch_mode_oid.oid_handler = sysctl_tb321fu_touch_mode;
	tb321fu_touch_mode_oid.oid_fmt = "I";
	tb321fu_touch_mode_oid.oid_descr = "TB321FU touch mode (0=Direct Touch, 1=Trackpad)";
	tb321fu_touch_mode_oid.oid_version = SYSCTL_OID_VERSION;
	sysctl_register_oid(&tb321fu_touch_mode_oid);

	tb321fu_touch_rot_oid.oid_parent = &tb321fu_children;
	tb321fu_touch_rot_oid.oid_number = OID_AUTO;
	tb321fu_touch_rot_oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2);
	tb321fu_touch_rot_oid.oid_name = "touch_rot";
	tb321fu_touch_rot_oid.oid_handler = sysctl_tb321fu_touch_rot;
	tb321fu_touch_rot_oid.oid_fmt = "I";
	tb321fu_touch_rot_oid.oid_descr = "TB321FU touch gesture display rotation (0/90/180/270)";
	tb321fu_touch_rot_oid.oid_version = SYSCTL_OID_VERSION;
	sysctl_register_oid(&tb321fu_touch_rot_oid);

	tb321fu_touch_action_oid.oid_parent = &tb321fu_children;
	tb321fu_touch_action_oid.oid_number = OID_AUTO;
	tb321fu_touch_action_oid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_OID2);
	tb321fu_touch_action_oid.oid_name = "touch_action";
	tb321fu_touch_action_oid.oid_handler = sysctl_tb321fu_touch_action;
	tb321fu_touch_action_oid.oid_fmt = "A";
	tb321fu_touch_action_oid.oid_descr = "TB321FU queued multi-finger gesture action pop";
	tb321fu_touch_action_oid.oid_version = SYSCTL_OID_VERSION;
	sysctl_register_oid(&tb321fu_touch_action_oid);

	tb321fu_touch_gestures_oid.oid_parent = &tb321fu_children;
	tb321fu_touch_gestures_oid.oid_number = OID_AUTO;
	tb321fu_touch_gestures_oid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
	tb321fu_touch_gestures_oid.oid_name = "touch_gestures";
	tb321fu_touch_gestures_oid.oid_handler = sysctl_tb321fu_touch_gestures;
	tb321fu_touch_gestures_oid.oid_fmt = "A";
	tb321fu_touch_gestures_oid.oid_descr = "TB321FU multi-finger touch gesture telemetry";
	tb321fu_touch_gestures_oid.oid_version = SYSCTL_OID_VERSION;
	sysctl_register_oid(&tb321fu_touch_gestures_oid);

	tb321fu_charge_limit_oid.oid_parent = &tb321fu_children;
	tb321fu_charge_limit_oid.oid_number = OID_AUTO;
	tb321fu_charge_limit_oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2);
	tb321fu_charge_limit_oid.oid_name = "charge_limit";
	tb321fu_charge_limit_oid.oid_handler = sysctl_tb321fu_charge_limit;
	tb321fu_charge_limit_oid.oid_fmt = "I";
	tb321fu_charge_limit_oid.oid_descr = "TB321FU battery charge limit % (0=off, 60..100)";
	tb321fu_charge_limit_oid.oid_version = SYSCTL_OID_VERSION;
	sysctl_register_oid(&tb321fu_charge_limit_oid);

	tb321fu_rtc_offset_oid.oid_parent = &tb321fu_children;
	tb321fu_rtc_offset_oid.oid_number = OID_AUTO;
	tb321fu_rtc_offset_oid.oid_kind = int(CTLTYPE_QUAD | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
	tb321fu_rtc_offset_oid.oid_name = "rtc_offset";
	tb321fu_rtc_offset_oid.oid_handler = sysctl_tb321fu_rtc_offset;
	tb321fu_rtc_offset_oid.oid_fmt = "Q";
	tb321fu_rtc_offset_oid.oid_descr = "TB321FU PMK8550 read-only RTC wall-clock offset (seconds)";
	tb321fu_rtc_offset_oid.oid_version = SYSCTL_OID_VERSION;
	sysctl_register_oid(&tb321fu_rtc_offset_oid);

	tb321fu_rtc_seconds_oid.oid_parent = &tb321fu_children;
	tb321fu_rtc_seconds_oid.oid_number = OID_AUTO;
	tb321fu_rtc_seconds_oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
	tb321fu_rtc_seconds_oid.oid_name = "rtc_seconds";
	tb321fu_rtc_seconds_oid.oid_handler = sysctl_tb321fu_rtc_seconds;
	tb321fu_rtc_seconds_oid.oid_fmt = "IU";
	tb321fu_rtc_seconds_oid.oid_descr = "TB321FU PMK8550 raw hardware RTC seconds (read-only)";
	tb321fu_rtc_seconds_oid.oid_version = SYSCTL_OID_VERSION;
	sysctl_register_oid(&tb321fu_rtc_seconds_oid);

	tb321fu_nightshift_oid.oid_parent = &tb321fu_children;
	tb321fu_nightshift_oid.oid_number = OID_AUTO;
	tb321fu_nightshift_oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2);
	tb321fu_nightshift_oid.oid_name = "nightshift";
	tb321fu_nightshift_oid.oid_handler = sysctl_tb321fu_nightshift;
	tb321fu_nightshift_oid.oid_fmt = "I";
	tb321fu_nightshift_oid.oid_descr = "TB321FU hardware DPU PCC Night Shift warmth % (0..100)";
	tb321fu_nightshift_oid.oid_version = SYSCTL_OID_VERSION;
	sysctl_register_oid(&tb321fu_nightshift_oid);

	printf("[TB321FU-DIAG] registered kern.tb321fu.{telemetry_json,perf,control,fb_preview,lpm,build_id,touch_*,charge_limit,rtc_*,nightshift} (build=%s)\n",
	       kTb321fuBuildId);
	if (&tb321fu_rtc_init) tb321fu_rtc_init();
	if (&tb321fu_power_idle_init) tb321fu_power_idle_init();
	if (&tb321fu_dualc_init) tb321fu_dualc_init();
	if (&tb321fu_dp_init) tb321fu_dp_init();
	if (&tb321fu_dpu_pcc_init) tb321fu_dpu_pcc_init();
	if (&tb321fu_cam_probe_init) tb321fu_cam_probe_init();
	tb321fu_thermal_start();
	tb321fu_cpufreq_start();
}
