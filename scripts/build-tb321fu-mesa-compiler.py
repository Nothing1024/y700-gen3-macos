#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Fetch, patch, and cross-compile Mesa 85fda3b36405 compiler static libraries for NativeMetal V2 (arm64e macOS 27).

`scripts/build-tb321fu-native-metal.py` links 12 pure-compiler static archives (`libfreedreno_ir3.a`, `libnir.a`,
`libfreedreno_layout.a`, `libblake3.a`, etc.) from `../.cache/nm-mesa-macos27-build` (Zero Vulkan / Zero Turnip /
Zero glslang). On a fresh clone those `.cache/` directories do not exist yet; this script bootstraps them
deterministically from upstream Mesa commit `85fda3b36405bcaea8bffc64aa4f2651dc90770d`.
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve()
DEVICE = HERE.parents[1]
UNIXNU = DEVICE.parent

MESA_COMMIT = "85fda3b36405bcaea8bffc64aa4f2651dc90770d"
MESA_URLS = (
    "https://gitlab.freedesktop.org/mesa/mesa.git",
    "https://chromium.googlesource.com/external/gitlab.freedesktop.org/mesa/mesa",
)

DEFAULT_MESA_SRC = UNIXNU / ".cache/nm-mesa-85fda3b36405"
DEFAULT_MESA_BUILD = UNIXNU / ".cache/nm-mesa-macos27-build"
DEFAULT_VENV = UNIXNU / ".cache/nm-mesa-venv"

MESA_COMPILER_LIBS = (
    "src/freedreno/ir3/libfreedreno_ir3.a",
    "src/freedreno/isa/libir3encode.a",
    "src/freedreno/isa/libir3decode.a",
    "src/freedreno/common/libfreedreno_common.a",
    "src/freedreno/fdl/libfreedreno_layout.a",
    "src/compiler/nir/libnir.a",
    "src/compiler/isaspec/libisaspec.a",
    "src/compiler/libcompiler.a",
    "src/util/libmesa_util.a",
    "src/c11/impl/libmesa_util_c11.a",
    "src/util/libmesa_util_simd.a",
    "src/util/blake3/libblake3.a",
)


def clean_env() -> dict[str, str]:
    env = dict(os.environ)
    env.pop("SDKROOT", None)
    for k in list(env):
        if k.startswith(("IR3_", "FD_MESA_", "NIR_", "MESA_SHADER_", "TU_")):
            env.pop(k, None)
    return env


def libs_ready(build_dir: Path) -> bool:
    if not build_dir.is_dir():
        return False
    for rel in MESA_COMPILER_LIBS:
        p = build_dir / rel
        if not p.is_file() or p.stat().st_size == 0:
            return False
    nir = build_dir / "src/compiler/nir/libnir.a"
    return nir.stat().st_size >= 1_000_000


