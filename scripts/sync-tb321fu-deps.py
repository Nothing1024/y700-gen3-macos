#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify or clone/checkout the exact upstream git repositories pinned in `upstream-pins.toml`."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import subprocess
import sys
import tomllib

HERE = Path(__file__).resolve()
REPO = HERE.parents[1]
PINS_FILE = REPO / "upstream-pins.toml"
DEFAULT_WORKSPACE = REPO.parent


def git_head(path: Path) -> str | None:
    if not (path / ".git").exists():
        return None
    try:
        return subprocess.check_output(["git", "-C", str(path), "rev-parse", "HEAD"], text=True, stderr=subprocess.DEVNULL).strip()
    except Exception:
        return None


def git_pinned_upstream_sha(path: Path) -> str | None:
    """If a local checkout was initialized from a tarball snapshot (`pinned <repo>@<40-hex>`), return `<40-hex>`."""
    if not (path / ".git").exists():
        return None
    try:
        subj = subprocess.check_output(
            ["git", "-C", str(path), "log", "-n", "1", "--format=%s"],
            text=True,
            stderr=subprocess.DEVNULL,
        ).strip()
    except Exception:
        return None
    if subj.startswith("pinned ") and "@" in subj:
        cand = subj.rsplit("@", 1)[-1].strip()
        if len(cand) == 40 and all(c in "0123456789abcdef" for c in cand):
            return cand
    return None


def commit_matches(path: Path, expected: str) -> tuple[bool, str | None]:
    cur = git_head(path)
    if cur == expected:
        return True, cur
    snap = git_pinned_upstream_sha(path)
    if snap == expected:
        return True, f"{snap} (snapshot:{(cur or '')[:8]})"
    return False, cur


def clone_or_checkout(url: str, dest: Path, commit: str, mirror: str | None = None) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    if not (dest / ".git").exists():
        urls = [u for u in (url, mirror) if u]
        cloned = False
        for candidate in urls:
            print(f"[..] Cloning {candidate} -> {dest} ...", flush=True)
            res = subprocess.run(["git", "clone", candidate, str(dest)])
            if res.returncode == 0:
                cloned = True
                break
        if not cloned:
            raise SystemExit(f"Failed to clone {url} into {dest}")

    cur = git_head(dest)
    if cur == commit:
        return
    res = subprocess.run(["git", "-C", str(dest), "cat-file", "-e", f"{commit}^{{commit}}"], capture_output=True)
    if res.returncode != 0:
        subprocess.run(["git", "-C", str(dest), "fetch", "origin", commit], check=False)
        subprocess.run(["git", "-C", str(dest), "fetch", "--all", "--tags"], check=False)
    subprocess.run(["git", "-C", str(dest), "checkout", commit], check=True)


def check_workspace(workspace: Path, pins_data: dict) -> tuple[bool, list[dict]]:
    rows: list[dict] = []
    all_ok = True
    for entry in pins_data.get("repo", []):
        if entry.get("optional_in_check"):
            dest = workspace / entry["path"]
            cur = git_head(dest)
            ok = cur in (None, entry["commit"])
            rows.append({
                "name": entry["name"],
                "path": entry["path"],
                "expected": entry["commit"],
                "actual": cur or "(auto-bootstrapped on demand)",
                "ok": ok,
            })
            if not ok:
                all_ok = False
            continue

        dest = workspace / entry["path"]
        ok, cur = commit_matches(dest, entry["commit"])
        if not ok:
            all_ok = False
        sub_results = []
        for sub in entry.get("submodules", []):
            sub_dir = dest / sub["path"]
            sub_ok, sub_cur = commit_matches(sub_dir, sub["commit"])
            if not sub_ok:
                all_ok = False
            sub_results.append({
                "path": sub["path"],
                "expected": sub["commit"],
                "actual": sub_cur,
                "ok": sub_ok,
            })
            if sub["path"] == "Mu_Basecore":
                # Look for the source BaseTools includes, not .git: a tarball snapshot has no nested .git
                brotli = "Mu_Basecore/BaseTools/Source/C/BrotliCompress/brotli"
                brotli_ok = (dest / brotli / "c/common/constants.h").is_file()
                expected, actual = "present", "present" if brotli_ok else None
                if brotli_ok and sub_cur == sub["commit"] and (dest / brotli / ".git").exists():
                    # Real checkouts only: brotli must match the commit recorded in Mu_Basecore
                    expected = subprocess.check_output(["git", "-C", str(sub_dir), "rev-parse", "HEAD:BaseTools/Source/C/BrotliCompress/brotli"], text=True).strip()
                    brotli_ok, actual = commit_matches(dest / brotli, expected)
                if not brotli_ok:
                    all_ok = False
                sub_results.append({
                    "path": brotli,
                    "expected": expected,
                    "actual": actual,
                    "ok": brotli_ok,
                })
        rows.append({
            "name": entry["name"],
            "path": entry["path"],
            "expected": entry["commit"],
            "actual": cur,
            "ok": ok,
            "submodules": sub_results,
        })
    return all_ok, rows


