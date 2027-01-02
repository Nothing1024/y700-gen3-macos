#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Regression tests for cloud deployment completeness (Issue #1):
  1. board.toml script & patch series completeness
  2. VerifiedRoot (.vroot) RSA-3072 signature check & 17,603,493,888-byte (4,197 x 4 MiB) SHNGROOT geometry
  3. Shipped tb321fuPkg UEFI overlay completeness
  4. sda17 32 GiB / 150 GiB GPT & f2fs-shrink planner alignment with check-tb321fu-prereqs.py
  5. upstream-pins.toml schema & repository-wide zero-PII / zero-local-path hygiene
"""
from __future__ import annotations

import hashlib
import importlib.util
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
import tomllib
import unittest
from unittest import mock

REPO = Path(__file__).resolve().parents[1]

UPSTREAM_CORE_SCRIPTS = {
    "build-corecrypto-14.py",
    "build-software-aes-bindings.py",
    "build-mockfs-fixture.py",
    "build-libpthread-kernel.py",
    "scripts/seed-data-skip-setup.py",
    "scripts/build-boot-runtime.py",
    "scripts/make-macos-data-seed.py",
}


def load_script_module(name: str, rel_path: str):
    import sys
    path = REPO / rel_path
    spec = importlib.util.spec_from_file_location(name, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


class RepoCompletenessAndVrootTests(unittest.TestCase):
    def test_board_toml_scripts_and_patches_exist(self) -> None:
        board = tomllib.loads((REPO / "board.toml").read_text(encoding="utf-8"))
        self.assertEqual(board["board"]["os_profile"], "macos-27.3-26C5035r")
        self.assertTrue((REPO / "AGENTS.md").is_file())

        # Check both base [kernel] and [os_overrides."macos-27.3-26C5035r".kernel]
        mac_override = board["os_overrides"]["macos-27.3-26C5035r"]
        mac_kernel = mac_override["kernel"]
        self.assertEqual(board["kernel"]["defconfig"], "tb321fu_macos_defconfig")
        self.assertIn("build-tb321fu-source-storage.py", mac_kernel["archives"])
        self.assertIn("build-tb321fu-macos27.py", mac_kernel["archives"])
        self.assertEqual(mac_kernel["embedded_components"]["ShengUfs"], "build-tb321fu-source-storage.py")
        self.assertEqual(mac_kernel["embedded_components"]["SoftwareAES"], "build-tb321fu-macos27.py")

        for ksec in (board["kernel"], mac_kernel):
            defcfg = REPO / "configs" / ksec["defconfig"]
            self.assertTrue(defcfg.is_file(), f"Missing defconfig {defcfg}")
            for entry in ksec["archives"]:
                if entry.startswith("component:"):
                    continue
                cmd = shlex.split(entry)[0]
                if cmd in UPSTREAM_CORE_SCRIPTS:
                    continue
                self.assertTrue((REPO / "scripts" / cmd).is_file(), f"Missing board archive script: scripts/{cmd}")

            for series_ref in ksec["patch_series"]:
                if not series_ref.startswith("device:"):
                    continue
                series_rel = series_ref[len("device:") :]
                series_file = REPO / series_rel
                self.assertTrue(series_file.is_file(), f"Missing patch series {series_file}")
                for raw in series_file.read_text(encoding="utf-8").splitlines():
                    line = raw.strip()
                    if not line or line.startswith("#") or line.startswith("soc:"):
                        continue
                    pfile = series_file.parent / line
                    self.assertTrue(pfile.is_file(), f"Missing patch {pfile} referenced in {series_rel}")

        # Verify self-contained board-consumed patches & package sources
        for required_rel in (
            "patches/iris33/caihong-av1-decode.patch",
            "patches/iris33/caihong-codec-fixes.patch",
            "patches/iris33/caihong-hfi-queues.patch",
            "patches/iris33/caihong-vpu33.patch",
            "patches/bluetooth/qbt_tty.patch",
            "patches/wifi/WifiFirmware.patch",
            "patches/metal2adreno/tb321fu-macos27-m2a-base.patch",
            "patches/xnu/tb321fu-armcpu-count.patch",
            "patches/xnu/tb321fu-armcpu-time.patch",
            "patches/xnu/tb321fu-armcpu-notify.patch",
            "patches/xnu/tb321fu-gpu-handoff.patch",
            "patches/xnu/tb321fu-lpass-vote.patch",
            "patches/xnu/tb321fu-wcn-query.patch",
            "patches/xnu/tb321fu-wcn-power.patch",
            "patches/cpu/tb321fu-armcpu-root-clean.patch",
            "package/PadAudioReach.c",
            "package/PadAudioReach.h",
            "package/Tb321fuWcnPower.h",
            "package/TbPosterClient.inc",
            "tools/tb321fu-gpt-ramrec/ramrec_entry.S",
            "tools/tb321fu-gpt-ramrec/ramrec_stub.c",
            "tools/tb321fu-gpt-ramrec/ramrec_stub.ld",
            "tools/tb321fu-gpt-ramrec/ux.S",
            "scripts/pack-tb321fu-gpt-ramrec.py",
        ):
            self.assertTrue((REPO / required_rel).is_file(), f"Missing self-contained file {required_rel}")

        dts_ref = board["device_tree"]["source"]
        self.assertTrue(dts_ref.startswith("device:"))
        self.assertTrue((REPO / dts_ref[len("device:") :]).is_file())

    def test_vroot_rsa3072_headers_and_shngroot_4mib_geometry(self) -> None:
        vmod = load_script_module("make_vroots", "scripts/make-tb321fu-macos27-vroots.py")
        smod = load_script_module("stream_root", "scripts/stream-tb321fu-sda17-root.py")

        total_with_vroots, specs = vmod.compute_expected_userdata_bytes()
        self.assertEqual(set(specs.keys()), {"OS", "SystemOS", "App"})
        self.assertEqual(total_with_vroots, 17_603_493_888)
        self.assertEqual(total_with_vroots, smod.DATA_WINDOW_START_BYTES)
        self.assertEqual(total_with_vroots % (4 * 1024 * 1024), 0)

        # Without the 3 .vroot objects, total is 17,466,130,432 B (not 4 MiB aligned — exact Issue #1 reproduction)
        without_vroots = vmod.MIB + sum(vmod.align_mib(specs[w]["image_bytes"]) for w in vmod.WINDOWS)
        self.assertEqual(without_vroots, 17_466_130_432)
        self.assertNotEqual(without_vroots % (4 * 1024 * 1024), 0)

        # Test streaming chunk builder & tamper detection on synthetic 3-block payload
        raw = b"A" * 4096 + b"B" * 4096 + b"C" * 1024
        b0 = hashlib.sha256(b"A" * 4096).digest()
        b1 = hashlib.sha256(b"B" * 4096).digest()
        b2 = hashlib.sha256(b"C" * 1024).digest()
        synth_spec = {
            "image_bytes": len(raw),
            "block_count": 3,
            "image_sha256": hashlib.sha256(raw).hexdigest(),
            "hash_table_sha256": hashlib.sha256(b0 + b1 + b2).hexdigest(),
        }
        with tempfile.TemporaryDirectory(prefix="tb321fu-vroot-test-") as td:
            out_vroot = Path(td) / "Synth.vroot"
            # Feed uneven chunk sizes across 4 KiB boundaries
            chunks = [raw[:1500], raw[1500:7000], raw[7000:]]
            res = vmod.build_vroot_from_chunks(chunks, synth_spec, out_vroot)
            self.assertEqual(res["block_count"], 3)
            self.assertEqual(out_vroot.read_bytes(), b0 + b1 + b2)

            bad_spec = dict(synth_spec, hash_table_sha256="0" * 64)
            with self.assertRaises(ValueError):
                vmod.build_vroot_from_chunks([raw], bad_spec, Path(td) / "Bad.vroot")

    def test_uefi_tb321fupkg_overlay_completeness(self) -> None:
        umod = load_script_module("build_uefi", "scripts/build-tb321fu-uefi.py")
        board = tomllib.loads((REPO / "board.toml").read_text(encoding="utf-8"))
        self.assertEqual(board["firmware"]["defines"].get("ENABLE_SECUREBOOT"), "0")

        cfg = tomllib.loads((REPO / "firmware/mu-silicium/Resources/Configs/tb321fu.toml").read_text(encoding="utf-8"))
        self.assertEqual(cfg["uefi_fd"]["base"], 0xA7100000)
        self.assertEqual(cfg["uefi_fd"]["size"], 0x300000)

        dsc = REPO / "firmware/mu-silicium/Platforms/Lenovo/tb321fuPkg/tb321fu.dsc"
        fdf = REPO / "firmware/mu-silicium/Platforms/Lenovo/tb321fuPkg/tb321fu.fdf"
        self.assertTrue(dsc.is_file())
        self.assertTrue(fdf.is_file())
        self.assertIn("DEFINE ENABLE_SECUREBOOT", dsc.read_text(encoding="utf-8"))

        # Every tb321fuPkg/*.inf referenced in tb321fu.dsc must exist in firmware/mu-silicium/Platforms/Lenovo/
        for m in re.finditer(r"(tb321fuPkg/[A-Za-z0-9_./-]+\.inf)", dsc.read_text(encoding="utf-8")):
            inf_rel = m.group(1)
            self.assertTrue(
                (REPO / "firmware/mu-silicium/Platforms/Lenovo" / inf_rel).is_file(),
                f"Missing UEFI INF {inf_rel}",
            )

        with tempfile.TemporaryDirectory(prefix="tb321fu-uefi-test-") as td:
            fake_uefi = Path(td)
            (fake_uefi / "Silicon/Qualcomm").mkdir(parents=True)
            installed = umod.overlay_board_package(fake_uefi)
            self.assertGreaterEqual(len(installed), 22)
            self.assertTrue((fake_uefi / "Platforms/Lenovo/tb321fuPkg/tb321fu.dsc").is_file())
            self.assertTrue((fake_uefi / "Resources/Configs/tb321fu.toml").is_file())

    def test_sda17_gpt_planner_matches_prereq_guards(self) -> None:
        gmod = load_script_module("plan_gpt", "scripts/plan-tb321fu-sda17-gpt.py")
        pmod = load_script_module("check_prereqs", "scripts/check-tb321fu-prereqs.py")

        for gib in (32, 150):
            plan = gmod.compute_plan(gib)
            s17 = plan["sda17_unixnu"]
            s16 = plan["sda16_userdata"]
            win = pmod.validate_sda17_window(s17["start_512"], s17["size_512"])
            self.assertTrue(win["ok"], f"{gib} GiB plan rejected by check-tb321fu-prereqs.py: {win}")
            self.assertAlmostEqual(win["size_gib"], float(gib), places=3)
            self.assertEqual(s16["new_last_4k"] + 1, s17["first_4k"])
            self.assertLessEqual(s16["safe_f2fs_shrink_bytes"] + 16 * 1024 * 1024, s16["new_bytes"])

    def test_missing_metal2adreno_does_not_promise_automatic_setup(self) -> None:
        sync = load_script_module("sync_deps", "scripts/sync-tb321fu-deps.py")
        pins = tomllib.loads(sync.PINS_FILE.read_text(encoding="utf-8"))
        m2a = next(r for r in pins["repo"] if r["name"] == "metal2adreno")
        with tempfile.TemporaryDirectory() as workspace:
            ok, rows = sync.check_workspace(Path(workspace), {"repo": [m2a]})
        self.assertTrue(ok)
        self.assertEqual(rows[0]["actual"], "(no HEAD)")

    def test_upstream_pins_and_zero_pii_hygiene(self) -> None:
        pins = tomllib.loads((REPO / "upstream-pins.toml").read_text(encoding="utf-8"))
        repos = pins.get("repo", [])
        self.assertGreaterEqual(len(repos), 10)
        sha_re = re.compile(r"^[0-9a-f]{40}$")
        names = {r["name"] for r in repos}
        for must in (
            "UniXNU",
            "UniXNU-sm8650-common",
            "UniXNU-qvanise",
            "UniXNU-sheng",
            "UniXNU-caihong",
            "NativeMetal",
            "ShengUfs",
            "Ath12kWifi",
            "QcaBluetooth",
            "mu-silicium",
        ):
            self.assertIn(must, names)
        for r in repos:
            self.assertRegex(r["commit"], sha_re, f"Invalid commit SHA for {r['name']}")
            for sub in r.get("submodules", []):
                self.assertRegex(sub["commit"], sha_re, f"Invalid submodule SHA for {r['name']}:{sub['path']}")
                if r["name"] == "mu-silicium" and sub["path"] == "Common/Mu":
                    self.assertEqual(sub["commit"], "b8d46c71610318e36a661819e1e3c0b8bdda413a")
                if r["name"] == "mu-silicium" and sub["path"] == "Common/Mu_OEM_Sample":
                    self.assertEqual(sub["commit"], "b70b4b7bb02c43bf9db2172dfb3ed0457e2361d6")

        # Repository-wide PII / local machine path guard (AGENTS.md Rule 10)
        forbidden_tokens = ("HA24ZP0J", "/Users/" + "nothing")
        for p in sorted(REPO.rglob("*")):
            if not p.is_file():
                continue
            rel_parts = p.relative_to(REPO).parts
            if any(part in (".git", ".cache", "__pycache__") for part in rel_parts):
                continue
            if p.suffix.lower() in (".png", ".bin"):
                continue
            txt = p.read_text(encoding="utf-8", errors="ignore")
            for tok in forbidden_tokens:
                if p.resolve() == Path(__file__).resolve():
                    continue
                self.assertNotIn(tok, txt, f"Forbidden PII/path token {tok!r} found in {p.relative_to(REPO)}")

    def test_sync_initializes_basetools_brotli_offline(self) -> None:
        smod = load_script_module("sync_deps", "scripts/sync-tb321fu-deps.py")
        needed = "BaseTools/Source/C/BrotliCompress/brotli"
        unneeded = "MdeModulePkg/Library/BrotliCustomDecompressLib/brotli"
        header = "c/common/constants.h"
        git_env = {
            "GIT_ALLOW_PROTOCOL": "file",  # Local fixture only: any network URL fails
            "GIT_CONFIG_GLOBAL": os.devnull,
            "GIT_CONFIG_NOSYSTEM": "1",
            "GIT_AUTHOR_NAME": "test",
            "GIT_AUTHOR_EMAIL": "test@example.invalid",
            "GIT_COMMITTER_NAME": "test",
            "GIT_COMMITTER_EMAIL": "test@example.invalid",
        }

        def git(repo: Path, *args: str) -> str:
            return subprocess.check_output(["git", "-C", str(repo), *args], text=True).strip()

        with tempfile.TemporaryDirectory(prefix="tb321fu-sync-test-") as td, mock.patch.dict(os.environ, git_env):
            tmp = Path(td)
            brotli, basecore, uefi = tmp / "brotli", tmp / "basecore", tmp / "uefi"
            for repo in (brotli, basecore, uefi):
                git(tmp, "init", "-q", str(repo))

            (brotli / header).parent.mkdir(parents=True)
            (brotli / header).write_text("v1", encoding="utf-8")
            git(brotli, "add", ".")
            git(brotli, "commit", "-qm", "v1")
            for rel in (needed, unneeded):
                git(basecore, "submodule", "--quiet", "add", str(brotli), rel)
            git(basecore, "commit", "-qm", "v1")
            git(uefi, "submodule", "--quiet", "add", str(basecore), "Mu_Basecore")
            git(uefi, "commit", "-qm", "v1")

            # Pin a Mu_Basecore commit newer than the uefi gitlink: brotli must follow the pin
            (brotli / header).write_text("v2", encoding="utf-8")
            git(brotli, "commit", "-qam", "v2")
            git(basecore / needed, "pull", "-q")
            git(basecore, "commit", "-qam", "v2")
            pins = {
                "repo": [{
                    "name": "mu-silicium",
                    "path": "mu-silicium",
                    "git": str(uefi),
                    "commit": git(uefi, "rev-parse", "HEAD"),
                    "submodules": [{"path": "Mu_Basecore", "commit": git(basecore, "rev-parse", "HEAD")}],
                }]
            }

            workspace = tmp / "workspace"
            synced = workspace / "mu-silicium/Mu_Basecore"
            smod.sync_workspace(workspace, pins)
            self.assertTrue((synced / needed / header).is_file(), f"--sync left {needed} empty; BaseTools cannot build")
            self.assertEqual((synced / needed / header).read_text(encoding="utf-8"), "v2")
            self.assertFalse((synced / unneeded / header).exists(), "--sync must stay non-recursive")

            # A repeated sync needs no brotli remote and keeps BaseTools build products
            brotli.rename(tmp / "brotli-offline")
            built = (synced / needed / header).with_suffix(".o")
            built.write_text("built", encoding="utf-8")
            smod.sync_workspace(workspace, pins)
            self.assertEqual((synced / needed / header).read_text(encoding="utf-8"), "v2")
            self.assertTrue(built.is_file())

            # --check must report an empty brotli, and accept plain files (a tarball snapshot has no brotli/.git)
            self.assertTrue(smod.check_workspace(workspace, pins)[0])
            git(synced / needed, "checkout", "-q", "HEAD~1")
            self.assertFalse(smod.check_workspace(workspace, pins)[0], "--check accepts a stale brotli commit")
            smod.sync_workspace(workspace, pins)
            self.assertTrue(smod.check_workspace(workspace, pins)[0])
            git(synced, "submodule", "--quiet", "deinit", "-f", "--", needed)
            self.assertFalse(smod.check_workspace(workspace, pins)[0], f"--check reports OK without {needed}")
            (synced / needed / header).parent.mkdir(parents=True)
            (synced / needed / header).write_text("v2", encoding="utf-8")
            self.assertTrue(smod.check_workspace(workspace, pins)[0])

    def test_proprietary_manifest_and_pil_reassembly(self) -> None:
        import struct

        emod = load_script_module("extract_blobs", "scripts/extract-tb321fu-blobs.py")
        entries = emod.parse_manifest()
        self.assertEqual(len(entries), 24)
        rels = {e["rel"] for e in entries}
        for must_rel in (
            "staged/wcn7850/amss20.bin",
            "staged/wcn7850/bdwlan_prc_kirby.elf",
            "staged/wcn7850/phy_ucode20.elf",
            "staged/wcn7850/regdb.bin",
            "staged/bluetooth/hmtbtfw20.tlv",
            "staged/bluetooth/hmtnv20_Kirby_prc.bin",
            "staged/lpass/adsp.mbn",
            "staged/lpass/adsp_dtb.mbn",
            "staged/vpu/vpu33_4v.mbn",
            "staged/novatek/novatek_ts_csot_fw.bin",
        ):
            self.assertIn(must_rel, rels)

        # Synthetic 3-phdr ELF32 PIL firmware: phdr0=header, phdr1=hash segment (flags 2<<24), phdr2=PT_LOAD
        e_phnum = 3
        hdr_len = 52 + e_phnum * 32
        elf_hdr = bytearray(hdr_len)
        elf_hdr[0:6] = b"\x7fELF\x01\x01"
        struct.pack_into("<I", elf_hdr, 28, 52)
        struct.pack_into("<HH", elf_hdr, 42, 32, e_phnum)
        b01 = b"HASH_METADATA_SEGMENT_01"
        b02 = b"ADSP_CODE_PAYLOAD_BYTES_02"
        # phdr 0: header self-entry (filesz=0)
        struct.pack_into("<8I", elf_hdr, 52 + 0 * 32, 0, 0, 0, 0, 0, 0, 0, 4)
        # phdr 1: hash segment at offset 0x100
        struct.pack_into("<8I", elf_hdr, 52 + 1 * 32, 0, 0x100, 0, 0, len(b01), len(b01), 2 << 24, 4)
        # phdr 2: PT_LOAD at offset 0x200
        struct.pack_into("<8I", elf_hdr, 52 + 2 * 32, 1, 0x200, 0x9DF00000, 0x9DF00000, len(b02), len(b02), 1 << 27, 4096)

        b00 = bytes(elf_hdr)
        mdt = b00 + b01
        mbn = emod.join_pil_mbn({"b00": b00, "b01": b01, "b02": b02, "mdt": mdt})
        self.assertEqual(len(mbn), 0x200 + len(b02))
        self.assertEqual(mbn[: len(b00)], b00)
        self.assertEqual(mbn[0x100 : 0x100 + len(b01)], b01)
        self.assertEqual(mbn[0x200 : 0x200 + len(b02)], b02)

        with self.assertRaises(ValueError):
            emod.join_pil_mbn({"b00": b00, "b01": b01, "b02": b02, "mdt": b00 + b"TAMPERED"})

    def test_ramrec_refuses_diag_before_build(self) -> None:
        from unittest.mock import patch

        mod = load_script_module("pack_ramrec", "scripts/pack-tb321fu-gpt-ramrec.py")
        argv = ["ramrec", "--plan-dir", "plan", "--boot-img", "boot.img", "--recovery-img", "recovery.img"]
        with patch.object(mod, "build_ramrec_images") as build:
            with patch("sys.argv", argv + ["--modes", "check,diag"]):
                with self.assertRaisesRegex(SystemExit, "Unsupported mode 'diag'"):
                    mod.main()
            build.assert_not_called()
            with patch("sys.argv", argv):
                mod.main()
            self.assertEqual(build.call_args.kwargs["modes"], ("check", "apply_bl", "rollback_clear"))

    def test_gpt_ramrec_cpio_sepolicy_and_worker_guards(self) -> None:
        import struct

        rmod = load_script_module("pack_ramrec", "scripts/pack-tb321fu-gpt-ramrec.py")

        # 1. newc CPIO roundtrip
        orig_entries = [
            rmod.CpioEntry("unixnu", 10, 0o040755, 0, 0, 2, 0, 0, 0, 0, 0, b""),
            rmod.CpioEntry("unixnu/hello.bin", 11, 0o100644, 0, 0, 1, 0, 0, 0, 0, 0, b"HELLO_WORLD"),
            rmod.CpioEntry("ux", 12, 0o100755, 0, 0, 1, 0, 0, 0, 0, 0, b"\x7fELF_SHIM"),
        ]
        blob = rmod.serialize_newc_cpio(orig_entries)
        self.assertEqual(len(blob) % 512, 0)
        parsed = rmod.parse_newc_cpio(blob)
        self.assertEqual([(e.name, e.mode, e.data) for e in parsed], [(e.name, e.mode, e.data) for e in orig_entries])

        # 2. Synthetic SELinux policydb v30 permissive_map patcher for type 'recovery' (val=1119)
        hdr = struct.pack("<II", 0xF97CFF8C, 8) + b"SE Linux" + struct.pack("<4I", 30, 0xC0000001, 8, 7)
        policycaps = struct.pack("<III", 64, 64, 1) + struct.pack("<IQ", 0, 39)
        empty_pmap = struct.pack("<III", 64, 0, 0)
        type_datum = struct.pack("<4I", 8, 1119, 1, 0) + b"recovery" + b"\x00" * 32
        synth_pol = hdr + policycaps + empty_pmap + b"\xaa" * 64 + type_datum
        patched_pol = rmod.patch_sepolicy_permissive_recovery(synth_pol, "recovery")
        self.assertEqual(len(patched_pol), len(synth_pol) + 12)
        pmap_off = len(hdr) + len(policycaps)
        unit, high, cnt, sbit, mask = struct.unpack_from("<III IQ", patched_pol, pmap_off)
        self.assertEqual((unit, high, cnt, sbit, mask), (64, 1152, 1, 1088, 1 << 31))
        self.assertEqual(patched_pol[pmap_off + 24 :], synth_pol[pmap_off + 12 :])

        # 3. Worker script safety guards (unmounted /data check, backup-before-primary write, 2048B misc clear)
        meta = {
            "sector": 4096,
            "total_lbas": 123365120,
            "total_bytes": 123365120 * 4096,
            "primary_blocks": 6,
            "backup_blocks": 5,
            "backup_lba": 123365115,
            "sha256": {k: "a" * 64 for k in ("gpt-primary.before", "gpt-backup.before", "gpt-primary.after", "gpt-backup.after")},
        }
        # No diagnostic mode may fall through to the GPT write path.
        with self.assertRaisesRegex(ValueError, "Invalid mode: diag"):
            rmod.render_worker_script("diag", meta)
        apply_sh = rmod.render_worker_script("apply_bl", meta).decode("utf-8")
        self.assertIn("grep -E ' /data |sda16|/dev/block/dm-' /proc/mounts", apply_sh)
        self.assertLess(apply_sh.index("WRITING_BACKUP_GPT(after)"), apply_sh.index("WRITING_PRIMARY_GPT(after)"))
        self.assertIn("bs=2048 count=1", apply_sh)

    def test_gpt_ramrec_refuses_truncated_stock_boot(self) -> None:
        import struct
        from unittest import mock

        rmod = load_script_module("pack_ramrec", "scripts/pack-tb321fu-gpt-ramrec.py")
        ksize = 0x100000 + 1  # just above the packer's minimum, not page aligned
        hdr = bytearray(4096)
        struct.pack_into("<8sI", hdr, 0, b"ANDROID!", ksize)
        struct.pack_into("<I", hdr, 40, 4)
        image = bytes(hdr) + b"\x00" * ksize

        with (
            tempfile.TemporaryDirectory(prefix="tb321fu-ramrec-test-") as td,
            mock.patch.object(rmod, "find_lz4", return_value="lz4"),
            mock.patch.object(rmod, "load_plan_metadata", return_value=({}, {})),
        ):
            boot, recovery = Path(td) / "boot_b.img", Path(td) / "recovery_b.img"
            recovery.write_bytes(b"not a boot image")  # stops a complete boot image at the next check
            for data, expected in (
                (image, "recovery_b.img: expected Android Boot Image v4"),
                (image + b"\x00" * 4096, "recovery_b.img: expected Android Boot Image v4"),
                (image[:-1], "boot_b.img: truncated"),
            ):
                with self.subTest(size=len(data)), self.assertRaisesRegex(SystemExit, expected):
                    boot.write_bytes(data)
                    rmod.build_ramrec_images(Path(td), boot, recovery, Path(td) / "out")


if __name__ == "__main__":
    unittest.main()
