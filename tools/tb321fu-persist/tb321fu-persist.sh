#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Persist NVRAM variables (brightness, startup volume, Wi-Fi preferred-networks, loginwindow language)
# and monotonic clock floor across reboots on TB321FU (no hardware NVRAM), plus set unique hostname once.
set -u
umask 077
dir=/private/var/db/tb321fu-persist
saved=$dir/nvram.txt
baseline=$dir/nvram-boot.txt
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
    records=$(current) || return 1
    records=$(printf '%s\n' "$records" | keep) || return 1
    write_records "$records" | /usr/bin/cmp -s - "$saved" 2>/dev/null && return 0
    write_records "$records" > "$saved.new" && /bin/mv -f "$saved.new" "$saved"
}

session=$(/usr/sbin/sysctl -n kern.bootsessionuuid 2>/dev/null)
if [ "$session" != "$(/bin/cat "$dir/session" 2>/dev/null)" ]; then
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
