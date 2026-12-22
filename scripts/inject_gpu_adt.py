#!/usr/bin/env python3
"""Inject SM8650 Adreno 750v2 (0x43051401) /arm-io/nt01-* ADT nodes into payload.img's kernel.macho.adt."""
from __future__ import annotations

import argparse
import pathlib
import struct
import subprocess
import tempfile

NEW_ARM_IO_BASE = 0x00100000
NEW_ARM_IO_SIZE = 0x82000000

STOCK_FDT_SHA256 = bytes([
    0x27, 0x94, 0x81, 0x6C, 0x34, 0xE0, 0x11, 0x67,
    0x3A, 0xEB, 0xEA, 0x1B, 0x21, 0x6A, 0x03, 0x2B,
    0x3F, 0x5B, 0xA3, 0x00, 0xA1, 0x1E, 0x21, 0xC8,
    0xB4, 0x77, 0x33, 0x70, 0x80, 0x5F, 0x88, 0x28,
])


def u32(*vals: int) -> bytes:
    return struct.pack(f"<{len(vals)}I", *vals)


def u32_be(*vals: int) -> bytes:
    return struct.pack(f">{len(vals)}I", *vals)


def reg_pairs(*pairs: tuple[int, int]) -> bytes:
    out = bytearray()
    for phys, size in pairs:
        assert phys >= NEW_ARM_IO_BASE, f"phys 0x{phys:x} < arm-io base"
        out += struct.pack("<QQ", phys - NEW_ARM_IO_BASE, size)
    return bytes(out)


def cstr(s: str) -> bytes:
    return s.encode("utf-8") + b"\x00"


def cstrs(*ss: str) -> bytes:
    return b"".join(s.encode("utf-8") + b"\x00" for s in ss)


def make_node(name: str, props: list[tuple[str, bytes]], children: list | None = None):
    return ([("name", cstr(name)), *props], children or [])


def parse_adt(buf: bytes, off: int = 0):
    nprop, nchild = struct.unpack_from("<II", buf, off)
    off += 8
    props = []
    for _ in range(nprop):
        raw_name = buf[off : off + 32]
        name = raw_name.split(b"\x00", 1)[0].decode("utf-8")
        raw_len = struct.unpack_from("<I", buf, off + 32)[0]
        size = raw_len & 0x7FFFFFFF
        off += 36
        val = buf[off : off + size]
        off = (off + size + 3) & ~3
        props.append((name, val))
    children = []
    for _ in range(nchild):
        ch, off = parse_adt(buf, off)
        children.append(ch)
    return (props, children), off


def serialize_adt(node) -> bytes:
    props, children = node
    out = bytearray(struct.pack("<II", len(props), len(children)))
    for name, val in props:
        enc = name.encode("utf-8")
        assert len(enc) < 32, f"ADT prop name too long: {name}"
        out += enc + b"\x00" * (32 - len(enc))
        out += struct.pack("<I", len(val))
        out += val
        pad = (-len(val)) & 3
        if pad:
            out += b"\x00" * pad
    for ch in children:
        out += serialize_adt(ch)
    return bytes(out)


