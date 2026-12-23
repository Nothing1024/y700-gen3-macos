// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure-C fail-closed health evaluation and boot-arg helpers shared by tb321fu-bootguard and tb321fu-diagd.
#ifndef TB321FU_BOOTGUARD_HEALTH_H
#define TB321FU_BOOTGUARD_HEALTH_H

#include <ctype.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    int required_streak;
    int consecutive_ok;
    int32_t ws_pid;
} TbBootguardState;

static inline void
tb_bootguard_init(TbBootguardState *st, int required_streak)
{
    st->required_streak = (required_streak > 0) ? required_streak : 10;
    st->consecutive_ok = 0;
    st->ws_pid = 0;
}

static inline int
tb_parse_kv_after(const char *haystack, const char *section, const char *key, long *out_val)
{
    if (!haystack || !section || !key || !out_val) {
        return 0;
    }
    const char *sec = strstr(haystack, section);
    if (!sec) {
        return 0;
    }
    const char *eol = strchr(sec, '\n');
    const char *pos = strstr(sec, key);
    if (!pos || (eol && pos > eol)) {
        return 0;
    }
    pos += strlen(key);
    char *endp = NULL;
    long v = strtol(pos, &endp, 10);
    if (endp == pos) {
        return 0;
    }
    *out_val = v;
    return 1;
}

static inline int
tb_parse_json_int_in_obj(const char *json, const char *obj_key, const char *field_key, long *out_val)
{
    if (!json || !obj_key || !field_key || !out_val) {
        return 0;
    }
    const char *sec = strstr(json, obj_key);
    if (!sec) {
        return 0;
    }
    const char *brace = strchr(sec, '{');
    if (!brace) {
        return 0;
    }
    const char *end = strchr(brace, '}');
    if (!end) {
        return 0;
    }
    const char *pos = strstr(brace, field_key);
    if (!pos || pos > end) {
        return 0;
    }
    pos += strlen(field_key);
    while (pos < end && (*pos == ' ' || *pos == '\t')) {
        pos++;
    }
    char *endp = NULL;
    long v = strtol(pos, &endp, 10);
    if (endp == pos || endp > end) {
        return 0;
    }
    *out_val = v;
    return 1;
}

/* Fail-closed verification across DPU power/scanout, Adreno GPU live/DCVS, Wi-Fi, and Touch. */
static inline int
tb_bootguard_perf_healthy(const char *perf_text, const char *telemetry_json)
{
    if (!perf_text || !perf_text[0] || !telemetry_json || !telemetry_json[0]) {
        return 0;
    }
    long dpu_ready = 0, dpu_err = -1;
    if (!tb_parse_kv_after(perf_text, "TB321FU dpu-power:", "ready=", &dpu_ready) || dpu_ready != 1) {
        return 0;
    }
    if (!tb_parse_kv_after(perf_text, "TB321FU dpu-power:", "err=", &dpu_err) || dpu_err != 0) {
        return 0;
    }

    long flips = 0, scan_fail = -1, storm = -1;
    if (!tb_parse_kv_after(perf_text, "TB321FU dpu-scanout:", "flips=", &flips) || flips <= 0) {
        return 0;
    }
    if (!tb_parse_kv_after(perf_text, "TB321FU dpu-scanout:", "fail=", &scan_fail) || scan_fail != 0) {
        return 0;
    }
    if (!tb_parse_kv_after(perf_text, "TB321FU dpu-scanout:", "storm=", &storm) || storm != 0) {
        return 0;
    }

    long gpu_to = -1, gpu_err = -1, gpu_dcvs_fail = -1;
    if (!tb_parse_kv_after(perf_text, "TB321FU gpu-live:", "to=", &gpu_to) || gpu_to != 0) {
        return 0;
    }
    if (!tb_parse_kv_after(perf_text, "TB321FU gpu-live:", "err=", &gpu_err) || gpu_err != 0) {
        return 0;
    }
    if (!tb_parse_kv_after(perf_text, "TB321FU gpu-dcvs:", "fail=", &gpu_dcvs_fail) || gpu_dcvs_fail != 0) {
        return 0;
    }

    long wifi_ready = 0, ath_err = -1, ath_fail = -1;
    if (!tb_parse_kv_after(perf_text, "TB321FU wifi-power:", "ready=", &wifi_ready) || wifi_ready != 1) {
        return 0;
    }
    if (!tb_parse_kv_after(perf_text, "TB321FU ath12k:", "err=", &ath_err) || ath_err != 0) {
        return 0;
    }
    if (!tb_parse_kv_after(perf_text, "TB321FU ath12k:", "fail=", &ath_fail) || ath_fail != 0) {
        return 0;
    }

    long touch_err = -1, screen_err = -1, gpu_stage = 0;
    if (!tb_parse_json_int_in_obj(telemetry_json, "\"touch\":", "\"error\":", &touch_err) || touch_err != 0) {
        return 0;
    }
    if (!tb_parse_json_int_in_obj(telemetry_json, "\"touch_screen\":", "\"errors\":", &screen_err) || screen_err != 0) {
        return 0;
    }
    if (!tb_parse_json_int_in_obj(telemetry_json, "\"gpu\":", "\"stage\":", &gpu_stage) || gpu_stage < 3) {
        return 0;
    }
    return 1;
}