def ensure_mesa_source(mesa_src: Path) -> None:
    mesa_src.parent.mkdir(parents=True, exist_ok=True)
    if not (mesa_src / ".git").exists():
        if mesa_src.exists():
            shutil.rmtree(mesa_src)
        mesa_src.mkdir(parents=True, exist_ok=True)
        subprocess.run(["git", "-C", str(mesa_src), "init", "-q"], check=True)
        fetched = False
        for url in MESA_URLS:
            print(f"[..] Fetching Mesa {MESA_COMMIT[:12]} from {url} ...", flush=True)
            subprocess.run(["git", "-C", str(mesa_src), "remote", "remove", "origin"], capture_output=True)
            subprocess.run(["git", "-C", str(mesa_src), "remote", "add", "origin", url], check=True)
            res = subprocess.run(["git", "-C", str(mesa_src), "fetch", "--depth", "1", "origin", MESA_COMMIT])
            if res.returncode == 0:
                fetched = True
                break
        if not fetched:
            raise SystemExit(f"Failed to fetch Mesa {MESA_COMMIT} from {MESA_URLS}")
        subprocess.run(["git", "-C", str(mesa_src), "checkout", "-q", "FETCH_HEAD"], check=True)

    head = subprocess.check_output(["git", "-C", str(mesa_src), "rev-parse", "HEAD"], text=True).strip()
    if head != MESA_COMMIT:
        raise SystemExit(f"Mesa checkout at {mesa_src} is at {head}, expected {MESA_COMMIT}")

    # Apply deterministic 2-file compiler-only Darwin/freedreno patch:
    #   1) meson.build: enable full NIR/compiler graph when `-Dtools=freedreno` is set (without Vulkan/Gallium)
    #   2) src/util/os_misc.c: guard `_SC_PHYS_PAGES` sysconf path with `&& !DETECT_OS_APPLE`
    mb = mesa_src / "meson.build"
    mb_txt = mb.read_text(encoding="utf-8")
    if "with_tools.contains('freedreno')," not in mb_txt:
        anchor = "with_gfx_compute = [\n"
        if mb_txt.count(anchor) != 1:
            raise SystemExit(f"Unexpected meson.build anchor in {mb}")
        mb.write_text(mb_txt.replace(anchor, anchor + "  with_tools.contains('freedreno'),\n", 1), encoding="utf-8")

    om = mesa_src / "src/util/os_misc.c"
    om_txt = om.read_text(encoding="utf-8")
    if "#if HAVE_SYSCONF && !DETECT_OS_APPLE" not in om_txt:
        if om_txt.count("#if HAVE_SYSCONF\n") < 2:
            raise SystemExit(f"Unexpected HAVE_SYSCONF guards in {om}")
        om.write_text(om_txt.replace("#if HAVE_SYSCONF\n", "#if HAVE_SYSCONF && !DETECT_OS_APPLE\n"), encoding="utf-8")


def ensure_build_tools(venv_dir: Path, env: dict[str, str]) -> tuple[str, dict[str, str]]:
    if not shutil.which("ninja"):
        raise SystemExit("ninja not found (run: brew install ninja)")

    # Bison >= 3.7 is required by Mesa's IR3 parser generator (macOS system /usr/bin/bison is 2.3)
    bison_dir = venv_dir.parent / "nm-mesa-tools/bin"
    bison_dir.mkdir(parents=True, exist_ok=True)
    for cand in (
        "/opt/homebrew/opt/bison/bin/bison",
        "/usr/local/opt/bison/bin/bison",
        shutil.which("bison"),
    ):
        if not cand or not Path(cand).is_file():
            continue
        ver_out = subprocess.check_output([cand, "--version"], text=True)
        m = re.search(r"\b(\d+)\.(\d+)", ver_out)
        if m and (int(m[1]), int(m[2])) >= (3, 7):
            link = bison_dir / "bison"
            target = Path(cand).resolve()
            if not link.exists() or link.resolve() != target:
                link.unlink(missing_ok=True)
                link.symlink_to(target)
            break
    else:
        raise SystemExit("Bison >= 3.7 is required by Mesa IR3 (run: brew install bison)")

    # Ensure meson + mako + pyyaml are available
    meson_bin = venv_dir / "bin/meson"
    if not meson_bin.is_file():
        print(f"[..] Bootstrapping Meson Python virtualenv at {venv_dir} ...", flush=True)
        subprocess.run([sys.executable, "-m", "venv", str(venv_dir)], check=True)
        subprocess.run(
            [str(venv_dir / "bin/pip"), "install", "--quiet", "meson>=1.3", "mako", "pyyaml"],
            check=True,
        )

    out_env = dict(env)
    out_env["PATH"] = f"{bison_dir}:{venv_dir / 'bin'}:{env.get('PATH', '')}"
    return str(meson_bin), out_env


