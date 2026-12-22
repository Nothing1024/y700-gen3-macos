#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Kick airportd once per boot session if WCN7850 firmware finished loading after airportd started,
# ensuring Control Center and System Settings -> Wi-Fi adopt the IO80211Interface reliably every boot.
set -u
say() { /usr/bin/logger -t tb321fu-airportd-kick "$*"; }

boot=$(/usr/sbin/sysctl -n kern.bootsessionuuid 2>/dev/null) || exit 0
[ -n "$boot" ] || exit 0
marker=/var/run/tb321fu-airportd-kick
[ "$(/bin/cat "$marker" 2>/dev/null)" != "$boot" ] || exit 0

# Wait up to 90s for ShengWifiInterface (WCN7850) to publish its BSD Name
bsd=""
i=0
while [ "$i" -lt 90 ]; do
    bsd=$(/usr/sbin/ioreg -l -r -c ShengWifiInterface -d 1 2>/dev/null |
        /usr/bin/sed -n 's/.*"BSD Name" = "\(en[0-9]*\)".*/\1/p' | /usr/bin/head -n 1)
    [ -n "$bsd" ] && break
    /bin/sleep 1
    i=$((i + 1))
done
[ -n "$bsd" ] || exit 0

# Give airportd 8s to adopt naturally; check SCDynamicStore AirPort state key for this interface.
/bin/sleep 8
adopted=$(printf 'show State:/Network/Interface/%s/AirPort\n' "$bsd" | /usr/sbin/scutil 2>/dev/null || true)
case "$adopted" in
    *"POWER"*|*"AirPort"*|*"<dictionary>"*)
        say "airportd already adopted $bsd naturally (after ${i}s)"
        ;;
    *)
        say "$bsd appeared after airportd startup (after ${i}s); kickstarting system/com.apple.airportd"
        /bin/launchctl kickstart -k system/com.apple.airportd >/dev/null 2>&1 || true
        ;;
esac
printf '%s\n' "$boot" > "$marker"
exit 0