/* Requires stable WindowServer PID + IOAccelerator + fail-closed subsystem health for N consecutive ticks. */
static inline int
tb_bootguard_step(TbBootguardState *st, int32_t ws_pid, int gpu_present,
                  const char *perf_text, const char *telemetry_json)
{
    if (ws_pid > 0 && gpu_present && tb_bootguard_perf_healthy(perf_text, telemetry_json)) {
        if (st->ws_pid != 0 && st->ws_pid != ws_pid) {
            /* WindowServer respawned mid-streak; restart stability counter on the new PID. */
            st->ws_pid = ws_pid;
            st->consecutive_ok = 1;
        } else {
            st->ws_pid = ws_pid;
            st->consecutive_ok += 1;
        }
    } else {
        st->consecutive_ok = 0;
        st->ws_pid = 0;
    }
    return (st->consecutive_ok >= st->required_streak) ? 1 : 0;
}

static inline int
tb_bootguard_is_stale(const char *kernel_build_id, const char *addon_build_id)
{
    if (!kernel_build_id || !addon_build_id) {
        return 0;
    }
    while (*kernel_build_id && isspace((unsigned char)*kernel_build_id)) kernel_build_id++;
    while (*addon_build_id && isspace((unsigned char)*addon_build_id)) addon_build_id++;
    size_t kl = strlen(kernel_build_id);
    while (kl > 0 && isspace((unsigned char)kernel_build_id[kl - 1])) kl--;
    size_t al = strlen(addon_build_id);
    while (al > 0 && isspace((unsigned char)addon_build_id[al - 1])) al--;
    if (kl == 0 || al == 0) {
        return 0;
    }
    if ((kl == 7 && strncmp(kernel_build_id, "unknown", 7) == 0) ||
        (al == 7 && strncmp(addon_build_id, "unknown", 7) == 0)) {
        return 0;
    }
    if (kl != al) {
        return 1;
    }
    return strncmp(kernel_build_id, addon_build_id, kl) != 0 ? 1 : 0;
}

static inline int
tb_bootarg_value(const char *bootargs, const char *key, char *out, size_t out_cap)
{
    if (!bootargs || !key || !key[0]) {
        return 0;
    }
    size_t klen = strlen(key);
    const char *p = bootargs;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        const char *tok_start = p;
        while (*p && !isspace((unsigned char)*p)) p++;
        size_t tlen = (size_t)(p - tok_start);
        if (tlen > klen + 1 && strncmp(tok_start, key, klen) == 0 && tok_start[klen] == '=') {
            const char *val = tok_start + klen + 1;
            size_t vlen = tlen - (klen + 1);
            if (out && out_cap > 0) {
                size_t cp = (vlen < out_cap - 1) ? vlen : (out_cap - 1);
                memcpy(out, val, cp);
                out[cp] = '\0';
            }
            return 1;
        }
    }
    return 0;
}

static inline int
tb_bootarg_enabled(const char *bootargs, const char *key)
{
    char val[32];
    if (!tb_bootarg_value(bootargs, key, val, sizeof(val))) {
        return 0;
    }
    return (strcmp(val, "1") == 0) ? 1 : 0;
}

static inline int
tb_consttime_eq(const char *a, const char *b)
{
    if (!a || !b) {
        return 0;
    }
    size_t la = strlen(a);
    size_t lb = strlen(b);
    if (la == 0 || la != lb) {
        return 0;
    }
    unsigned char diff = 0;
    for (size_t i = 0; i < la; ++i) {
        diff |= (unsigned char)(a[i] ^ b[i]);
    }
    return diff == 0 ? 1 : 0;
}

#endif // TB321FU_BOOTGUARD_HEALTH_H