def build_mesa_compiler(mesa_src: Path, mesa_build: Path, venv_dir: Path, force: bool = False) -> None:
    if not force and libs_ready(mesa_build):
        print(f"[OK] Mesa 85fda3b36405 arm64e compiler archives already built at {mesa_build}")
        return

    ensure_mesa_source(mesa_src)
    env = clean_env()
    meson_bin, env = ensure_build_tools(venv_dir, env)

    sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True, env=env).strip()
    find_tool = lambda t: subprocess.check_output(["xcrun", "--sdk", "macosx", "--find", t], text=True, env=env).strip()
    clang = find_tool("clang")
    clangxx = find_tool("clang++")
    ar = find_tool("ar")
    strip = find_tool("strip")

    flags = ["-target", "arm64e-apple-macos27.0", "-isysroot", sdk, "-fstack-protector-strong"]
    mesa_build.mkdir(parents=True, exist_ok=True)
    cross_file = mesa_build.parent / "nm-mesa-macos27.cross"
    cross_file.write_text(
        f"[binaries]\n"
        f"c = {clang!r}\n"
        f"cpp = {clangxx!r}\n"
        f"objc = {clang!r}\n"
        f"ar = {ar!r}\n"
        f"strip = {strip!r}\n"
        f"pkg-config = '/usr/bin/false'\n"
        f"[host_machine]\n"
        f"system = 'darwin'\n"
        f"cpu_family = 'aarch64'\n"
        f"cpu = 'arm64'\n"
        f"endian = 'little'\n"
        f"[properties]\n"
        f"needs_exe_wrapper = true\n"
        f"[built-in options]\n"
        + "".join(f"{k} = {flags!r}\n" for k in ("c_args", "cpp_args", "objc_args", "c_link_args", "cpp_link_args", "objc_link_args")),
        encoding="utf-8",
    )

    # Host CC/CXX for Meson native build-machine code generators (isaspec / nir_algebraic)
    host_env = dict(env, CC="/usr/bin/clang", CXX="/usr/bin/clang++", CFLAGS="", CXXFLAGS="", CPPFLAGS="", LDFLAGS="")
    options = [
        "-Dgallium-drivers=",
        "-Dvulkan-drivers=",
        "-Dtools=freedreno",
        "-Dplatforms=",
        "-Dglx=disabled",
        "-Degl=disabled",
        "-Dgbm=disabled",
        "-Dopengl=false",
        "-Dgles1=disabled",
        "-Dgles2=disabled",
        "-Dllvm=disabled",
        "-Dshared-glapi=disabled",
        "-Dxmlconfig=disabled",
        "-Dshader-cache=disabled",
        "-Dbuild-tests=false",
        "-Dvideo-codecs=",
        "-Dvulkan-layers=",
        "-Dlibunwind=disabled",
        "-Dlmsensors=disabled",
        "-Dvalgrind=disabled",
        "-Dexpat=disabled",
        "-Dzstd=disabled",
        "-Dzlib=enabled",
        "-Dbuildtype=release",
        "-Db_ndebug=true",
    ]
    setup_cmd = [meson_bin, "setup"]
    if (mesa_build / "build.ninja").is_file():
        setup_cmd += ["--reconfigure", "--clearcache"]
    setup_cmd += [str(mesa_build), str(mesa_src), "--wrap-mode=nodownload", "--cross-file", str(cross_file), *options]

    print(f"[..] Configuring Mesa {MESA_COMMIT[:12]} arm64e compiler targets...", flush=True)
    subprocess.run(setup_cmd, env=host_env, check=True)

    print(f"[..] Building {len(MESA_COMPILER_LIBS)} Mesa compiler static archives...", flush=True)
    subprocess.run(["ninja", "-C", str(mesa_build), *MESA_COMPILER_LIBS], env=host_env, check=True)

    if not libs_ready(mesa_build):
        raise SystemExit(f"Mesa build completed but one or more MESA_COMPILER_LIBS failed validation in {mesa_build}")
    print(f"[OK] Built all {len(MESA_COMPILER_LIBS)} Mesa arm64e compiler archives in {mesa_build}")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--mesa-src", type=Path, default=DEFAULT_MESA_SRC)
    ap.add_argument("--mesa-build", type=Path, default=DEFAULT_MESA_BUILD)
    ap.add_argument("--venv", type=Path, default=DEFAULT_VENV)
    ap.add_argument("--force", action="store_true")
    args = ap.parse_args()

    build_mesa_compiler(args.mesa_src.resolve(), args.mesa_build.resolve(), args.venv.resolve(), force=args.force)


if __name__ == "__main__":
    main()
