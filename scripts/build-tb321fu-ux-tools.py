#!/usr/bin/env python3
"""Build & stage TB321FU macOS 27.3 Batch A + Batch B UX/system tools & bundles.

Outputs into .cache/tb321fu-ux-stage/:
  - bin/tb321fu-rotated
  - bin/tb321fu-osk
  - bin/tb321fu-bt-probe
  - bin/tb321fu-persist
  - bin/tb321fu-airportd-kick
  - Library/LaunchAgents/org.tb321fu.{rotated,osk,status}.plist
  - Library/LaunchDaemons/com.tb321fu.{persist,airportd-kick}.plist
  - Library/Displays/Contents/Resources/Overrides/DisplayVendorID-610/DisplayProductID-8650
  - Applications/Tb321fuStatus.app/Contents/{Info.plist,MacOS/Tb321fuStatus}
  - video-plugins/Tb321fuVideoService.bundle/Contents/{Info.plist,MacOS/Tb321fuVideoService}
"""
from __future__ import annotations

import os
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / "tools"
STAGE = ROOT / ".cache/tb321fu-ux-stage"
CLANG = shutil.which("clang") or "/usr/bin/clang"
CLANGXX = shutil.which("clang++") or "/usr/bin/clang++"
SDK = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()


def run(cmd: list[str]) -> None:
    print("+", " ".join(cmd))
    subprocess.run(cmd, check=True)


