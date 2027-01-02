#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build libAth12kWifi.a for TB321FU macOS 27.3 (arm64e) with WCN7850 5 GHz & peer_id==0 fixes."""
from __future__ import annotations

import os
from pathlib import Path
import subprocess
import sys

HERE = Path(__file__).resolve()
DEVICE = Path(os.environ.get("UNIXNU_DEVICE", str(HERE.parents[1]))).resolve()
UNIXNU = DEVICE.parent
CORE = UNIXNU / "refs/UniXNU"
SHENG = UNIXNU / "refs/UniXNU-sheng"
ATH12K_UPSTREAM = UNIXNU / "refs/Ath12kWifi"
MODULE = DEVICE / ".cache/Ath12kWifi-work"
RECIPE = SHENG / "scripts/build-ath12k-wifi.py"
OUTPUT = DEVICE / ".cache/tb321fu-ath12k-build/objects"
ARCHIVE = DEVICE / ".cache/tb321fu-ath12k-build/libAth12kWifi.a"


def main() -> None:
    for req, label in (
        (CORE / "scripts/kernel_target.py", "refs/UniXNU"),
        (RECIPE, "refs/UniXNU-sheng"),
        (ATH12K_UPSTREAM / "tools/prepare.sh", "refs/Ath12kWifi"),
    ):
        if not req.is_file():
            raise SystemExit(f"Missing {label} input at {req} (run scripts/sync-tb321fu-deps.py --check)")

    MODULE.parent.mkdir(parents=True, exist_ok=True)
    if not (MODULE / ".git").exists():
        subprocess.run(["git", "clone", str(ATH12K_UPSTREAM), str(MODULE)], check=True)
    if not (MODULE / "out/ath12k-src/reg.c").is_file():
        if (MODULE / "tools/fetch-sources.py").is_file():
            subprocess.run([sys.executable, str(MODULE / "tools/fetch-sources.py")], cwd=MODULE, check=True)
        elif (MODULE / "tools/fetch-sources.sh").is_file():
            subprocess.run(["bash", str(MODULE / "tools/fetch-sources.sh")], cwd=MODULE, check=True)
    subprocess.run(["bash", str(MODULE / "tools/prepare.sh")], cwd=MODULE, check=True, stdout=subprocess.DEVNULL)

    patched_dir = OUTPUT / "tb321fu"
    patched_dir.mkdir(parents=True, exist_ok=True)

    # 1. lx_rt.c polling deadline
    rt_path = Path("shim/src/lx_rt.c")
    rt_src = (MODULE / rt_path).read_text()
    poll_limit = "return g_irq_polling && maximum > 1 ? 1 : maximum;"
    assert rt_src.count(poll_limit) == 1
    board_rt = patched_dir / rt_path.name
    board_rt.write_text(rt_src.replace(poll_limit, "return maximum;"))

    # 2. reg.c 5 GHz NL80211_BAND indexing
    reg_path = Path("out/ath12k-src/reg.c")
    reg_src = (MODULE / reg_path).read_text()
    old_reg = """\tif (supported_bands & WMI_HOST_WLAN_2GHZ_CAP) {
\t\tif (ab->hw_params->single_pdev_only) {
\t\t\tphy_id = ar->pdev->cap.band[WMI_HOST_WLAN_2GHZ_CAP].phy_id;
\t\t\treg_cap = &ab->hal_reg_cap[phy_id];
\t\t}

\t\tfreq_low = max(reg_cap->low_2ghz_chan, ab->reg_freq_2ghz.start_freq);
\t\tfreq_high = min(reg_cap->high_2ghz_chan, ab->reg_freq_2ghz.end_freq);

\t\tath12k_mac_update_freq_range(ar, freq_low, freq_high);
\t}

\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP && !ar->supports_6ghz) {
\t\tif (ab->hw_params->single_pdev_only) {
\t\t\tphy_id = ar->pdev->cap.band[WMI_HOST_WLAN_5GHZ_CAP].phy_id;
\t\t\treg_cap = &ab->hal_reg_cap[phy_id];
\t\t}

\t\tfreq_low = max(reg_cap->low_5ghz_chan, ab->reg_freq_5ghz.start_freq);
\t\tfreq_high = min(reg_cap->high_5ghz_chan, ab->reg_freq_5ghz.end_freq);

\t\tath12k_mac_update_freq_range(ar, freq_low, freq_high);
\t}

\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP && ar->supports_6ghz) {
\t\tfreq_low = max(reg_cap->low_5ghz_chan, ab->reg_freq_6ghz.start_freq);
\t\tfreq_high = min(reg_cap->high_5ghz_chan, ab->reg_freq_6ghz.end_freq);

\t\tath12k_mac_update_freq_range(ar, freq_low, freq_high);
\t}"""
    new_reg = """\tif (supported_bands & WMI_HOST_WLAN_2GHZ_CAP) {
\t\tif (ab->hw_params->single_pdev_only) {
\t\t\tphy_id = ar->pdev->cap.band[NL80211_BAND_2GHZ].phy_id;
\t\t\treg_cap = &ab->hal_reg_cap[phy_id];
\t\t}

\t\tfreq_low = max(reg_cap->low_2ghz_chan, ab->reg_freq_2ghz.start_freq);
\t\tfreq_high = min(reg_cap->high_2ghz_chan, ab->reg_freq_2ghz.end_freq);

\t\tath12k_mac_update_freq_range(ar, freq_low, freq_high);
\t}

\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP) {
\t\tif (ab->hw_params->single_pdev_only) {
\t\t\tphy_id = ar->pdev->cap.band[NL80211_BAND_5GHZ].phy_id;
\t\t\treg_cap = &ab->hal_reg_cap[phy_id];
\t\t}

\t\tif (reg_cap->low_5ghz_chan < ATH12K_MIN_6GHZ_FREQ) {
\t\t\tfreq_low = max(reg_cap->low_5ghz_chan, ab->reg_freq_5ghz.start_freq);
\t\t\tfreq_high = min(reg_cap->high_5ghz_chan, ab->reg_freq_5ghz.end_freq);
\t\t\tif (freq_low <= freq_high)
\t\t\t\tath12k_mac_update_freq_range(ar, freq_low, freq_high);
\t\t}

\t\tif (ar->supports_6ghz) {
\t\t\tfreq_low = max(reg_cap->low_5ghz_chan, ab->reg_freq_6ghz.start_freq);
\t\t\tfreq_high = min(reg_cap->high_5ghz_chan, ab->reg_freq_6ghz.end_freq);
\t\t\tif (freq_low <= freq_high)
\t\t\t\tath12k_mac_update_freq_range(ar, freq_low, freq_high);
\t\t}
\t}"""
    assert reg_src.count(old_reg) == 1
    board_reg = patched_dir / reg_path.name
    board_reg.write_text(reg_src.replace(old_reg, new_reg))

    # 3. mac.c 5 GHz reg_cap selection
    mac_path = Path("out/ath12k-src/mac.c")
    mac_src = (MODULE / mac_path).read_text()
    old_mac_head = """\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP) {
\t\tif (reg_cap->high_5ghz_chan >= ATH12K_MIN_6GHZ_FREQ) {"""
    new_mac_head = """\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP) {
\t\tif (ab->hw_params->single_pdev_only) {
\t\t\tphy_id = ath12k_get_phy_id(ar, WMI_HOST_WLAN_5GHZ_CAP);
\t\t\treg_cap = &ab->hal_reg_cap[phy_id];
\t\t}

\t\tif (reg_cap->high_5ghz_chan >= ATH12K_MIN_6GHZ_FREQ) {"""
    old_mac_dup = """\t\t\tif (ab->hw_params->single_pdev_only) {
\t\t\t\tphy_id = ath12k_get_phy_id(ar, WMI_HOST_WLAN_5GHZ_CAP);
\t\t\t\treg_cap = &ab->hal_reg_cap[phy_id];
\t\t\t}
"""
    assert mac_src.count(old_mac_head) == 1 and mac_src.count(old_mac_dup) == 1
    board_mac = patched_dir / mac_path.name
    board_mac.write_text(mac_src.replace(old_mac_head, new_mac_head, 1).replace(old_mac_dup, "", 1))

    # 4. dp_peer.c & dp_rx.c peer_id == 0 datapath fix
    dp_peer_path = Path("out/ath12k-src/dp_peer.c")
    dp_peer_src = (MODULE / dp_peer_path).read_text()
    old_dp_peer = """\tif (!peer_id || peer_id >= ATH12K_DP_PEER_ID_INVALID)
\t\treturn NULL;

\tindex = ath12k_dp_peer_get_peerid_index(dp, peer_id);

\treturn rcu_dereference(dp_pdev->dp_hw->dp_peers[index]);"""
    new_dp_peer = """\tif (peer_id >= ATH12K_DP_PEER_ID_INVALID)
\t\treturn NULL;

\tindex = ath12k_dp_peer_get_peerid_index(dp, peer_id);
\tif (index >= MAX_DP_PEER_LIST_SIZE)
\t\treturn NULL;

\treturn rcu_dereference(dp_pdev->dp_hw->dp_peers[index]);"""
    assert dp_peer_src.count(old_dp_peer) == 1
    board_dp_peer = patched_dir / dp_peer_path.name
    board_dp_peer.write_text(dp_peer_src.replace(old_dp_peer, new_dp_peer, 1))

    dp_rx_path = Path("out/ath12k-src/dp_rx.c")
    dp_rx_src = (MODULE / dp_rx_path).read_text()
    old_dp_rx = """\tif (rxcb->peer_id)
\t\tpeer = ath12k_dp_link_peer_find_by_peerid(dp_pdev, rxcb->peer_id);"""
    new_dp_rx = """\tif (rxcb->peer_id < ATH12K_DP_PEER_ID_INVALID)
\t\tpeer = ath12k_dp_link_peer_find_by_peerid(dp_pdev, rxcb->peer_id);"""
    assert dp_rx_src.count(old_dp_rx) == 1
    board_dp_rx = patched_dir / dp_rx_path.name
    board_dp_rx.write_text(dp_rx_src.replace(old_dp_rx, new_dp_rx, 1))

    # 5. nw_mainline.c 5 GHz BSS preference + real nw_wifi_teardown_pending()
    mainline_path = Path("src/nw_mainline.c")
    mainline_src = (MODULE / mainline_path).read_text()
    old_join = """  int best_signal = -200;
  for (unsigned i = 0; i < bss_count; i++) {
    const struct nw_bss_info *bss = &bsses[i];
    if (bss->ssid_len != length || memcmp(bss->ssid, ssid, length) ||
        (address && !ether_addr_equal(address, bss->bssid)) || bss->signal_dbm <= best_signal) continue;
    best_signal = bss->signal_dbm; ui.frequency = bss->freq_mhz;
  }"""
    new_join = """  int best_score = -400;
  for (unsigned i = 0; i < bss_count; i++) {
    const struct nw_bss_info *bss = &bsses[i];
    if (bss->ssid_len != length || memcmp(bss->ssid, ssid, length) ||
        (address && !ether_addr_equal(address, bss->bssid))) continue;
    int score = bss->signal_dbm;
    if (!address && bss->freq_mhz >= 4900 && bss->signal_dbm >= -78) score += 20;
    if (score <= best_score) continue;
    best_score = score; ui.frequency = bss->freq_mhz;
  }"""
    assert mainline_src.count(old_join) == 1
    teardown_fn = """
int nw_wifi_teardown_pending(void) {
  lx_shared_spin_lock(&boundary_lock);
  int pending = radio.pending || ui.operation == NW_CONTROL_DISCONNECT_REQUEST;
  lx_shared_spin_unlock(&boundary_lock);
  return pending;
}
"""
    board_mainline = patched_dir / mainline_path.name
    board_mainline.write_text(mainline_src.replace(old_join, new_join, 1) + teardown_fn)

    # 6. nw_cfg80211_control.c: 6 GHz scan exclusion + deferred scan flush
    ctrl_path = Path("src/nw_cfg80211_control.c")
    ctrl_src = (MODULE / ctrl_path).read_text()
    old_scan_band = """  for (unsigned band = 0; band < NUM_NL80211_BANDS; band++) {
    struct ieee80211_supported_band *supported = wiphy->bands[band];
    if (!supported) continue;
    request->req.rates[band] = (1U << supported->n_bitrates) - 1;
    if (freq_bytes) continue;"""
    new_scan_band = """  for (unsigned band = 0; band < NUM_NL80211_BANDS; band++) {
    struct ieee80211_supported_band *supported = wiphy->bands[band];
    if (!supported) continue;
    request->req.rates[band] = (1U << supported->n_bitrates) - 1;
    if (freq_bytes || band == NL80211_BAND_6GHZ) continue;"""
    old_begin_power = """int nw_cfg80211_begin_attempt(void) {
  if (!owner || !primary) return -ENOTCONN;
  if (!radio_enabled) return -ERFKILL;
  rtnl_lock(); dev_close(primary); generation++; snapshot_free();
  int result = dev_open(primary, NULL); rtnl_unlock();
  return result;
}
int nw_cfg80211_set_power(int enabled) {
  if (!primary) return -ENODEV;
  if (radio_enabled == !!enabled && (!enabled || netif_running(primary))) return 0;
  rtnl_lock();
  if (!enabled) { radio_enabled = false; dev_close(primary); }
  generation++; snapshot_free();
  int result = enabled ? dev_open(primary, NULL) : 0;
  if (enabled) radio_enabled = result == 0;
  rtnl_unlock(); return result;
}"""
    new_begin_power = """static void flush_aborted_scan(void) {
  if (!primary || !primary->ieee80211_ptr) return;
  struct cfg80211_registered_device *rdev = wiphy_to_rdev(primary->ieee80211_ptr->wiphy);
  wiphy_lock(&rdev->wiphy);
  wiphy_work_cancel(&rdev->wiphy, &rdev->scan_done_wk);
  if (rdev->scan_msg) ___cfg80211_scan_done(rdev, true);
  wiphy_unlock(&rdev->wiphy);
}
int nw_cfg80211_begin_attempt(void) {
  if (!owner || !primary) return -ENOTCONN;
  if (!radio_enabled) return -ERFKILL;
  rtnl_lock(); dev_close(primary); flush_aborted_scan(); generation++; snapshot_free();
  int result = dev_open(primary, NULL); rtnl_unlock();
  return result;
}
int nw_cfg80211_set_power(int enabled) {
  if (!primary) return -ENODEV;
  if (radio_enabled == !!enabled && (!enabled || netif_running(primary))) return 0;
  rtnl_lock();
  if (!enabled) { radio_enabled = false; dev_close(primary); flush_aborted_scan(); }
  generation++; snapshot_free();
  int result = enabled ? dev_open(primary, NULL) : 0;
  if (enabled) radio_enabled = result == 0;
  rtnl_unlock(); return result;
}"""
    # nl80211's scan dump, which snapshot_build() replaces, drops networks not heard for 30 s. Nothing else
    # here does, and past 256 networks heard since start the dump fails: the supplicant cannot join any more.
    old_dump = """    if (!ies || !entry->pub.channel) continue;
    if (count == 256"""
    new_dump = """    if (!ies || !entry->pub.channel) continue;
    if (!atomic_read(&entry->hold) && time_after(jiffies, entry->ts + 30 * HZ)) continue;
    if (count == 256"""
    assert ctrl_src.count(old_scan_band) == 1 and ctrl_src.count(old_begin_power) == 1 and ctrl_src.count(old_dump) == 1
    board_ctrl = patched_dir / ctrl_path.name
    board_ctrl.write_text(ctrl_src.replace(old_scan_band, new_scan_band, 1).replace(old_begin_power, new_begin_power, 1)
                          .replace(old_dump, new_dump, 1))

    wifi_c_path = Path("src/nw_wifi.c")
    wifi_c_src = (MODULE / wifi_c_path).read_text()
    old_head = "void nw_wifi_link_state(char *text, int size) {"
    new_head = "static u32 opd2404_phy_flags, opd2404_phy_bw, opd2404_phy_nss, opd2404_phy_mcs;\nvoid nw_wifi_link_state(char *text, int size) {"
    old_tail = """  struct nw_wifi_status updated; nw_wifi_status_get(&updated);
  snprintf(text, size, "freq %u rssi %d tx %u.%u Mbps flags %x mcs %u nss %u bw-code %u gi %u",
           state.freq_mhz, updated.signal_dbm, rate / 10, rate % 10, info.txrate.flags, info.txrate.mcs,
           info.txrate.nss, info.txrate.bw, info.txrate.he_gi);
}"""
    new_tail = """  __atomic_store_n(&opd2404_phy_flags, (u32)info.txrate.flags, __ATOMIC_RELAXED);
  __atomic_store_n(&opd2404_phy_bw, (u32)info.txrate.bw, __ATOMIC_RELAXED);
  __atomic_store_n(&opd2404_phy_nss, (u32)info.txrate.nss, __ATOMIC_RELAXED);
  __atomic_store_n(&opd2404_phy_mcs, (u32)info.txrate.mcs, __ATOMIC_RELAXED);
  struct nw_wifi_status updated; nw_wifi_status_get(&updated);
  snprintf(text, size, "freq %u rssi %d tx %u.%u Mbps flags %x mcs %u nss %u bw-code %u gi %u",
           state.freq_mhz, updated.signal_dbm, rate / 10, rate % 10, info.txrate.flags, info.txrate.mcs,
           info.txrate.nss, info.txrate.bw, info.txrate.he_gi);
}
void opd2404_wifi_phy_info(uint32_t *flags, uint32_t *bw, uint32_t *nss, uint32_t *mcs) {
  if (flags) *flags = __atomic_load_n(&opd2404_phy_flags, __ATOMIC_RELAXED);
  if (bw)    *bw    = __atomic_load_n(&opd2404_phy_bw, __ATOMIC_RELAXED);
  if (nss)   *nss   = __atomic_load_n(&opd2404_phy_nss, __ATOMIC_RELAXED);
  if (mcs)   *mcs   = __atomic_load_n(&opd2404_phy_mcs, __ATOMIC_RELAXED);
}
unsigned opd2404_wifi_supported_freqs(uint16_t *out_mhz, unsigned max_count) {
  if (!out_mhz || !max_count || !g_hw || !g_hw->wiphy) return 0;
  unsigned n = 0;
  static const enum nl80211_band bands[] = { NL80211_BAND_2GHZ, NL80211_BAND_5GHZ };
  for (unsigned bi = 0; bi < 2 && n < max_count; bi++) {
    struct ieee80211_supported_band *sb = g_hw->wiphy->bands[bands[bi]];
    if (!sb) continue;
    for (int i = 0; i < sb->n_channels && n < max_count; i++) {
      const struct ieee80211_channel *ch = &sb->channels[i];
      if (ch->flags & IEEE80211_CHAN_DISABLED) continue;
      if (ch->center_freq < 2412 || ch->center_freq > 5885) continue;
      out_mhz[n++] = (uint16_t)ch->center_freq;
    }
  }
  return n;
}
int opd2404_wifi_set_country(const char cc[2]) {
  if (!g_hw || !g_hw->wiphy || !cc) return -ENODEV;
  if (cc[0] < 'A' || cc[0] > 'Z' || cc[1] < 'A' || cc[1] > 'Z') return -EINVAL;
  char alpha2[3] = { cc[0], cc[1], 0 };
  return regulatory_hint(g_hw->wiphy, alpha2);
}"""
    assert wifi_c_src.count(old_head) == 1 and wifi_c_src.count(old_tail) == 1
    board_wifi_c = patched_dir / wifi_c_path.name
    board_wifi_c.write_text(wifi_c_src.replace(old_head, new_head, 1).replace(old_tail, new_tail, 1))

    source = RECIPE.read_text()
    source = source.replace("subprocess.run(['bash', str(module / 'tools/fetch-sources.sh')], check=True, stdout=subprocess.DEVNULL)\n", "")
    source = source.replace("subprocess.run(['bash', str(module / 'tools/prepare.sh')], check=True, stdout=subprocess.DEVNULL)\n", "")
    job = "    jobs.append((src, obj, extra))"
    assert source.count(job) == 1
    overrides = (
        f"    if src == module / {rt_path.as_posix()!r}: src = Path({str(board_rt)!r})\n"
        f"    elif src == module / {reg_path.as_posix()!r}: src = Path({str(board_reg)!r})\n"
        f"    elif src == module / {mac_path.as_posix()!r}: src = Path({str(board_mac)!r})\n"
        f"    elif src == module / {dp_peer_path.as_posix()!r}: src = Path({str(board_dp_peer)!r})\n"
        f"    elif src == module / {dp_rx_path.as_posix()!r}: src = Path({str(board_dp_rx)!r})\n"
        f"    elif src == module / {mainline_path.as_posix()!r}: src = Path({str(board_mainline)!r})\n"
        f"    elif src == module / {ctrl_path.as_posix()!r}: src = Path({str(board_ctrl)!r})\n"
        f"    elif src == module / {wifi_c_path.as_posix()!r}: src = Path({str(board_wifi_c)!r})\n"
    )
    source = source.replace(job, overrides + job)
    source = source.replace(
        "keep.add('_nw_wifi_set_platform')",
        "keep.update({'_nw_wifi_set_platform', '_nw_wifi_teardown_pending', '_opd2404_wifi_phy_info', '_opd2404_wifi_supported_freqs', '_opd2404_wifi_set_country'})",
    )
    os.environ.update(UNIXNU_XNU_ARCH="arm64e", UNIXNU_IOS_VERSION="27.0")
    sys.path.insert(0, str(CORE / "scripts"))
    sys.argv = [str(RECIPE), str(MODULE), str(OUTPUT)]
    ns = {"__name__": "__main__", "__file__": str(RECIPE)}
    exec(compile(source, str(RECIPE), "exec"), ns)

    objs = ns["objs"]
    ARCHIVE.unlink(missing_ok=True)
    subprocess.run(["xcrun", "ar", "rcs", str(ARCHIVE), *[str(o) for o in objs]], check=True)
    print(f"[OK] Built {ARCHIVE} ({len(objs)} objects, {ARCHIVE.stat().st_size} bytes)")


if __name__ == "__main__":
    main()