def build_sm8650_gpu_nodes(intc_phandle: int) -> list:
    PH_GCC = 0x2C
    PH_RPMH_CLK = 0x3E
    PH_GPUCC = 0x4D
    PH_CX_GDSC = 0xF7
    PH_GPU_SMMU = 0xFD
    PH_RSC = 0x201
    PH_MMCX = 0x301
    PH_MMCX_AO = 0x302
    PH_MMCX_SO = 0x303
    PH_MX = 0x304
    PH_MX_AO = 0x305
    PH_CX = 0x306
    PH_CX_AO = 0x307
    PH_CX_MMCX = 0x308
    PH_GMU = 0x5E1

    def ph(val: int) -> list[tuple[str, bytes]]:
        return [("phandle", u32(val)), ("AAPL,phandle", u32(val))]

    def arc_node(name, phv, res_name, reg_name, src_path, qset, vmin, init_v, proxy=False, extra=()):
        props = [
            *ph(phv),
            ("qcom,resource-name", cstr(res_name)),
            ("regulator-name", cstr(reg_name)),
            ("nt01,parent-compatible", cstr("qcom,rpmh-arc-regulator")),
            ("nt01,source-path", cstr(src_path)),
            ("qcom,set", u32(qset)),
            ("regulator-min-microvolt", u32(vmin)),
            ("regulator-max-microvolt", u32(65535)),
            ("qcom,init-voltage-level", u32(init_v)),
        ]
        if proxy:
            props += [
                ("qcom,proxy-consumer-enable", b""),
                ("qcom,proxy-consumer-voltage", u32(384, 65535)),
            ]
        props.extend(extra)
        return make_node(name, props)

    nodes = [
        make_node("nt01-gcc", [
            *ph(PH_GCC),
            ("compatible", cstrs("qcom,pineapple-gcc", "syscon")),
            ("nt01,source-path", cstr("/soc/clock-controller@100000")),
            ("#clock-cells", u32(1)),
            ("reg", reg_pairs((0x00100000, 0x1F4200))),
        ]),
        make_node("nt01-rpmh-clock", [
            *ph(PH_RPMH_CLK),
            ("compatible", cstr("qcom,sm8650-rpmh-clk")),
            ("nt01,source-path", cstr("/soc/rsc@17a00000/drv@2/clock-controller")),
            ("#clock-cells", u32(1)),
        ]),
        make_node("nt01-command-db", [
            ("compatible", cstr("qcom,cmd-db")),
            ("nt01,source-path", cstr("/reserved-memory/aop_cmd_db_region@81c60000")),
            ("no-map", b""),
            ("reg", reg_pairs((0x81C60000, 0x20000))),
        ]),
        make_node("nt01-rsc-drv2", [
            *ph(PH_RSC),
            ("compatible", cstr("nt01,rpmh-rsc-drv2")),
            ("nt01,source-path", cstr("/soc/rsc@17a00000/drv@2")),
            ("nt01,parent-compatible", cstr("qcom,rpmh-rsc")),
            ("nt01,power-domain-source", cstr("/soc/psci/cluster-pd")),
            ("interrupt-parent", u32(intc_phandle)),
            ("interrupts", u32(0, 5, 4)),
            ("reg", reg_pairs((0x17A20000, 0x10000))),
        ]),
        arc_node(
            "nt01-cx-mmcx", PH_CX_MMCX, "cx.lvl", "pm_v8_s8_mmcx_sup_level",
            "/soc/rsc@17a00000/drv@2/rpmh-regulator-cxlvl/regulator-pm-v8-s8-mmcx-sup-level",
            3, 48, 48, proxy=False,
        ),
        arc_node(
            "nt01-mmcx", PH_MMCX, "mmcx.lvl", "pm_v8_s1_level",
            "/soc/rsc@17a00000/drv@2/rpmh-regulator-mmcxlvl/regulator-pm-v8-s1-level",
            3, 56, 384, proxy=True,
            extra=[("pm_v8_s1_level-parent-supply", u32(PH_CX_MMCX))],
        ),
        arc_node(
            "nt01-mmcx-ao", PH_MMCX_AO, "mmcx.lvl", "pm_v8_s1_level_ao",
            "/soc/rsc@17a00000/drv@2/rpmh-regulator-mmcxlvl/regulator-pm-v8-s1-level-ao",
            1, 56, 56, proxy=False,
        ),
        arc_node(
            "nt01-mmcx-so", PH_MMCX_SO, "mmcx.lvl", "pm_v8_s1_level_so",
            "/soc/rsc@17a00000/drv@2/rpmh-regulator-mmcxlvl/regulator-pm-v8-s1-level-so",
            2, 56, 56, proxy=False,
        ),
        arc_node(
            "nt01-mx", PH_MX, "mx.lvl", "pm_v8_s3_level",
            "/soc/rsc@17a00000/drv@2/rpmh-regulator-mxlvl/regulator-pm-v8-s3-level",
            3, 16, 384, proxy=True,
        ),
        arc_node(
            "nt01-mx-ao", PH_MX_AO, "mx.lvl", "pm_v8_s3_level_ao",
            "/soc/rsc@17a00000/drv@2/rpmh-regulator-mxlvl/regulator-pm-v8-s3-level-ao",
            1, 16, 16, proxy=False,
        ),
        arc_node(
            "nt01-cx", PH_CX, "cx.lvl", "pm_v8_s8_level",
            "/soc/rsc@17a00000/drv@2/rpmh-regulator-cxlvl/regulator-pm-v8-s8-level",
            3, 16, 384, proxy=True,
        ),
        arc_node(
            "nt01-cx-ao", PH_CX_AO, "cx.lvl", "pm_v8_s8_level_ao",
            "/soc/rsc@17a00000/drv@2/rpmh-regulator-cxlvl/regulator-pm-v8-s8-level-ao",
            1, 16, 16, proxy=False,
        ),
        make_node("nt01-gpucc", [
            *ph(PH_GPUCC),
            ("compatible", cstr("qcom,pineapple-gpucc")),
            ("nt01,source-path", cstr("/soc/clock-controller@3d90000")),
            ("#clock-cells", u32(1)),
            ("vdd_cx-supply", u32(PH_CX)),
            ("vdd_mx-supply", u32(PH_MX)),
            ("clocks", u32(PH_RPMH_CLK, 0, PH_GCC, 35, PH_GCC, 36)),
            ("reg", reg_pairs((0x03D90000, 0x9800))),
        ]),
        make_node("nt01-gpu-cx-gdsc", [
            *ph(PH_CX_GDSC),
            ("compatible", cstr("qcom,gdsc")),
            ("nt01,source-path", cstr("/soc/qcom,gdsc@3d99108")),
            ("regulator-name", cstr("gpu_cc_cx_gdsc")),
            ("nt01,control-offset", u32(0x9108)),
            ("nt01,control-size", u32(4)),
            ("nt01,controller", u32(PH_GPUCC)),
            ("parent-supply", u32(PH_CX)),
            ("qcom,clk-dis-wait-val", u32(8)),
            ("qcom,retain-regs", b""),
            ("qcom,support-cfg-gdscr", b""),
            ("qcom,no-status-check-on-disable", b""),
        ]),
        make_node("nt01-gpu-smmu", [
            *ph(PH_GPU_SMMU),
            ("compatible", cstrs("qcom,adreno-smmu", "qcom,qsmmu-v500", "arm,smmu-v2")),
            ("nt01,source-path", cstr("/soc/kgsl-smmu@3da0000")),
            ("nt01,stock-reg", u32_be(0x03DA0000, 0x40000)),
            ("#iommu-cells", u32(2)),
            ("#global-interrupts", u32(1)),
            ("interrupt-parent", u32(intc_phandle)),
            ("interrupts", u32(
                0, 0x2a1, 4, 0, 0x2a5, 4, 0, 0x2a6, 4, 0, 0x2a7, 4, 0, 0x2a8, 4,
                0, 0x2a9, 4, 0, 0x2aa, 4, 0, 0x2ab, 4, 0, 0x2ac, 4, 0, 0x2ad, 4,
                0, 0x2ae, 4, 0, 0x2af, 4, 0, 0x1a6, 4, 0, 0x1dc, 4, 0, 0x23e, 4,
                0, 0x23f, 4, 0, 0x240, 4, 0, 0x241, 4, 0, 0x293, 4, 0, 0x295, 4,
                0, 0x298, 4, 0, 0x299, 4, 0, 0x29a, 4, 0, 0x29c, 4, 0, 0x29d, 4,
                0, 0x2bb, 4,
            )),
            ("vdd-supply", u32(PH_CX_GDSC)),
            ("clock-names", cstrs("gpu_cc_hlos1_vote_gpu_smmu", "gcc_gpu_memnoc_gfx", "gcc_gpu_snoc_dvm_gfx", "gpu_cc_ahb")),
            ("clocks", u32(PH_GPUCC, 18, PH_GCC, 37, PH_GCC, 38, PH_GPUCC, 0)),
            ("reg", reg_pairs((0x03DA0000, 0x40000))),
        ]),
        make_node("nt01-gmu-resources", [
            *ph(PH_GMU),
            ("compatible", cstr("nt01,gmu-resource-observer")),
            ("nt01,source-path", cstr("/soc/qcom,gmu@3d69000")),
            ("nt01,chip-id", u32(0x43051401)),
            ("nt01,reg-cells", u32(0x3D68000, 0x37000, 0xB280000, 0x10000, 0x3D40000, 0x10000)),
            ("nt01,reg-names", cstrs("gmu", "gmu_pdc", "gmu_ao_blk_dec0")),
            ("nt01,spi-specs", u32(0, 300, 4, 0, 304, 4, 0, 305, 4)),
            ("nt01,clock-ids", u32(4, 6, 14, 37, 0, 21)),
            ("nt01,clock-names", cstrs("gmu_clk", "cxo_clk", "axi_clk", "memnoc_clk", "ahb_clk", "hub_clk")),
            ("nt01,clock-sources", cstrs(
                "/soc/clock-controller@3d90000",
                "/soc/clock-controller@3d90000",
                "/soc/clock-controller@100000",
                "/soc/clock-controller@100000",
                "/soc/clock-controller@3d90000",
                "/soc/clock-controller@3d90000",
            )),
            ("nt01,supply-sources", cstrs("/soc/qcom,gdsc@3d99108", "/soc/qcom,gdsc@3d9905c")),
            ("nt01,smmu-source", cstr("/soc/kgsl-smmu@3da0000")),
            ("nt01,smmu-spec", u32(5, 0)),
            ("nt01,fdt-sha256", STOCK_FDT_SHA256),
            ("vddcx-supply", u32(PH_CX_GDSC)),
            ("reg", reg_pairs(
                (0x03D6D000, 0x1000),  # [0] GMU ITCM
                (0x03D74000, 0x1000),  # [1] GMU DTCM
                (0x03D7E000, 0x1000),  # [2] GMU core / CM3 / IRQ
                (0x03D50000, 0x1000),  # [3] RSCC 0
                (0x0B284000, 0x1000),  # [4] GMU PDC
                (0x03D8E000, 0x1000),  # [5] GMU AO
                (0x03D7D000, 0x1000),  # [6] GMU cache / MRC
                (0x03D0F000, 0x1000),  # [7] GBIF
                (0x03D9E000, 0x1000),  # [8] GPUCC misc
                (0x03D51000, 0x1000),  # [9] RSCC 1
                (0x03D52000, 0x1000),  # [10] RSCC 2
                (0x03D9F000, 0x1000),  # [11] GPU fuse
            )),
        ]),
    ]
    return nodes


