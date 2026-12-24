#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Safe pure-RAM fastboot boot wrapper for Lenovo Legion Y700 Gen 3 (TB321FU / kirby).
# Strictly zero-flash (never calls `fastboot flash` or `fastboot erase`), enforces explicit
# --serial when multiple devices are attached, blocks accidental initdata Data wipes, and
# blocks dev/diagd images unless --allow-dev is passed explicitly.
set -euo pipefail

IMAGE=""
SERIAL=""
DRY_RUN=0
INIT_DATA_CONFIRM=0
ALLOW_DEV=0

usage() {
    cat <<'EOF'
Usage: bash scripts/boot-tb321fu-macos.sh --image <path/to/*.img> [options]

Options:
  --image PATH          Path to TB321FU macOS 27.3 boot image (*_live.img or *_initdata.img)
  --serial SERIAL       Explicit fastboot device serial (mandatory if >1 device is attached)
  --dry-run             Validate image and fastboot preconditions without booting
  --init-data-confirm   Required to boot an *_initdata.img (WIPES & re-initializes APFS Data!)
  --allow-dev           Required to boot a *_dev_* / *diagd* debug image
  -h, --help            Show this help message
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --image) IMAGE="${2:-}"; shift 2 ;;
        --serial) SERIAL="${2:-}"; shift 2 ;;
        --dry-run) DRY_RUN=1; shift ;;
        --init-data-confirm) INIT_DATA_CONFIRM=1; shift ;;
        --allow-dev) ALLOW_DEV=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "[ERR] Unknown argument: $1" >&2; usage >&2; exit 2 ;;
    esac
done

if [[ -z "$IMAGE" ]]; then
    echo "[ERR] --image is required" >&2
    usage >&2
    exit 2
fi

if [[ ! -f "$IMAGE" ]]; then
    echo "[ERR] Boot image not found: $IMAGE" >&2
    exit 1
fi

BASE_LOW="$(basename "$IMAGE" | tr '[:upper:]' '[:lower:]')"
if [[ "$BASE_LOW" == *initdata* ]] && [[ "$INIT_DATA_CONFIRM" -ne 1 ]]; then
    echo "[ERR] Refusing to boot initdata image '$IMAGE' without --init-data-confirm." >&2
    echo "      *_initdata.img initializes/WIPES the persistent APFS Data volume on sda17!" >&2
    echo "      For daily boots that preserve your data, use *_live.img instead." >&2
    exit 3
fi

if [[ ( "$BASE_LOW" == *diagd* || "$BASE_LOW" == *_dev_* ) ]] && [[ "$ALLOW_DEV" -ne 1 ]]; then
    echo "[ERR] Refusing to boot dev/diagd image '$IMAGE' without --allow-dev." >&2
    echo "      Daily use should boot a release (no-diagd) *_live.img." >&2
    exit 4
fi

# Verify Android Boot magic ("ANDROID!") in first 8 bytes
MAGIC="$(dd if="$IMAGE" bs=8 count=1 2>/dev/null | LC_ALL=C tr -cd 'A-Z!')"
if [[ "$MAGIC" != "ANDROID!" ]]; then
    echo "[ERR] '$IMAGE' does not start with ANDROID! boot header magic." >&2
    exit 5
fi

if command -v shasum >/dev/null 2>&1; then
    IMG_SHA="$(shasum -a 256 "$IMAGE" | awk '{print $1}')"
elif command -v sha256sum >/dev/null 2>&1; then
    IMG_SHA="$(sha256sum "$IMAGE" | awk '{print $1}')"
else
    IMG_SHA="(sha256 tool unavailable)"
fi
echo "[OK] Image verified: $IMAGE"
echo "     SHA-256: $IMG_SHA"

if ! command -v fastboot >/dev/null 2>&1; then
    echo "[ERR] fastboot not found in PATH" >&2
    exit 1
fi

FB_LIST="$(fastboot devices 2>/dev/null | awk 'NF >= 2 {print $1}')"
FB_COUNT="$(printf '%s\n' "$FB_LIST" | awk 'NF {c++} END {print c+0}')"

if [[ -z "$SERIAL" ]]; then
    if [[ "$FB_COUNT" -eq 0 ]]; then
        if [[ "$DRY_RUN" -eq 1 ]]; then
            echo "[DRY-RUN] No fastboot device connected (image validation passed)."
            echo "[DRY-RUN] Would run: fastboot -s <SERIAL> boot \"$IMAGE\""
            exit 0
        fi
        echo "[ERR] No fastboot device detected." >&2
        echo "      Hold Power + Vol-Down for ~8-10s to enter Bootloader Fastboot." >&2
        echo "      Note: on Y700 Gen 3 (dual USB-C), Fastboot enumerates on the primary port." >&2
        exit 6
    elif [[ "$FB_COUNT" -gt 1 ]]; then
        echo "[ERR] Multiple fastboot devices detected; pass --serial <SERIAL> explicitly:" >&2
        printf '      %s\n' $FB_LIST >&2
        exit 7
    else
        SERIAL="$(printf '%s\n' "$FB_LIST" | head -n 1)"
    fi
else
    if ! printf '%s\n' "$FB_LIST" | grep -qx "$SERIAL"; then
        if [[ "$DRY_RUN" -eq 1 ]]; then
            echo "[DRY-RUN] Requested serial '$SERIAL' not currently attached (image validation passed)."
            echo "[DRY-RUN] Would run: fastboot -s \"$SERIAL\" boot \"$IMAGE\""
            exit 0
        fi
        echo "[ERR] Requested fastboot serial '$SERIAL' not found." >&2
        exit 6
    fi
fi

# Read-only bootloader preconditions
IS_USER="$(fastboot -s "$SERIAL" getvar is-userspace 2>&1 | awk -F':' '/is-userspace:/ {gsub(/[[:space:]]/, "", $2); print $2}')"
UNLOCKED="$(fastboot -s "$SERIAL" getvar unlocked 2>&1 | awk -F':' '/unlocked:/ {gsub(/[[:space:]]/, "", $2); print $2}')"
SLOT="$(fastboot -s "$SERIAL" getvar current-slot 2>&1 | awk -F':' '/current-slot:/ {gsub(/[[:space:]]/, "", $2); print $2}')"

echo "[OK] Fastboot ($SERIAL): is-userspace=${IS_USER:-?} unlocked=${UNLOCKED:-?} current-slot=${SLOT:-?}"

if [[ "$IS_USER" != "no" ]]; then
    echo "[ERR] Device is in userspace fastbootd (is-userspace=$IS_USER), not Bootloader Fastboot." >&2
    exit 8
fi
if [[ "$UNLOCKED" != "yes" ]]; then
    echo "[ERR] Bootloader is not unlocked (unlocked=$UNLOCKED)." >&2
    exit 9
fi

if [[ "$DRY_RUN" -eq 1 ]]; then
    echo "[DRY-RUN] All checks passed. Command to execute:"
    echo "  fastboot -s \"$SERIAL\" boot \"$IMAGE\""
    exit 0
fi

echo "[RUN] Pure-RAM boot (0 bytes written to boot/recovery): fastboot -s \"$SERIAL\" boot \"$IMAGE\""
exec fastboot -s "$SERIAL" boot "$IMAGE"