def build_display_override() -> None:
    # TB321FU 8.8" CSOT NT36523N: 1600x2560 native portrait @ 343 PPI.
    # macOS SkyLight maps built-in external=false + ProductID='A34384' (0x343833343341)
    # to DisplayVendorID-610/DisplayProductID-8650, and auto-transposes modes on 90/270 rotation.
    # Keep only backing sizes >= native 1600x2560 (150%, 175%, 200%) so every advertised HiDPI
    # mode satisfies NativeLegacyDisplay::validateSwap() without swap rejection on scale switch.
    w, h = 1600, 2560
    scale_res = [
        struct.pack(
            ">II",
            2 * ((w * 100 + pct // 2) // pct),
            2 * ((h * 100 + pct // 2) // pct),
        )
        for pct in (150, 175, 200)
    ]
    override = {
        "DisplayVendorID": 0x610,
        "DisplayProductID": 0x8650,
        "DisplayProductName": "Legion Y700",
        "IOGFlags": 4,
        "scale-resolutions": scale_res,
    }
    dst = STAGE / "Library/Displays/Contents/Resources/Overrides/DisplayVendorID-610/DisplayProductID-8650"
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(plistlib.dumps(override, fmt=plistlib.FMT_XML))
    print(f"[OK] Display HiDPI override written: {dst} ({len(scale_res)} modes)")


def build_rotated() -> None:
    src = TOOLS / "tb321fu-rotated/tb321fu-rotated.m"
    out = STAGE / "bin/tb321fu-rotated"
    out.parent.mkdir(parents=True, exist_ok=True)
    run([
        CLANG, "-target", "arm64e-apple-macos14.0", "-isysroot", SDK,
        "-O2", "-Wall", "-Wextra", "-Werror", "-fobjc-arc", "-fblocks",
        "-Wl,-segalign,0x1000",
        str(src), "-o", str(out),
        "-framework", "Foundation", "-framework", "CoreFoundation",
        "-framework", "CoreGraphics", "-framework", "IOKit", "-lobjc",
    ])
    run(["codesign", "--force", "--sign", "-", "--pagesize", "4096",
         "--identifier", "org.tb321fu.rotated", str(out)])
    plist_dst = STAGE / "Library/LaunchAgents/org.tb321fu.rotated.plist"
    plist_dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(TOOLS / "tb321fu-rotated/org.tb321fu.rotated.plist", plist_dst)


def build_osk() -> None:
    src = TOOLS / "tb321fu-osk/tb321fu-osk.m"
    ent = TOOLS / "tb321fu-osk/entitlements.plist"
    out = STAGE / "bin/tb321fu-osk"
    out.parent.mkdir(parents=True, exist_ok=True)
    run([
        CLANG, "-target", "arm64e-apple-macos14.0", "-isysroot", SDK,
        "-O2", "-Wall", "-Wextra", "-Werror", "-fobjc-arc", "-fblocks",
        "-I", str(TOOLS / "tb321fu-osk"),
        "-Wl,-segalign,0x1000",
        str(src), "-o", str(out),
        "-framework", "Foundation", "-framework", "CoreFoundation",
        "-framework", "IOKit", "-lobjc",
    ])
    run(["codesign", "--force", "--sign", "-", "--pagesize", "4096",
         "--identifier", "org.tb321fu.osk", "--entitlements", str(ent), str(out)])
    # Keep bin/tb321fu-osk available on demand without double-launching Apple Accessibility Keyboard
    # alongside org.tb321fu.liquidkbd.plist.


def build_status_app() -> None:
    src = TOOLS / "tb321fu-status/Tb321fuStatus.m"
    app = STAGE / "Applications/Tb321fuStatus.app"
    macos_dir = app / "Contents/MacOS"
    macos_dir.mkdir(parents=True, exist_ok=True)
    out = macos_dir / "Tb321fuStatus"
    shutil.copyfile(TOOLS / "tb321fu-status/Info.plist", app / "Contents/Info.plist")
    run([
        CLANG, "-target", "arm64e-apple-macos14.0", "-isysroot", SDK,
        "-O2", "-Wall", "-Wextra", "-Werror", "-fobjc-arc", "-fblocks",
        "-Wl,-segalign,0x1000",
        str(src), "-o", str(out),
        "-framework", "AppKit", "-framework", "Foundation", "-framework", "CoreFoundation",
        "-framework", "CoreGraphics", "-framework", "QuartzCore",
        "-framework", "ApplicationServices", "-framework", "IOKit", "-lobjc",
    ])
    run(["codesign", "--force", "--sign", "-", "--pagesize", "4096",
         "--identifier", "org.tb321fu.status", str(out)])
    plist_dst = STAGE / "Library/LaunchAgents/org.tb321fu.status.plist"
    plist_dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(TOOLS / "tb321fu-status/org.tb321fu.status.plist", plist_dst)


def build_video_service() -> None:
    # 37-line VideoToolbox XPC factory plugin for sandboxed Safari / Chrome / QuickTime.
    # Advertises avc1 + hvc1 (matching QcomIris VtHost.cpp) with VTRating=300 (below the
    # host's own rating 400 so unsandboxed clients still decode directly in-process) and
    # omits VTAllowSandboxedDecode so VTDecoderXPCService treats it as sandbox-allowed.
    name = "Tb321fuVideoService"
    bundle = STAGE / "video-plugins" / f"{name}.bundle"
    macos_dir = bundle / "Contents/MacOS"
    macos_dir.mkdir(parents=True, exist_ok=True)

    codecs = [
        {
            "short": "avc",
            "fourcc": ["avc1"],
            "name": "TB321FU QcomIris AVC service",
            "profiles": [66, 77, 100],
            "max_level": 62,
        },
        {
            "short": "hevc",
            "fourcc": ["hvc1", "hev1"],
            "name": "TB321FU QcomIris HEVC Main/Main10 service",
            "profiles": [1, 2, 3],
            "max_level": 186,
        },
        {
            "short": "vp9",
            "fourcc": ["vp09"],
            "name": "TB321FU QcomIris VP9 8/10-bit service",
            "profiles": [0, 2],
            "max_level": 62,
        },
        {
            "short": "av1",
            "fourcc": ["av01"],
            "name": "TB321FU QcomIris AV1 Main 8/10-bit service",
            "profiles": [0],
            "max_level": 62,
        },
    ]
    implementations = []
    for c in codecs:
        per_profile = {
            str(p): {
                "VTIsHardwareAccelerated": True,
                "VTMaxDecodeLevel": c["max_level"],
                "VTMaxPlaybackLevel": c["max_level"],
            }
            for p in c["profiles"]
        }
        implementations.append({
            "CMClassID": "com.apple.videotoolbox.videodecoder",
            "CMClassImplementationID": f"com.unixnu.videodecoder.iris.service.{c['short']}",
            "CMClassImplementationName": c["name"],
            "CMClassImplementationVersion": 1,
            "CMExecutableArchitectures": ["arm64e"],
            "CMFactoryFunction": "Tb321fuVideoServiceCreateInstance",
            "CMMatchingInfo": {
                "VTCodecType": c["fourcc"],
                "VTDecoderCapabilities": {
                    "VTSupportedProfiles": c["profiles"],
                    "VTPerProfileSupport": per_profile,
                },
                "VTIsHardwareAccelerated": True,
                "VTRating": 300,
            },
        })

    info = {
        "CFBundleDevelopmentRegion": "en",
        "CFBundleExecutable": name,
        "CFBundleIdentifier": "org.tb321fu.video.service",
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleName": name,
        "CFBundlePackageType": "BNDL",
        "CFBundleShortVersionString": "1.0",
        "CFBundleVersion": "1",
        "CFBundleSupportedPlatforms": ["MacOSX"],
        "CMClassImplementations": implementations,
        "LSMinimumSystemVersion": "14.0",
    }
    (bundle / "Contents/Info.plist").write_bytes(plistlib.dumps(info, fmt=plistlib.FMT_XML))

    src = TOOLS / "tb321fu-video-service/Tb321fuVideoService.cpp"
    out = macos_dir / name
    run([
        CLANGXX, "-target", "arm64e-apple-macos14.0", "-isysroot", SDK,
        "-std=c++17", "-fno-exceptions", "-fno-rtti", "-O2",
        "-Wall", "-Wextra", "-Werror",
        "-bundle", "-Wl,-segalign,0x1000",
        str(src), "-o", str(out),
        "-framework", "VideoToolbox", "-framework", "CoreFoundation", "-lSystem",
    ])
    out.chmod(0o755)
    run(["codesign", "--force", "--sign", "-", "--pagesize", "4096",
         "--identifier", "org.tb321fu.video.service", str(bundle)])


def build_bt_probe() -> None:
    src = TOOLS / "tb321fu-bt-probe/tb321fu-bt-probe.m"
    out = STAGE / "bin/tb321fu-bt-probe"
    out.parent.mkdir(parents=True, exist_ok=True)
    ent = STAGE / ".bt-probe-entitlements.plist"
    ent.write_bytes(plistlib.dumps({
        "com.apple.private.security.no-container": True,
        "com.apple.private.tcc.allow": ["kTCCServiceBluetoothAlways"],
    }, fmt=plistlib.FMT_XML))
    run([
        CLANG, "-target", "arm64e-apple-macos14.0", "-isysroot", SDK,
        "-O2", "-Wall", "-Wextra", "-Wno-deprecated-declarations", "-fobjc-arc", "-fblocks",
        "-Wl,-segalign,0x1000",
        str(src), "-o", str(out),
        "-framework", "CoreAudio", "-framework", "CoreBluetooth",
        "-framework", "Foundation", "-framework", "IOBluetooth", "-lobjc",
    ])
    run(["codesign", "--force", "--sign", "-", "--pagesize", "4096",
         "--identifier", "org.tb321fu.bt-probe", "--entitlements", str(ent), str(out)])
    ent.unlink()


def build_colorspace() -> None:
    src = TOOLS / "tb321fu-colorspace/tb321fu-colorspace.c"
    out = STAGE / "bin/tb321fu-colorspace"
    out.parent.mkdir(parents=True, exist_ok=True)
    run([
        CLANG, "-target", "arm64e-apple-macos14.0", "-isysroot", SDK,
        "-O2", "-Wall", "-Wextra", "-Werror",
        "-Wl,-segalign,0x1000",
        str(src), "-o", str(out),
        "-framework", "ApplicationServices", "-framework", "ColorSync", "-framework", "CoreFoundation",
    ])
    run(["codesign", "--force", "--sign", "-", "--pagesize", "4096",
         "--identifier", "org.tb321fu.colorspace", str(out)])
    plist_dst = STAGE / "Library/LaunchAgents/org.tb321fu.colorspace.plist"
    plist_dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(TOOLS / "tb321fu-colorspace/org.tb321fu.colorspace.plist", plist_dst)


def build_bootguard() -> None:
    src = TOOLS / "tb321fu-bootguard/tb321fu-bootguard.m"
    out = STAGE / "bin/tb321fu-bootguard"
    out.parent.mkdir(parents=True, exist_ok=True)
    run([
        CLANG, "-target", "arm64e-apple-macos14.0", "-isysroot", SDK,
        "-O2", "-Wall", "-Wextra", "-Werror", "-fobjc-arc",
        "-I", str(TOOLS / "tb321fu-bootguard"),
        "-Wl,-segalign,0x1000",
        str(src), "-o", str(out),
        "-framework", "Foundation", "-framework", "IOKit", "-lobjc",
    ])
    run(["codesign", "--force", "--sign", "-", "--pagesize", "4096",
         "--identifier", "com.tb321fu.bootguard", str(out)])
    plist_dst = STAGE / "Library/LaunchDaemons/com.tb321fu.bootguard.plist"
    plist_dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(TOOLS / "tb321fu-bootguard/com.tb321fu.bootguard.plist", plist_dst)


def build_collect_diag() -> None:
    src = TOOLS / "tb321fu-collect-diag/tb321fu-collect-diag.m"
    out = STAGE / "bin/tb321fu-collect-diag"
    out.parent.mkdir(parents=True, exist_ok=True)
    run([
        CLANG, "-target", "arm64e-apple-macos14.0", "-isysroot", SDK,
        "-O2", "-Wall", "-Wextra", "-Werror", "-fobjc-arc",
        "-Wl,-segalign,0x1000",
        str(src), "-o", str(out),
        "-framework", "Foundation", "-lobjc",
    ])
    run(["codesign", "--force", "--sign", "-", "--pagesize", "4096",
         "--identifier", "org.tb321fu.collect-diag", str(out)])


def build_thermald() -> None:
    src = TOOLS / "tb321fu-thermald/tb321fu-thermald.m"
    out = STAGE / "bin/tb321fu-thermald"
    out.parent.mkdir(parents=True, exist_ok=True)
    run([
        CLANG, "-target", "arm64e-apple-macos14.0", "-isysroot", SDK,
        "-O2", "-Wall", "-Wextra", "-Werror", "-fobjc-arc", "-fblocks",
        "-Wl,-segalign,0x1000",
        str(src), "-o", str(out),
        "-framework", "Foundation", "-framework", "CoreFoundation",
        "-framework", "IOKit", "-lobjc",
    ])
    run(["codesign", "--force", "--sign", "-", "--pagesize", "4096",
         "--identifier", "com.tb321fu.thermald", str(out)])
    plist_dst = STAGE / "Library/LaunchDaemons/com.tb321fu.thermald.plist"
    plist_dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(TOOLS / "tb321fu-thermald/com.tb321fu.thermald.plist", plist_dst)


def stage_daemons() -> None:
    bin_dir = STAGE / "bin"
    ld_dir = STAGE / "Library/LaunchDaemons"
    bin_dir.mkdir(parents=True, exist_ok=True)
    ld_dir.mkdir(parents=True, exist_ok=True)

    for src, dst_name in (
        (TOOLS / "tb321fu-persist/tb321fu-persist.sh", "tb321fu-persist"),
        (TOOLS / "tb321fu-wifi-kick/tb321fu-airportd-kick.sh", "tb321fu-airportd-kick"),
    ):
        dst = bin_dir / dst_name
        shutil.copyfile(src, dst)
        dst.chmod(0o755)

    for plist in (
        TOOLS / "tb321fu-persist/com.tb321fu.persist.plist",
        TOOLS / "tb321fu-wifi-kick/com.tb321fu.airportd-kick.plist",
    ):
        shutil.copyfile(plist, ld_dir / plist.name)


def build_apfs_boot_util() -> None:
    src = TOOLS / "apfs_boot_util_tb321fu.c"
    out = ROOT / ".cache/tb321fu-bootshim-stage/bootshim/apfs_boot_util"
    out.parent.mkdir(parents=True, exist_ok=True)
    run([
        CLANG, "-target", "arm64e-apple-macos14.0", "-isysroot", SDK,
        "-O2", "-Wall", "-Wextra", "-Werror",
        "-Wl,-segalign,0x1000",
        str(src), "-o", str(out),
        "-framework", "CoreFoundation",
    ])
    run(["codesign", "--force", "--sign", "-", "--pagesize", "4096",
         "--identifier", "com.apple.apfs_boot_util", str(out)])


def build_touch_control() -> None:
    src = TOOLS / "tb321fu-touch-control/tb321fu-touch-control.m"
    out = STAGE / "bin/tb321fu-touch-control"
    out.parent.mkdir(parents=True, exist_ok=True)
    ent = STAGE / ".postevent-entitlements.plist"
    ent.write_bytes(plistlib.dumps({
        "com.apple.private.tcc.allow": ["kTCCServicePostEvent"],
    }, fmt=plistlib.FMT_XML))
    run([
        CLANG, "-target", "arm64e-apple-macos14.0", "-isysroot", SDK,
        "-O2", "-Wall", "-Wextra", "-Werror", "-fobjc-arc", "-fblocks",
        "-Wl,-segalign,0x1000",
        str(src), "-o", str(out),
        "-framework", "AppKit", "-framework", "Foundation",
        "-framework", "CoreGraphics", "-lobjc",
    ])
    run(["codesign", "--force", "--sign", "-", "--pagesize", "4096",
         "--identifier", "org.tb321fu.touch-control", "--entitlements", str(ent), str(out)])
    ent.unlink()
    plist_dst = STAGE / "Library/LaunchAgents/org.tb321fu.touch-control.plist"
    plist_dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(TOOLS / "tb321fu-touch-control/org.tb321fu.touch-control.plist", plist_dst)


def build_liquid_keyboard() -> None:
    src = TOOLS / "tb321fu-osk/Tb321fuLiquidKeyboard.mm"
    out = STAGE / "bin/tb321fu-liquidkbd"
    out.parent.mkdir(parents=True, exist_ok=True)
    ent = STAGE / ".liquidkbd-entitlements.plist"
    ent.write_bytes(plistlib.dumps({
        "com.apple.private.tcc.allow": ["kTCCServicePostEvent"],
        "com.apple.private.SkyLight.accessibility.ui": True,
        "com.apple.private.accessibility.secureTap": True,
        "com.apple.private.hid.client.event-dispatch": True,
        "com.apple.private.accessibility.visuals": True,
    }, fmt=plistlib.FMT_XML))
    run([
        CLANGXX, "-target", "arm64e-apple-macos14.0", "-isysroot", SDK,
        "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror", "-fobjc-arc", "-fblocks",
        "-I", str(TOOLS / "tb321fu-osk"),
        "-Wl,-segalign,0x1000",
        str(src), "-o", str(out),
        "-framework", "AppKit", "-framework", "Foundation",
        "-framework", "CoreGraphics", "-framework", "IOKit", "-lobjc",
    ])
    run(["codesign", "--force", "--sign", "-", "--pagesize", "4096",
         "--identifier", "org.tb321fu.liquidkbd", "--entitlements", str(ent), str(out)])
    ent.unlink()
    plist_dst = STAGE / "Library/LaunchAgents/org.tb321fu.liquidkbd.plist"
    plist_dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(TOOLS / "tb321fu-osk/org.tb321fu.liquidkbd.plist", plist_dst)


def build_unlock_suite() -> None:
    udir = TOOLS / "tb321fu-unlock"
    # 1. Root daemon tb321fu-unlockd
    daemon_out = STAGE / "bin/tb321fu-unlockd"
    daemon_out.parent.mkdir(parents=True, exist_ok=True)
    run([
        CLANG, "-target", "arm64e-apple-macos14.0", "-isysroot", SDK,
        "-O2", "-Wall", "-Wextra", "-Werror", "-fobjc-arc",
        "-I", str(udir), "-Wl,-segalign,0x1000",
        str(udir / "tb321fu-unlockd.m"), "-o", str(daemon_out),
        "-framework", "Foundation", "-framework", "Security", "-lobjc",
    ])
    run(["codesign", "--force", "--sign", "-", "--pagesize", "4096",
         "--identifier", "com.tb321fu.unlockd", str(daemon_out)])
    plist_dst = STAGE / "Library/LaunchDaemons/com.tb321fu.unlockd.plist"
    plist_dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(udir / "com.tb321fu.unlockd.plist", plist_dst)

    # 2. CLI & AuthDB manager tb321fu-unlock-ctl
    ctl_out = STAGE / "bin/tb321fu-unlock-ctl"
    run([
        CLANG, "-target", "arm64e-apple-macos14.0", "-isysroot", SDK,
        "-O2", "-Wall", "-Wextra", "-Werror", "-fobjc-arc",
        "-I", str(udir), "-Wl,-segalign,0x1000",
        str(udir / "tb321fu-unlock-ctl.m"), "-o", str(ctl_out),
        "-framework", "Foundation", "-framework", "Security", "-lobjc",
    ])
    run(["codesign", "--force", "--sign", "-", "--pagesize", "4096",
         "--identifier", "org.tb321fu.unlock-ctl", str(ctl_out)])

    # 3. AuthorizationPlugin bundle (staged under security-plugins/ for automatic TrustCache CDHash)
    bundle = STAGE / "security-plugins/Tb321fuUnlockPlugin.bundle"
    macos_dir = bundle / "Contents/MacOS"
    macos_dir.mkdir(parents=True, exist_ok=True)
    info = {
        "CFBundleDevelopmentRegion": "en",
        "CFBundleExecutable": "Tb321fuUnlockPlugin",
        "CFBundleIdentifier": "org.tb321fu.unlock.plugin",
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleName": "Tb321fuUnlockPlugin",
        "CFBundlePackageType": "BNDL",
        "CFBundleShortVersionString": "1.0",
        "CFBundleVersion": "1",
        "LSMinimumSystemVersion": "14.0",
    }
    (bundle / "Contents/Info.plist").write_bytes(plistlib.dumps(info, fmt=plistlib.FMT_XML))
    plugin_out = macos_dir / "Tb321fuUnlockPlugin"
    run([
        CLANG, "-target", "arm64e-apple-macos14.0", "-isysroot", SDK,
        "-O2", "-Wall", "-Wextra", "-Werror", "-fobjc-arc", "-fblocks",
        "-I", str(udir), "-bundle", "-Wl,-segalign,0x1000",
        str(udir / "Tb321fuUnlockPlugin.m"), "-o", str(plugin_out),
        "-framework", "AppKit", "-framework", "Foundation", "-framework", "Security", "-lobjc",
    ])
    plugin_out.chmod(0o755)
    run(["codesign", "--force", "--sign", "-", "--pagesize", "4096",
         "--identifier", "org.tb321fu.unlock.plugin", str(bundle)])


def build_ipa_catalyst() -> None:
    idir = TOOLS / "tb321fu-ipa-catalyst"
    out = STAGE / "bin/tb321fu-ipa-catalyst"
    out.parent.mkdir(parents=True, exist_ok=True)
    run([
        CLANG, "-target", "arm64e-apple-macos14.0", "-isysroot", SDK,
        "-O2", "-Wall", "-Wextra", "-Werror", "-fobjc-arc",
        "-I", str(idir), "-Wl,-segalign,0x1000",
        str(idir / "tb321fu-ipa-catalyst.m"), "-o", str(out),
        "-framework", "Foundation", "-lobjc",
    ])
    run(["codesign", "--force", "--sign", "-", "--pagesize", "4096",
         "--identifier", "org.tb321fu.ipa-catalyst", str(out)])


def build_gamemode() -> None:
    gdir = TOOLS / "tb321fu-gamemode"
    out = STAGE / "bin/tb321fu-gamemode"
    out.parent.mkdir(parents=True, exist_ok=True)
    run([
        CLANG, "-target", "arm64e-apple-macos14.0", "-isysroot", SDK,
        "-O2", "-Wall", "-Wextra", "-Werror", "-fobjc-arc", "-fblocks",
        "-Wl,-segalign,0x1000",
        str(gdir / "tb321fu-gamemode.m"), "-o", str(out),
        "-framework", "AppKit", "-framework", "Foundation",
        "-framework", "CoreGraphics", "-framework", "IOKit", "-lobjc",
    ])
    run(["codesign", "--force", "--sign", "-", "--pagesize", "4096",
         "--identifier", "org.tb321fu.gamemode", str(out)])
    plist_dst = STAGE / "Library/LaunchAgents/org.tb321fu.gamemode.plist"
    plist_dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(gdir / "org.tb321fu.gamemode.plist", plist_dst)


def main() -> None:
    if STAGE.exists():
        shutil.rmtree(STAGE)
    STAGE.mkdir(parents=True, exist_ok=True)
    build_display_override()
    build_rotated()
    build_osk()
    build_status_app()
    build_video_service()
    build_bt_probe()
    build_colorspace()
    build_bootguard()
    build_collect_diag()
    build_thermald()
    build_touch_control()
    build_liquid_keyboard()
    build_unlock_suite()
    build_ipa_catalyst()
    build_gamemode()
    build_apfs_boot_util()
    stage_daemons()
    print(f"[OK] All Batch A + Batch B UX/system tools staged under {STAGE}")


if __name__ == "__main__":
    main()
