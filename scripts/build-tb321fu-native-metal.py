#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build UniXNU/NativeMetal (NativeAdrenoMetal.bundle) for TB321FU macOS 27.3 (arm64e, 4 KiB pages).

Zero metal2vulkan, zero Vulkan/Turnip runtime, zero libLLVM, zero RustPacBoundary:
  - objc/NativeAdrenoMetalV2 : arm64e Objective-C++ IOGPUMetalDevice plugin
  - cpp/air-to-nir           : Direct Apple AIR -> Mesa NIR -> Adreno 750v2 IR3 compiler + Format-v3 cache
  - rust/native-metal-v2-ffi : Checked C ABI bridge + metal-plan + backend-xnu-adreno
                               (PAC-authenticated via tools/rust_arm64e_pac.cpp + LLVM llc)
  - cpp/pm4-a740             : Adreno 750v2 (0x43051401) PM4 command-stream emitter (GMEM + UBWC4 + Sysmem)
  - Mesa 85fda3b36405        : Compiler-only static archives (libfreedreno_ir3.a + libnir.a + util)
"""
from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve()
DEVICE = HERE.parents[1]
UNIXNU = DEVICE.parent

DEFAULT_NATIVE_METAL = UNIXNU / "refs/NativeMetal"
DEFAULT_MESA_SRC = UNIXNU / ".cache/nm-mesa-85fda3b36405"
DEFAULT_MESA_BUILD = UNIXNU / ".cache/nm-mesa-macos27-build"
DEFAULT_STAGE = DEVICE / ".cache/nm-macos27"
DEFAULT_OUT = DEVICE / ".cache/nm-macos27/out"

MESA_COMPILER_LIBS = [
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
]

PM4_SOURCES = (
    "descriptors_a740.cpp",
    "emitter.cpp",
    "gmem_a740.cpp",
    "ib_writer.cpp",
    "sysmem_3d.cpp",
    "ubwc_a740.cpp",
)

AIR_SOURCES = (
    "mtlb_parser.cpp",
    "bitcode_reader.cpp",
    "air_metadata.cpp",
    "air_to_nir.cpp",
    "ir3_pipeline.cpp",
    "air_to_nir_cabi.cpp",
    "air_cache.cpp",
)


def sha_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run_capture(cmd: list[str], env: dict[str, str] | None = None) -> str:
    return subprocess.check_output(cmd, env=env, text=True).strip()


def find_homebrew_llvm() -> Path:
    for cand in (Path("/opt/homebrew/opt/llvm"), Path("/usr/local/opt/llvm")):
        if (cand / "bin/llc").is_file() and (cand / "include/llvm/IR/Module.h").is_file():
            return cand
    raise SystemExit("Homebrew LLVM (with headers + libLLVM + llc) not found under /opt/homebrew/opt/llvm")


def clean_host_env() -> dict[str, str]:
    env = dict(os.environ)
    env.pop("SDKROOT", None)
    return env


def resolve_git_short(repo: Path) -> str:
    try:
        return run_capture(["git", "-C", str(repo), "rev-parse", "--short=12", "HEAD"])
    except Exception:
        return "unknown"


def audit_pac_instructions(llvm_bin: Path, obj_path: Path, env: dict[str, str]) -> dict[str, int]:
    out = subprocess.check_output(
        [str(llvm_bin / "llvm-objdump"), "-d", "--no-show-raw-insn", str(obj_path)],
        env=env,
        text=True,
    )
    counts = {"blraaz": 0, "braaz": 0, "retab": 0, "pacibsp": 0, "blr": 0, "xpaci": 0}
    for line in out.splitlines():
        parts = line.split("\t")
        if len(parts) < 2:
            continue
        mnem = parts[1].strip().split()[0] if parts[1].strip() else ""
        if mnem in counts:
            counts[mnem] += 1
    return counts


def ensure_pac_tool(native_metal: Path, llvm_prefix: Path, stage: Path, env: dict[str, str]) -> Path:
    src = native_metal / "tools/rust_arm64e_pac.cpp"
    if not src.is_file():
        raise SystemExit(f"Missing rust_arm64e_pac.cpp at {src}")
    tool = stage / "rust-arm64e-pac"
    if not tool.is_file() or tool.stat().st_mtime < src.stat().st_mtime:
        tool.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(
            [
                "clang++", "-std=c++17", "-O2",
                f"-I{llvm_prefix / 'include'}",
                str(src),
                f"-L{llvm_prefix / 'lib'}",
                f"-Wl,-rpath,{llvm_prefix / 'lib'}",
                "-lLLVM",
                "-o", str(tool),
            ],
            env=env,
            check=True,
        )
    return tool


def build_rust_authenticated(
    native_metal: Path,
    llvm_prefix: Path,
    sdk: Path,
    clang: str,
    clangxx: str,
    stage: Path,
    base_env: dict[str, str],
) -> tuple[Path, dict]:
    llvm_bin = llvm_prefix / "bin"
    cargo = shutil.which("cargo") or str(Path.home() / ".cargo/bin/cargo")
    if not Path(cargo).is_file():
        raise SystemExit("cargo not found")

    target_dir = stage / "rust-target"
    manifest = native_metal / "rust/native-metal-v2-ffi/Cargo.toml"
    rust_env = dict(
        base_env,
        SDKROOT=str(sdk),
        CC_arm64e_apple_darwin=clang,
        CXX_arm64e_apple_darwin=clangxx,
        AR_arm64e_apple_darwin=str(llvm_bin / "llvm-ar"),
        MACOSX_DEPLOYMENT_TARGET="27.0",
        RUSTC_BOOTSTRAP="1",
    )

    print("[1/5] Building Rust native-metal-v2-ffi (arm64e-apple-darwin, fat LTO, llvm-bc)...", flush=True)
    subprocess.run(
        [
            cargo, "-Z", "build-std=std,panic_unwind", "rustc", "--release",
            "--manifest-path", str(manifest),
            "--target", "arm64e-apple-darwin",
            "--target-dir", str(target_dir),
            "--crate-type", "staticlib",
            "--", "--emit=llvm-bc", "-Csave-temps",
        ],
        env=rust_env,
        check=True,
    )

    raw_archive = target_dir / "arm64e-apple-darwin/release/libnative_metal_v2_ffi.a"
    if not raw_archive.is_file():
        raise SystemExit(f"Missing Rust staticlib: {raw_archive}")

    print("[2/5] Running rust-arm64e-pac LLVM IR PAC authentication...", flush=True)
    pac_tool = ensure_pac_tool(native_metal, llvm_prefix, stage, base_env)
    work = stage / "arm64e-ir"
    work.mkdir(parents=True, exist_ok=True)
    deps_dir = target_dir / "arm64e-apple-darwin/release/deps"

    members = run_capture([str(llvm_bin / "llvm-ar"), "t", str(raw_archive)], env=base_env).splitlines()
    members = [m for m in members if m and m != "__.SYMDEF" and m != "__.SYMDEF SORTED"]
    if not members:
        raise SystemExit("Empty Rust static archive")

    compiled: list[Path] = []
    rows: list[dict] = []
    pac_sha = sha_file(pac_tool)
    llc_sha = sha_file(llvm_bin / "llc")

    for idx, member in enumerate(members):
        if Path(member).name != member:
            raise SystemExit(f"Unsafe archive member name: {member}")
        stem = Path(member).stem
        bc_path = deps_dir / f"{stem}.bc"
        if not bc_path.is_file():
            rel_dir = target_dir / "arm64e-apple-darwin/release"
            matches = sorted(rel_dir.rglob(f"{stem}.bc"))
            if matches:
                bc_path = matches[0]
        input_ir: Path | None = None
        raw_obj = work / f"member-{idx}.raw.o"
        if bc_path.is_file():
            input_ir = bc_path
        else:
            with raw_obj.open("wb") as f:
                subprocess.run([str(llvm_bin / "llvm-ar"), "p", str(raw_archive), member], env=base_env, check=True, stdout=f)
            cand_bc = work / f"member-{idx}.input.bc"
            cand_bc.unlink(missing_ok=True)
            dump = subprocess.run(
                [
                    str(llvm_bin / "llvm-objcopy"),
                    "--dump-section", f"__LLVM,__bitcode={cand_bc}",
                    str(raw_obj), str(work / f"member-{idx}.stripped.o"),
                ],
                env=base_env,
                capture_output=True,
                text=True,
            )
            if dump.returncode == 0 and cand_bc.is_file() and cand_bc.stat().st_size > 0:
                input_ir = cand_bc
            else:
                # Rust's auto-generated allocator shim has no embedded bitcode; allow ONLY pure
                # leaf direct-branch/ret trampolines with zero calls, zero indirect branches, zero data.
                dis = subprocess.check_output(
                    [str(llvm_bin / "llvm-objdump"), "-d", "--no-show-raw-insn", str(raw_obj)],
                    env=base_env,
                    text=True,
                )
                mnems = [
                    ln.split("\t")[1].strip().split()[0]
                    for ln in dis.splitlines()
                    if "\t" in ln and ln.split("\t")[1].strip()
                ]
                if not mnems or any(m not in ("b", "ret", "nop") for m in mnems):
                    raise SystemExit(
                        f"No embedded bitcode in non-trampoline archive member {member} (mnems={mnems[:12]})"
                    )
                out_obj = work / f"member-{idx}.o"
                shutil.copyfile(raw_obj, out_obj)
                rows.append({
                    "member": member,
                    "trampoline_only": True,
                    "mnems": mnems,
                    "machine_code": audit_pac_instructions(llvm_bin, out_obj, base_env),
                })
                compiled.append(out_obj)
                continue

        signed_bc = work / f"member-{idx}.auth.bc"
        out_obj = work / f"member-{idx}.o"
        receipt = work / f"member-{idx}-compile.json"
        inputs = {"member": member, "ir": sha_file(input_ir), "compiler": pac_sha, "llc": llc_sha}
        cached = json.loads(receipt.read_text()) if receipt.is_file() else {}
        if cached.get("inputs") != inputs or not out_obj.is_file() or sha_file(out_obj) != cached.get("object_sha256"):
            counts = subprocess.check_output([str(pac_tool), str(input_ir), str(signed_bc)], env=base_env, text=True)
            m = re.fullmatch(r"Signed function addresses (\d+), authenticated indirect calls (\d+)\n", counts)
            if not m:
                raise SystemExit(f"Unexpected rust-arm64e-pac output for {member}: {counts!r}")
            subprocess.run(
                [str(llvm_bin / "llc"), "-O=2", "-filetype=obj", "-relocation-model=pic", str(signed_bc), "-o", str(out_obj)],
                env=base_env,
                check=True,
            )
            cached = {
                "member": member,
                "inputs": inputs,
                "signed_addresses": int(m[1]),
                "authenticated_calls": int(m[2]),
                "signed_ir_sha256": sha_file(signed_bc),
                "object_sha256": sha_file(out_obj),
            }
            receipt.write_text(json.dumps(cached, indent=2) + "\n")
        insns = audit_pac_instructions(llvm_bin, out_obj, base_env)
        if insns["blr"] != 0 or insns["xpaci"] != 0:
            raise SystemExit(f"Unauthenticated indirect call or xpaci in {member}: {insns}")
        cached["machine_code"] = insns
        rows.append(cached)
        compiled.append(out_obj)

    if not any(r["machine_code"]["blraaz"] > 0 and r["machine_code"]["retab"] > 0 for r in rows):
        raise SystemExit("Expected authenticated blraaz/retab instructions in Rust arm64e archive")

    final_archive = work / "libnative_metal_v2_ffi_authenticated.a"
    staged = work / "libnative_metal_v2_ffi_authenticated.new.a"
    staged.unlink(missing_ok=True)
    subprocess.run([str(llvm_bin / "llvm-ar"), "rcsD", str(staged), *[str(c) for c in compiled]], env=base_env, check=True)
    staged.replace(final_archive)
    return final_archive, {
        "raw_archive_sha256": sha_file(raw_archive),
        "authenticated_archive_sha256": sha_file(final_archive),
        "module_count": len(rows),
    }


def compile_parallel(jobs: list[tuple[list[str], Path]], env: dict[str, str]) -> None:
    def _run(job: tuple[list[str], Path]) -> None:
        cmd, out_obj = job
        out_obj.parent.mkdir(parents=True, exist_ok=True)
        res = subprocess.run(cmd, env=env, capture_output=True, text=True)
        if res.returncode != 0:
            sys.stderr.write(f"FAILED compiling {out_obj.name}:\n{res.stderr[-4000:]}\n")
            raise SystemExit(1)

    with concurrent.futures.ThreadPoolExecutor(max_workers=min(8, os.cpu_count() or 4)) as pool:
        futs = [pool.submit(_run, j) for j in jobs]
        for f in futs:
            f.result()


def build_cpp_libs(
    native_metal: Path,
    mesa_src: Path,
    mesa_build: Path,
    llvm_bin: Path,
    clangxx: str,
    sdk: Path,
    stage: Path,
    env: dict[str, str],
) -> tuple[Path, Path]:
    ar = str(llvm_bin / "llvm-ar")
    base_flags = [
        clangxx,
        "-target", "arm64e-apple-macos27.0",
        "-isysroot", str(sdk),
        "-std=c++20", "-O2", "-g", "-DNDEBUG=1",
        "-fstack-protector-strong",
        "-Wall", "-Wextra",
        "-Wno-unused-parameter", "-Wno-missing-field-initializers",
    ]

    print("[3/5] Compiling pm4-a740 and air-to-nir (arm64e-apple-macos27.0)...", flush=True)
    pm4_dir = native_metal / "cpp/pm4-a740"
    pm4_objs: list[Path] = []
    jobs: list[tuple[list[str], Path]] = []
    for name in PM4_SOURCES:
        obj = stage / "obj/pm4" / f"{Path(name).stem}.o"
        pm4_objs.append(obj)
        cmd = base_flags + [
            "-O3",
            "-I", str(native_metal / "schema/include"),
            "-I", str(pm4_dir / "include"),
            "-isystem", str(pm4_dir / "third_party/mesa-registers/generated"),
            "-c", str(pm4_dir / "src" / name),
            "-o", str(obj),
        ]
        jobs.append((cmd, obj))

    air_dir = native_metal / "cpp/air-to-nir"
    air_objs: list[Path] = []
    air_mesa_flags = [
        "-DNM_AIR_HAS_MESA=1",
        "-DHAVE_FUNC_ATTRIBUTE_PACKED=1",
        "-DUTIL_ARCH_LITTLE_ENDIAN=1",
        "-DUTIL_ARCH_BIG_ENDIAN=0",
        "-DHAVE_PTHREAD=1",
        "-DHAVE_TIMESPEC_GET=1",
        "-DHAVE_STRUCT_TIMESPEC=1",
        "-Wno-deprecated-declarations",
        "-Wno-c99-designator",
        "-Wno-nested-anon-types",
        "-Wno-gnu-anonymous-struct",
        "-I", str(air_dir / "include"),
        "-I", str(air_dir / "src"),
        "-isystem", str(mesa_src / "include"),
        "-isystem", str(mesa_src / "src"),
        "-isystem", str(mesa_src / "src/compiler"),
        "-isystem", str(mesa_src / "src/compiler/nir"),
        "-isystem", str(mesa_src / "src/freedreno"),
        "-isystem", str(mesa_src / "src/freedreno/common"),
        "-isystem", str(mesa_src / "src/freedreno/ir3"),
        "-isystem", str(mesa_build / "src"),
        "-isystem", str(mesa_build / "src/compiler"),
        "-isystem", str(mesa_build / "src/compiler/nir"),
        "-isystem", str(mesa_build / "src/freedreno/ir3"),
        "-isystem", str(mesa_build / "src/freedreno/isa"),
    ]
    for name in AIR_SOURCES:
        obj = stage / "obj/air" / f"{Path(name).stem}.o"
        air_objs.append(obj)
        cmd = base_flags + air_mesa_flags + [
            "-c", str(air_dir / "src" / name),
            "-o", str(obj),
        ]
        jobs.append((cmd, obj))

    compile_parallel(jobs, env)

    pm4_lib = stage / "libpm4_a740.a"
    air_lib = stage / "libair_to_nir.a"
    pm4_lib.unlink(missing_ok=True)
    air_lib.unlink(missing_ok=True)
    subprocess.run([ar, "rcsD", str(pm4_lib), *[str(o) for o in pm4_objs]], env=env, check=True)
    subprocess.run([ar, "rcsD", str(air_lib), *[str(o) for o in air_objs]], env=env, check=True)
    return pm4_lib, air_lib


def link_audit_and_sign(
    native_metal: Path,
    mesa_build: Path,
    llvm_bin: Path,
    clangxx: str,
    sdk: Path,
    stage: Path,
    out_dir: Path,
    rust_lib: Path,
    pm4_lib: Path,
    air_lib: Path,
    rust_rec: dict,
    seed_cache: Path | None,
    seed_pack: Path | None,
    env: dict[str, str],
) -> dict:
    for rel in MESA_COMPILER_LIBS:
        p = mesa_build / rel
        if not p.is_file() or p.stat().st_size == 0:
            raise SystemExit(f"Missing Mesa compiler static lib: {p}")
    nir_lib = mesa_build / "src/compiler/nir/libnir.a"
    if nir_lib.stat().st_size < 1_000_000:
        raise SystemExit(f"libnir.a looks like a stub ({nir_lib.stat().st_size} B); apply freedreno-tools-nir.patch")

    print("[4/5] Compiling NativeAdrenoMetalV2.mm + TB321FU shim and linking 4 KiB-aligned arm64e bundle...", flush=True)
    objc_obj = stage / "obj/NativeAdrenoMetalV2.o"
    objc_obj.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(
        [
            clangxx,
            "-target", "arm64e-apple-macos27.0",
            "-isysroot", str(sdk),
            "-std=c++20", "-O2", "-g", "-DNDEBUG=1",
            "-fno-exceptions", "-fno-objc-exceptions",
            "-fobjc-arc", "-fstack-protector-strong",
            "-DNM_V2_HAS_AIR_COMPILER=1",
            "-DNM_V2_HAS_AIR_CACHE=1",
            "-Wno-deprecated-declarations",
            "-Wno-unused-parameter",
            "-Wno-missing-field-initializers",
            "-I", str(native_metal / "schema/include"),
            "-I", str(native_metal / "cpp/pm4-a740/include"),
            "-I", str(native_metal / "cpp/air-to-nir/include"),
            "-I", str(native_metal / "objc/NativeAdrenoMetalV2"),
            "-c", str(native_metal / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"),
            "-o", str(objc_obj),
        ],
        env=env,
        check=True,
    )

    shim_src = DEVICE / "tools/tb321fu-nmv2-shim/tb321fu_nmv2_shim.mm"
    shim_obj = stage / "obj/tb321fu_nmv2_shim.o"
    if not shim_src.is_file():
        raise SystemExit(f"Missing TB321FU NM-V2 shim: {shim_src}")
    subprocess.run(
        [
            clangxx,
            "-target", "arm64e-apple-macos27.0",
            "-isysroot", str(sdk),
            "-std=c++20", "-O2", "-g", "-DNDEBUG=1",
            "-fno-exceptions", "-fno-objc-exceptions",
            "-fstack-protector-strong",
            "-Wall", "-Wextra",
            "-c", str(shim_src),
            "-o", str(shim_obj),
        ],
        env=env,
        check=True,
    )

    out_bin_raw = stage / "NativeAdrenoMetal.raw"
    linkmap_path = stage / "NativeAdrenoMetal.map"
    link_cmd = [
        clangxx,
        "-target", "arm64e-apple-macos27.0",
        "-isysroot", str(sdk),
        "-bundle",
        "-Wl,-segalign,0x1000",
        "-Wl,-dead_strip",
        f"-Wl,-map,{linkmap_path}",
        str(objc_obj),
        str(shim_obj),
        str(rust_lib),
        str(pm4_lib),
        str(air_lib),
        *[str(mesa_build / rel) for rel in MESA_COMPILER_LIBS],
        "-lobjc", "-lc++", "-lz", "-lm",
        "-framework", "Foundation",
        "-framework", "CoreFoundation",
        "-framework", "Metal",
        "-framework", "IOSurface",
        "-framework", "IOKit",
        "-F", str(sdk / "System/Library/PrivateFrameworks"),
        "-framework", "IOGPU",
        "-o", str(out_bin_raw),
    ]
    subprocess.run(link_cmd, env=env, check=True)

    print("[5/5] Auditing PAC, zero-Vulkan, zero-m2v, and 4 KiB codesigning...", flush=True)
    linkmap = linkmap_path.read_text(errors="replace")
    forbidden_map = (
        "libvulkan_freedreno", "metal2vulkan", "RustPacBoundary", "_nmb_pac_call_x",
        "vkCreateDevice", "vkCreateInstance", "tu_device", "tu_cmd_buffer",
    )
    for bad in forbidden_map:
        if bad in linkmap:
            raise SystemExit(f"Forbidden legacy/Vulkan/unauthenticated symbol in linkmap: {bad}")

    nm_out = subprocess.check_output([str(llvm_bin / "llvm-nm"), "-u", str(out_bin_raw)], env=env, text=True)
    for bad_sym in ("_vkCreate", "_vkGetInstanceProcAddr", "_metal2vulkan", "_nmb_pac_call"):
        if bad_sym in nm_out:
            raise SystemExit(f"Forbidden undefined symbol in final binary: {bad_sym}")

    pac_counts = audit_pac_instructions(llvm_bin, out_bin_raw, env)
    if pac_counts["blr"] != 0 or pac_counts["xpaci"] != 0 or pac_counts["blraaz"] == 0 or pac_counts["retab"] == 0:
        raise SystemExit(f"Final binary PAC audit failed: {pac_counts}")

    if out_dir.exists():
        shutil.rmtree(out_dir)
    bundle = out_dir / "GPUBundles/NativeAdrenoMetal.bundle"
    contents = bundle / "Contents"
    macos_dir = contents / "MacOS"
    res_dir = contents / "Resources"
    macos_dir.mkdir(parents=True, exist_ok=True)
    res_dir.mkdir(parents=True, exist_ok=True)

    binary = macos_dir / "NativeAdrenoMetal"
    shutil.copyfile(out_bin_raw, binary)
    subprocess.run(["strip", "-x", str(binary)], env=env, check=True)
    binary.chmod(0o755)

    info_plist = {
        "CFBundleExecutable": "NativeAdrenoMetal",
        "CFBundleIdentifier": "org.blu-sharky.NativeAdrenoMetal",
        "CFBundlePackageType": "BNDL",
        "CFBundleShortVersionString": "3",
        "CFBundleVersion": "3",
        "LSMinimumSystemVersion": "27.0",
        "NSPrincipalClass": "NativeAdrenoMetalDevice",
    }
    (contents / "Info.plist").write_bytes(plistlib.dumps(info_plist, fmt=plistlib.FMT_XML))

    uuid_text = run_capture([str(llvm_bin / "llvm-dwarfdump"), "--uuid", str(binary)], env=env)
    m_uuid = re.search(r"UUID:\s+([0-9A-Fa-f-]{36})", uuid_text)
    bin_uuid = m_uuid.group(1).replace("-", "").lower() if m_uuid else "0" * 32

    seed_count = 0
    seed_pack_bytes = 0
    if seed_pack is not None:
        if not seed_pack.is_file():
            raise SystemExit(f"Missing --seed-pack file: {seed_pack}")
        raw_pack = seed_pack.read_bytes()
        if len(raw_pack) < 16 or raw_pack[:8] != b"NMAIRPK1":
            raise SystemExit(f"Invalid NMAIRPK1 header in --seed-pack: {seed_pack}")
        dst_pack = res_dir / "air-cache.nmpack"
        dst_pack.write_bytes(raw_pack)
        seed_pack_bytes = len(raw_pack)
        seed_count = int.from_bytes(raw_pack[8:12], "little")
    elif seed_cache is not None:
        if not seed_cache.is_dir():
            raise SystemExit(f"Missing --seed-cache directory: {seed_cache}")
        pack_tool = native_metal / "cpp/air-to-nir/tools/pack_air_cache.py"
        if pack_tool.is_file():
            dst_pack = res_dir / "air-cache.nmpack"
            subprocess.run(
                [sys.executable, str(pack_tool), "--stage-dir", str(seed_cache), "--out", str(dst_pack)],
                env=env,
                check=True,
            )
            raw_pack = dst_pack.read_bytes()
            if len(raw_pack) < 16 or raw_pack[:8] != b"NMAIRPK1":
                raise SystemExit(f"Invalid NMAIRPK1 output from pack_air_cache.py: {dst_pack}")
            seed_pack_bytes = len(raw_pack)
            seed_count = int.from_bytes(raw_pack[8:12], "little")
        else:
            dst_seed = res_dir / "air-cache"
            shutil.copytree(seed_cache, dst_seed)
            seed_count = sum(1 for p in dst_seed.rglob("*") if p.is_file())

    nm_rev = resolve_git_short(native_metal)
    build_meta = {
        "architecture": "UniXNU NativeMetal (Zero m2v, Zero Vulkan/Turnip)",
        "target": "macos27-arm64e",
        "chip_id": "0x43051401",
        "board": "tb321fu",
        "compiler": "air-to-nir+mesa-85fda3b36405",
        "mesa_revision": "85fda3b36405bcaea8bffc64aa4f2651dc90770d",
        "native_metal_upstream": nm_rev,
        "binary_uuid": bin_uuid,
        "cache_build": f"tb321fu-nmv2-{bin_uuid[:16]}",
        "precompiled_seed_entries": seed_count,
        "precompiled_seed_pack_bytes": seed_pack_bytes,
    }
    (res_dir / "gpu-build.json").write_text(json.dumps(build_meta, indent=2) + "\n")

    # 4 KiB ad-hoc codesign for TB321FU 4 KiB page kernel
    subprocess.run(
        [
            "codesign", "--force", "--sign", "-",
            "--pagesize", "4096",
            "--identifier", "org.blu-sharky.NativeAdrenoMetal",
            str(bundle),
        ],
        env=env,
        check=True,
    )
    subprocess.run(["codesign", "--verify", "--strict", str(bundle)], env=env, check=True)
    detail = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(bundle)],
        env=env,
        check=True,
        capture_output=True,
        text=True,
    ).stderr
    m_cd = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M)
    if not m_cd or "Page size=4096" not in detail:
        raise SystemExit(f"Invalid 4 KiB codesign on {bundle}:\n{detail}")

    report = {
        "bundle": str(bundle),
        "executable": str(binary),
        "bytes": binary.stat().st_size,
        "mib": round(binary.stat().st_size / (1024 * 1024), 2),
        "sha256": sha_file(binary),
        "cdhash": m_cd.group(1),
        "native_metal_rev": nm_rev,
        "pac_counts": pac_counts,
        "rust_authenticated": rust_rec,
        "precompiled_seed_entries": seed_count,
        "precompiled_seed_pack_bytes": seed_pack_bytes,
    }
    (out_dir / "report.json").write_text(json.dumps(report, indent=2) + "\n")
    print("[NATIVEMETAL-MACOS27] SUCCESS:", json.dumps(report, indent=2), flush=True)
    return report


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--native-metal", type=Path, default=DEFAULT_NATIVE_METAL)
    ap.add_argument("--mesa-src", type=Path, default=DEFAULT_MESA_SRC)
    ap.add_argument("--mesa-build", type=Path, default=DEFAULT_MESA_BUILD)
    ap.add_argument("--stage", type=Path, default=DEFAULT_STAGE)
    ap.add_argument("--output", type=Path, default=DEFAULT_OUT)
    ap.add_argument("--seed-cache", type=Path, default=None)
    ap.add_argument("--seed-pack", type=Path, default=None)
    args = ap.parse_args()

    env = clean_host_env()
    llvm_prefix = find_homebrew_llvm()
    sdk = Path(run_capture(["xcrun", "--sdk", "macosx", "--show-sdk-path"], env=env))
    clang = run_capture(["xcrun", "--sdk", "macosx", "--find", "clang"], env=env)
    clangxx = run_capture(["xcrun", "--sdk", "macosx", "--find", "clang++"], env=env)

    args.stage.mkdir(parents=True, exist_ok=True)
    # Auto-bootstrap Mesa 85fda3b36405 compiler static libs (or reuse ../refs/UniXNU/build/mesa-tu-macos27)
    def _mesa_ready(bdir: Path) -> bool:
        return (
            bdir.is_dir()
            and all((bdir / rel).is_file() and (bdir / rel).stat().st_size > 0 for rel in MESA_COMPILER_LIBS)
            and (bdir / "src/compiler/nir/libnir.a").stat().st_size >= 1_000_000
        )

    if not _mesa_ready(args.mesa_build):
        alt_mesa = UNIXNU / "refs/UniXNU/build/mesa-tu-macos27"
        alt_src = UNIXNU / "refs/UniXNU/.cache/mesa-work"
        if args.mesa_build == DEFAULT_MESA_BUILD and _mesa_ready(alt_mesa) and alt_src.is_dir():
            print(f"[OK] Reusing UniXNU Mesa arm64e build at {alt_mesa}", flush=True)
            args.mesa_build = alt_mesa
            if not args.mesa_src.is_dir():
                args.mesa_src = alt_src
        else:
            mesa_helper = HERE.with_name("build-tb321fu-mesa-compiler.py")
            subprocess.run(
                [sys.executable, str(mesa_helper), "--mesa-src", str(args.mesa_src), "--mesa-build", str(args.mesa_build)],
                env=env,
                check=True,
            )

    rust_lib, rust_rec = build_rust_authenticated(
        args.native_metal, llvm_prefix, sdk, clang, clangxx, args.stage, env
    )
    pm4_lib, air_lib = build_cpp_libs(
        args.native_metal, args.mesa_src, args.mesa_build, llvm_prefix / "bin", clangxx, sdk, args.stage, env
    )
    link_audit_and_sign(
        args.native_metal, args.mesa_build, llvm_prefix / "bin", clangxx, sdk,
        args.stage, args.output, rust_lib, pm4_lib, air_lib, rust_rec, args.seed_cache, args.seed_pack, env,
    )


if __name__ == "__main__":
    main()
