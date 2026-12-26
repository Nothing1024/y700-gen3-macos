<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# Wave 5C: macOS 27.x (`26C5035r` → `26C62` / GA) Lossless Cutover Readiness Guide

This document defines the exact preflight, verification, and lossless System-window cutover
procedure for upgrading TB321FU (`Lenovo Legion Y700 Gen 3`, SM8650P / Adreno 750v2) from
`macos-27.3-26C5035r` to `macos-27.3-26C62` (or a newer macOS 27.x GA build) **without
erasing `/System/Volumes/Data` or Android `sda16`**.

---

## 1. Prerequisites (Human Gates)

1. **Wave 0.2 Storage Expansion (`sda17` 32 GiB → 150 GiB)** completed or verified intact
   (`PARTN=17`, `PARTNAME=unixnu`, `sda16` Android userdata cleanly shrunk and `e2fsck`/`fsck.f2fs` clean).
2. **Full Backup** of LUN0 primary/backup GPT (`dd if=/dev/block/sda bs=4096 count=64`) and
   important macOS user files before running any `sda17` System stream.
   Record the active slot suffix (`_a` or `_b`) for this device before the upgrade.
   Use that value for `<RECORDED_SLOT>` in both the dry run and the write.
3. **Target IPSW** downloaded and SHA-256 verified inside `UniXNU` upstream profile (`26C62`).

---

## 2. Board & Kernel Artifact Audit (`board.toml` & Fixtures)

Before building `26C62`, regenerate and verify every build-pinned fixture against the new
`kernelcache.decompressed` SHA-256:

| Artifact | Current `26C5035r` Source | Required `26C62` Action |
|---|---|---|
| `KERNELCACHE_SHA` | `scripts/build-tb321fu-macos27.py` | Update to `26C62` decompressed kernelcache SHA-256 |
| ABI JSON fixtures | `scripts/{legacy-display,software-aes,hid-device,ethernet,usb-xdci,usb-xhci}-26C5035r.json` | Regenerate `*-26C62.json` via UniXNU ABI extractor; verify slot counts & PAC diversities |
| `os_overrides` | `board.toml` `[os_overrides."macos-27.3-26C5035r"]` | Add `[os_overrides."macos-27.3-26C62"]` preserving `owned_memory_size = "0x300000000"` (verified 12.00 GiB high-DRAM window), flat-panel ADT overrides (`remove` + `adt.root.string`), and `max_image_bytes = 204480512` |
| `text_fixups` (3 entries) | `board.toml` `text_fixups` (`dyld_shared_cache_arm64e.03` WindowServer BGRA, QuartzCore `clone_update`, `appstoreagent` `MacLaunchServicesCatalog`) | **Disassemble and verify all 3 target instruction bytes + file offsets on `26C62`** before enabling; remove any patch that upstream Apple no longer needs |
| `NativeMetal` plugin | `NativeMetal` Metal plugin + TrustCache | Rebuild against `26C62` `MacOSX.sdk` and verify `NGPUADD2` TrustCache CDHashes |
| `driver_obj_audit.py` | `scripts/driver_obj_audit.py` | Must pass with `errors=0` across all compiled board objects |

---

## 3. Lossless `--preserve-data` System Cutover Procedure

`scripts/stream-tb321fu-sda17-root.py` defaults to `--preserve-data` (fail-safe: it **refuses**
to wipe PersistOverlay or Data superblocks unless `--wipe-data` is explicitly supplied, and
hard-blocks any System image that would exceed `DATA_WINDOW_START_BYTES = 17,603,493,888 B`).

1. **Dry-Run All 12 Live Hardware & GPT Guards (Zero Writes):**
   ```bash
   python3 scripts/stream-tb321fu-sda17-root.py \
     --serial <DEVICE_SERIAL> \
     --image /path/to/26C62/userdata/userdata-root.img \
     --expected-start-512 <SDA17_START_512> \
     --expected-size-512 <SDA17_SIZE_512> \
     --expected-slot "<RECORDED_SLOT>" \
     --preserve-data \
     --dry-run
   ```
2. **Stream New System Window Losslessly (Preserving APFS Data):**
   Remove `--dry-run` only after Step 1 prints `PASS all 12 pre-write guards`. The script
   streams `userdata-root.img` strictly into `[0 .. image_bytes)` of `/dev/block/sda17`,
   skips wiping PersistOverlay/Data, runs `sync`, and performs a full on-device SHA-256
   readback verification.
3. **Pure-RAM Boot Test First (`fastboot -s <SERIAL> boot`):**
   Always validate the newly packed `26C62` `*_live.img` via pure-RAM `fastboot boot`
   before updating any boot workflow. Never touch `boot_a`/`boot_b` or identity partitions.
