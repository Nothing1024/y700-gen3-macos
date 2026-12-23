#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Persist NVRAM variables (brightness, startup volume, Wi-Fi preferred-networks, loginwindow language)
# and monotonic clock floor across reboots on TB321FU (no hardware NVRAM), plus set unique hostname once.
set -u
umask 077
dir=/private/var/db/tb321fu-persist
saved=$dir/nvram.txt
baseline=$dir/nvram-boot.txt
rtcoff=$dir/rtc-offset.txt
clock=/private/var/db/tb321fu-clock
/bin/mkdir -p "$dir" && /bin/chmod 700 "$dir"

say() { printf 'tb321fu-persist: %s\n' "$*"; }

current() {
    dump=$(/usr/sbin/nvram -p 2>/dev/null) || return 1
    printf '%s\n' "$dump" | /usr/bin/awk -F '\t' '
        NF >= 2 && $1 != "" { found = 1; print }
        END { if (!found) exit 1 }'
}

keep() {
    /usr/bin/awk -F '\t' -v base="$baseline" '
        BEGIN {
            while ((status = getline line < base) > 0) { split(line, f, "\t"); skip[f[1]] = 1 }
            if (status < 0) exit 1
        }
        !($1 in skip) && $1 != "boot-args" && $1 != "aapl,panic-info" && $1 !~ /^panicmedic/'
}

write_records() { [ -z "$1" ] || printf '%s\n' "$1"; }

save() {
    # Persist PMK8550 RTC wall-clock offset ONLY when changed (no 60s disk churn).
    rtc_s=$(/usr/sbin/sysctl -n kern.tb321fu.rtc_seconds 2>/dev/null || true)
    now_s=$(/bin/date -u +%s 2>/dev/null || true)
    if [ -n "$rtc_s" ] && [ "$rtc_s" -gt 0 ] 2>/dev/null && [ -n "$now_s" ] && [ "$now_s" -ge 1704067200 ] 2>/dev/null; then
        cur_off=$((now_s - rtc_s))
        if ! printf '%s\n' "$cur_off" | /usr/bin/cmp -s - "$rtcoff" 2>/dev/null; then
            /usr/sbin/sysctl -w "kern.tb321fu.rtc_offset=$cur_off" >/dev/null 2>&1 || true
            printf '%s\n' "$cur_off" > "$rtcoff.new" && /bin/mv -f "$rtcoff.new" "$rtcoff"
        fi
    fi
    records=$(current) || return 1
    records=$(printf '%s\n' "$records" | keep) || return 1
    write_records "$records" | /usr/bin/cmp -s - "$saved" 2>/dev/null && return 0
    write_records "$records" > "$saved.new" && /bin/mv -f "$saved.new" "$saved"
}

session=$(/usr/sbin/sysctl -n kern.bootsessionuuid 2>/dev/null)
if [ "$session" != "$(/bin/cat "$dir/session" 2>/dev/null)" ]; then
    if [ -s "$rtcoff" ]; then
        saved_off=$(/bin/cat "$rtcoff" 2>/dev/null | /usr/bin/awk '/^-?[0-9]+$/ { print; exit }')
        rtc_s=$(/usr/sbin/sysctl -n kern.tb321fu.rtc_seconds 2>/dev/null || true)
        if [ -n "$saved_off" ] && [ -n "$rtc_s" ] && [ "$rtc_s" -gt 0 ] 2>/dev/null; then
            wall_s=$((rtc_s + saved_off))
            floor_s=$(/usr/bin/stat -f %m "$clock" 2>/dev/null || echo 1704067200)
            now_s=$(/bin/date -u +%s 2>/dev/null || echo 0)
            if [ "$wall_s" -ge 1704067200 ] && [ "$wall_s" -le 2524608000 ] && [ "$wall_s" -ge "$floor_s" ]; then
                /usr/sbin/sysctl -w "kern.tb321fu.rtc_offset=$saved_off" >/dev/null 2>&1 || true
                if [ "$wall_s" -gt "$now_s" ]; then
                    # Apply accurate PMK8550 hardware RTC wall time immediately at boot.
                    fmt=$(/bin/date -u -r "$wall_s" +%m%d%H%M%Y.%S 2>/dev/null || true)
                    [ -n "$fmt" ] && /bin/date -u "$fmt" >/dev/null 2>&1 &&
                        say "applied PMK8550 RTC wall time (rtc=$rtc_s off=$saved_off)"
                fi
            fi
        fi
    fi
    if ! current > "$baseline.new" || ! /bin/mv -f "$baseline.new" "$baseline"; then
        /bin/rm -f "$baseline.new"
        say "could not capture boot NVRAM"
        exit 1
    fi
    if [ -s "$saved" ]; then
        keep < "$saved" > "$dir/restore.txt" || exit 1
        restored=0 refused=
        while IFS= read -r line; do
            printf '%s\n' "$line" > "$dir/one.txt"
            if /usr/sbin/nvram -f "$dir/one.txt" 2>/dev/null; then
                restored=$((restored + 1))
            else
                refused="$refused ${line%%	*}"
            fi
        done < "$dir/restore.txt"
        /bin/rm -f "$dir/one.txt"
        [ -s "$dir/restore.txt" ] && say "restored $restored NVRAM var(s)${refused:+; refused:$refused}"
    fi
    printf '%s\n' "$session" > "$dir/session"