def patch_adt_bytes(adt_bytes: bytes) -> bytes:
    tree, end = parse_adt(adt_bytes)
    assert end == len(adt_bytes), f"Trailing bytes in ADT: {end} != {len(adt_bytes)}"

    root_props, root_children = tree
    patched_arm_io = False
    for idx, (props, children) in enumerate(root_children):
        pmap = dict(props)
        name = pmap.get("name", b"").rstrip(b"\x00").decode("utf-8", errors="ignore")
        if name != "arm-io":
            continue
        ranges_raw = pmap["ranges"]
        assert len(ranges_raw) == 24
        child_base, old_base, old_size = struct.unpack("<QQQ", ranges_raw)
        assert child_base == 0
        delta = old_base - NEW_ARM_IO_BASE

        new_props = [(k, struct.pack("<QQQ", 0, NEW_ARM_IO_BASE, NEW_ARM_IO_SIZE) if k == "ranges" else v) for k, v in props]
        kept_children = []
        intc_phandle = 1
        for ch_props, ch_children in children:
            ch_name = dict(ch_props).get("name", b"").rstrip(b"\x00").decode("utf-8", errors="ignore")
            if ch_name.startswith("nt01-"):
                continue
            shifted_props = []
            for k, v in ch_props:
                if k == "reg" and delta != 0 and len(v) >= 16 and len(v) % 16 == 0:
                    nv = bytearray()
                    for off in range(0, len(v), 16):
                        addr, sz = struct.unpack_from("<QQ", v, off)
                        nv += struct.pack("<QQ", addr + delta, sz)
                    shifted_props.append((k, bytes(nv)))
                else:
                    shifted_props.append((k, v))
            if ch_name == "intc":
                ch_pmap = dict(shifted_props)
                if "phandle" in ch_pmap and len(ch_pmap["phandle"]) == 4:
                    intc_phandle = struct.unpack("<I", ch_pmap["phandle"])[0]
                    if "AAPL,phandle" not in ch_pmap:
                        shifted_props.append(("AAPL,phandle", u32(intc_phandle)))
                elif "AAPL,phandle" in ch_pmap and len(ch_pmap["AAPL,phandle"]) == 4:
                    intc_phandle = struct.unpack("<I", ch_pmap["AAPL,phandle"])[0]
                    shifted_props.append(("phandle", u32(intc_phandle)))
                else:
                    intc_phandle = 1
                    shifted_props.append(("phandle", u32(intc_phandle)))
                    shifted_props.append(("AAPL,phandle", u32(intc_phandle)))
            kept_children.append((shifted_props, ch_children))

        kept_children.extend(build_sm8650_gpu_nodes(intc_phandle))
        root_children[idx] = (new_props, kept_children)
        patched_arm_io = True
        break

    if not patched_arm_io:
        raise RuntimeError("/arm-io node not found in ADT")

    out = serialize_adt((root_props, root_children))
    # Round-trip sanity check
    rt, rt_end = parse_adt(out)
    assert rt_end == len(out)
    return out


def patch_payload_img(payload_img: pathlib.Path) -> None:
    with tempfile.TemporaryDirectory(prefix="tb321fu-adt-mnt-") as mnt:
        out = subprocess.check_output(
            ["hdiutil", "attach", "-nobrowse", "-mountpoint", mnt, str(payload_img)],
            text=True,
        )
        dev = next(line.split()[0] for line in out.splitlines() if line.strip().startswith("/dev/"))
        try:
            adt_path = pathlib.Path(mnt) / "EFI/UniXNU/Payloads/kernel.macho.adt"
            orig = adt_path.read_bytes()
            patched = patch_adt_bytes(orig)
            adt_path.write_bytes(patched)
            print(f"[OK] Patched {adt_path.name} inside {payload_img.name}: {len(orig)} -> {len(patched)} bytes (+16 SM8650 GPU/GMU/RPMh nodes)")
        finally:
            subprocess.run(["hdiutil", "detach", dev, "-quiet"], check=True)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("payload_img", type=pathlib.Path)
    args = ap.parse_args()
    patch_payload_img(args.payload_img)


if __name__ == "__main__":
    main()
