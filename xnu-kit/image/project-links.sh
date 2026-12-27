#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Shared Data directories (/usr/local/bin, /Applications, ...) hold only links to the project image, which a new boot bundle
# replaces as a whole; keep them to the image's list (OLD<tab>NEW, paths without the leading slash). On the running system, the
# system jobs this tablet cannot run (the image's disabled-jobs) stay disabled in launchd's overrides, which only a new install
# seeds: a job that is loaded but cannot start keeps its clients waiting on its services instead of failing their lookups. And
# bluetoothd's scan enhancements stay on: with them off (as 0.11.0 seeded) Classic inquiry and pairing fail.
set -u
list=${1:-/opt/baldur/share/relocated}
root=${2:-}
jobs=/opt/baldur/share/disabled-jobs
tab=$(printf '\t')
while IFS="$tab" read -r old new; do
    [ -n "$old" ] && [ -n "$new" ] || continue
    if [ "$(/usr/bin/readlink "$root/$old" 2>/dev/null)" != "/$new" ]; then
        /bin/mkdir -p "$root/$(/usr/bin/dirname "$old")" && /bin/ln -sfn "/$new" "$root/$old" &&
            printf 'project-links: /%s -> /%s\n' "$old" "$new"
    fi
done < "$list"
# A link to a program that a newer image no longer has.
for entry in "$root"/usr/local/bin/* "$root"/Applications/*; do
    [ -L "$entry" ] || continue
    target=$(/usr/bin/readlink "$entry")
    case $target in
    /opt/baldur/*) [ -e "$root$target" ] || { /bin/rm -f "$entry"; printf 'project-links: removed %s\n' "$entry"; } ;;
    esac
done
[ -z "$root" ] || exit 0
disabled=$(/bin/launchctl print-disabled system)
while read -r job; do
    [ -n "$job" ] || continue
    case $disabled in
    *"\"$job\" => disabled"*) ;;
    *) /bin/launchctl disable "system/$job" && printf 'project-links: disabled %s\n' "$job" ;;
    esac
    # A running one goes at the next boot: stopping watchdogd panics the kernel.
    state=$(/bin/launchctl print "system/$job" 2>/dev/null) || continue
    case $state in
    *"state = running"*) ;;
    *) /bin/launchctl bootout "system/$job" && printf 'project-links: removed %s\n' "$job" ;;
    esac
done < "$jobs"
bt=/Library/Preferences/com.apple.MobileBluetooth.debug
/usr/bin/defaults read "$bt" ScanEnhancements 2>/dev/null | /usr/bin/grep -q DisableScanEnhancements &&
    /usr/bin/defaults delete "$bt" ScanEnhancements && printf 'project-links: %s ScanEnhancements removed\n' "$bt"
# AirDrop's 6-digit pairing codes are off by default unless the user set a preference:
# with them on, macOS 27 drops _airdrop._tcp for same-Apple-Account peers and relies on
# Apple's server device registration list, which non-SEP tablets cannot join (status 6001).
airdrop=/Library/Preferences/com.apple.Sharing
/usr/bin/defaults read "$airdrop" PINPairingAirDrop >/dev/null 2>&1 ||
    { /usr/bin/defaults write "$airdrop" PINPairingAirDrop -bool false &&
        printf 'project-links: %s PINPairingAirDrop=false\n' "$airdrop"; }