fi

default_name() {
    base=$(printf '%s' "$1" | /usr/bin/sed -E 's/ \([0-9]+\)$//')
    [ -z "$(printf '%s' "$base" | /usr/bin/tr -d '[:space:]')" ] && return 0
    for model in Mac MacBook "MacBook Air" "MacBook Pro" "Mac mini" "Mac Studio" "Mac Pro" iMac "iMac Pro"; do
        case "$base" in
            "$model" | *"'s $model" | *"’s $model") return 0 ;;
        esac
    done
    [ "$base" = localhost ] && return 0
    return 1
}

if [ ! -f "$dir/named" ]; then
    name=$(/usr/sbin/scutil --get ComputerName 2>&1)
    status=$?
    if [ "$status" -ne 0 ]; then
        case "$name" in
            *"not set"*) name= ; status=0 ;;
            *) say "computer name unreadable ($name)" ;;
        esac
    fi
    if [ "$status" -eq 0 ]; then
        if ! default_name "$name"; then
            /usr/bin/touch "$dir/named"
        else
            mac=$(/sbin/ifconfig en0 2>/dev/null | /usr/bin/awk '/ether / {print $2; exit}' | /usr/bin/tr -d ':')
            suffix=$(printf '%s' "$mac" | /usr/bin/cut -c9-12 | /usr/bin/tr a-f A-F)
            if [ -z "$suffix" ]; then
                suffix=$(/usr/sbin/ioreg -rd1 -c IOPlatformExpertDevice |
                    /usr/bin/sed -n 's/.*"IOPlatformUUID" = "\([0-9A-F]\{4\}\).*/\1/p' | /usr/bin/head -n 1)
            fi
            if [ -n "$suffix" ] && /usr/sbin/scutil --set ComputerName "Lenovo Legion Y700 ($suffix)" &&
                /usr/sbin/scutil --set LocalHostName "Lenovo-Legion-Y700-$suffix"; then
                /usr/bin/touch "$dir/named"
                say "computer name Lenovo Legion Y700 ($suffix)"
            fi
        fi
    fi
fi