def sync_workspace(workspace: Path, pins_data: dict, include_optional: bool = False) -> None:
    for entry in pins_data.get("repo", []):
        if entry.get("optional_in_check") and not include_optional:
            continue
        dest = workspace / entry["path"]
        clone_or_checkout(entry["git"], dest, entry["commit"], mirror=entry.get("mirror"))
        if entry.get("submodules"):
            sub_paths = [sub["path"] for sub in entry["submodules"]]
            subprocess.run(["git", "-C", str(dest), "submodule", "update", "--init", "--", *sub_paths], check=True)
            for sub in entry["submodules"]:
                sub_dir = dest / sub["path"]
                sub_ok, _ = commit_matches(sub_dir, sub["commit"])
                if sub.get("git") and not (sub_dir / ".git").exists():
                    clone_or_checkout(sub["git"], sub_dir, sub["commit"])
                elif not sub_ok:
                    subprocess.run(["git", "-C", str(sub_dir), "fetch", "origin", sub["commit"]], check=False)
                    subprocess.run(["git", "-C", str(sub_dir), "checkout", sub["commit"]], check=True)
                if sub["path"] == "Mu_Basecore":
                    # BaseTools does not build without this nested submodule; it needs no other
                    subprocess.run(["git", "-C", str(sub_dir), "submodule", "update", "--init", "--", "BaseTools/Source/C/BrotliCompress/brotli"], check=True)
        print(f"[OK] {entry['name']} @ {entry['commit'][:12]} ({dest})")

    # Overlay shipped TB321FU UEFI board package into mu-silicium
    uefi_helper = HERE.with_name("build-tb321fu-uefi.py")
    if uefi_helper.is_file() and (workspace / "mu-silicium/Silicon/Qualcomm").is_dir():
        subprocess.run([sys.executable, str(uefi_helper), "--uefi-dir", str(workspace / "mu-silicium"), "--sync-only"], check=True)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--workspace", type=Path, default=DEFAULT_WORKSPACE, help="Parent workspace directory (default: ..)")
    ap.add_argument("--check", action="store_true", help="Read-only check of local checkouts against upstream-pins.toml")
    ap.add_argument("--sync", action="store_true", help="Clone missing repositories, check out pinned commits, and overlay tb321fuPkg")
    ap.add_argument("--include-optional", action="store_true", help="With --sync, also clone optional pinned repositories (e.g. metal2adreno)")
    ap.add_argument("--json", action="store_true", help="Print JSON summary")
    args = ap.parse_args()

    pins_data = tomllib.loads(PINS_FILE.read_text(encoding="utf-8"))
    workspace = args.workspace.resolve()

    if args.sync:
        sync_workspace(workspace, pins_data, include_optional=args.include_optional)

    ok, rows = check_workspace(workspace, pins_data)
    if args.json:
        print(json.dumps({"ok": ok, "workspace": str(workspace), "repos": rows}, indent=2))
    else:
        for r in rows:
            status = "OK  " if r["ok"] else "MISS"
            act = (r["actual"] or "MISSING")[:12]
            print(f"[{status}] {r['name']:22s} ({r['path']:26s}) expected={r['expected'][:12]} actual={act}")
            for sub in r.get("submodules", []):
                s_st = "OK  " if sub["ok"] else "MISS"
                s_act = (sub["actual"] or "MISSING")[:12]
                print(f"       └─ [{s_st}] {sub['path']:22s} expected={sub['expected'][:12]} actual={s_act}")

    if not ok:
        raise SystemExit(1)


if __name__ == "__main__":
    main()