# Wave 0 idempotent system defaults & crash-looping daemon suppression:
# Run in a subshell with umask 022 so system preference & launchd-disabled plists
# are created world-readable (0644) rather than 0600 under this script's private umask 077.
(
    umask 022
    launchd_db=/private/var/db/com.apple.xpc.launchd
    disable_launchd_job() {
        target=$1
        domain=${target%/*}
        label=${target##*/}
        case $(/bin/launchctl print-disabled "$domain" 2>/dev/null) in
            *"\"$label\" => disabled"*) ;;
            *)
                case $domain in
                    gui/*)
                        plist=$launchd_db/disabled.${domain#gui/}.plist
                        cur=$(/usr/libexec/PlistBuddy -c "Print :$label" "$plist" 2>/dev/null || true)
                        if [ "$cur" = "false" ]; then
                            /usr/libexec/PlistBuddy -c "Set :$label true" "$plist" 2>/dev/null || true
                        elif [ "$cur" != "true" ]; then
                            /usr/libexec/PlistBuddy -c "Add :$label bool true" "$plist" >/dev/null 2>&1 || true
                        fi
                        [ -f "$plist" ] && /bin/chmod 644 "$plist" 2>/dev/null || true
                        /bin/launchctl print "$domain" >/dev/null 2>&1 &&
                            /bin/launchctl disable "$target" 2>/dev/null || true
                        ;;
                    *)
                        /bin/launchctl disable "$target" 2>/dev/null && say "disabled $target"
                        ;;
                esac
                ;;
        esac
        state=$(/bin/launchctl print "$target" 2>/dev/null) || return 0
        case $state in
            *"state = running"*) ;;
            *) /bin/launchctl bootout "$target" 2>/dev/null || true ;;
        esac
    }

    for sys_job in \
        com.apple.watchdogd \
        com.apple.mobileactivationd \
        com.apple.prngseedd \
        com.apple.security.xprotectd \
        com.apple.endpointsecurity.endpointsecurityd \
        com.apple.modelcatalogd; do
        disable_launchd_job "system/$sys_job"
    done
    for home in /Users/*; do
        uid=$(/usr/bin/stat -f %u "$home" 2>/dev/null) || continue
        [ "$uid" -ge 501 ] && disable_launchd_job "gui/$uid/com.apple.ModelCatalogAgent"
    done

    # 2. BLE GATT MTU=512 on com.apple.MobileBluetooth.debug (prevents >512B HID report map truncation)
    #    and keep Classic inquiry/pairing ScanEnhancements enabled.
    bt=/Library/Preferences/com.apple.MobileBluetooth.debug
    /usr/bin/defaults read "$bt" ScanEnhancements 2>/dev/null | /usr/bin/grep -q DisableScanEnhancements && {
        /usr/bin/defaults delete "$bt" ScanEnhancements && say "removed DisableScanEnhancements"
    }
    /usr/bin/defaults read "$bt" GATT 2>/dev/null | /usr/bin/grep -q 'MTU = 512;' || {
        /usr/bin/defaults write "$bt" GATT -dict-add MTU -int 512 && say "configured MobileBluetooth.debug GATT MTU=512"
    }
    [ -f "$bt.plist" ] && /bin/chmod 644 "$bt.plist" 2>/dev/null || true

    # 3. ScreenSharingServer preventHighPerformanceConnections=true (avoids missing HEVC 4:4:4 HW encoder).
    ss=/Library/Preferences/com.apple.ScreenSharingServer
    /usr/bin/defaults read "$ss" hostSettings 2>/dev/null | /usr/bin/grep -q 'preventHighPerformanceConnections = 1;' || {
        /usr/bin/defaults write "$ss" hostSettings -dict-add preventHighPerformanceConnections -bool true &&
            say "configured ScreenSharingServer preventHighPerformanceConnections=true"
    }
    [ -f "$ss.plist" ] && /bin/chmod 644 "$ss.plist" 2>/dev/null || true

    # 4. Keep legacy Assistive Control disabled on LoginWindow too now that org.tb321fu.liquidkbd
    #    runs natively in both Aqua and LoginWindow via SkyLight Lock-Screen Space (level 500).
    lw=/Library/Preferences/com.apple.loginwindow
    /usr/bin/defaults read "$lw" accessibilitySettings 2>/dev/null | /usr/bin/grep -q 'virtualKeyboardOnOff = 1;' && {
        /usr/bin/defaults write "$lw" accessibilitySettings -dict virtualKeyboardOnOff -bool false AssistiveControlType -int 0 &&
            say "disabled legacy LoginWindow Assistive Control in favor of Liquid Glass keyboard"
    }
    [ -f "$lw.plist" ] && /bin/chmod 644 "$lw.plist" 2>/dev/null || true

    # 5. One-time Wave 2 migration: remove legacy pre-Wave-2 org.tb321fu.osk.plist left on persistent
    #    Data partitions so Apple's black Accessibility Keyboard (Assistive Control) does not launch
    #    on top of Wave 2's Liquid Glass Pinyin keyboard (org.tb321fu.liquidkbd).
    if [ ! -f "$dir/migrated-liquidkbd" ] && [ -f /Library/LaunchAgents/org.tb321fu.liquidkbd.plist ]; then
        if [ -f /Library/LaunchAgents/org.tb321fu.osk.plist ]; then
            /bin/rm -f /Library/LaunchAgents/org.tb321fu.osk.plist &&
                say "removed legacy org.tb321fu.osk.plist in favor of org.tb321fu.liquidkbd"
        fi
        for home in /Users/*; do
            uid=$(/usr/bin/stat -f %u "$home" 2>/dev/null) || continue
            gid=$(/usr/bin/stat -f %g "$home" 2>/dev/null) || continue
            user=$(/usr/bin/stat -f %Su "$home" 2>/dev/null) || continue
            if [ "$uid" -ge 501 ] && [ -n "$user" ]; then
                /bin/launchctl bootout "gui/$uid/org.tb321fu.osk" >/dev/null 2>&1 || true
                ua_plist="$home/Library/Preferences/com.apple.universalaccess.plist"
                if [ -f "$ua_plist" ]; then
                    /usr/bin/defaults write "$ua_plist" virtualKeyboardOnOff -bool false >/dev/null 2>&1 || true
                    /usr/sbin/chown "$uid:$gid" "$ua_plist" >/dev/null 2>&1 || true
                fi
                if /bin/launchctl print "gui/$uid" >/dev/null 2>&1 && [ -x /private/var/ngpu/bin/tb321fu-osk ]; then
                    /bin/launchctl asuser "$uid" /usr/bin/sudo -u "$user" /private/var/ngpu/bin/tb321fu-osk --hide >/dev/null 2>&1 || true
                fi
            fi
        done
        /usr/bin/touch "$dir/migrated-liquidkbd" 2>/dev/null || true
    fi
)

trap 'save || say "could not save NVRAM"; /usr/bin/touch "$clock"; exit 0' TERM INT HUP
/usr/bin/touch "$clock"
ticks=0
while :; do
    save || say "could not save NVRAM"
    ticks=$((ticks + 1))
    if [ "$ticks" -ge 10 ]; then
        /usr/bin/touch "$clock"
        ticks=0
    fi
    /bin/sleep 60 &
    wait $!
done
