#!/bin/bash
# Install apps into the emulated iPhone, and remove them.
#
#   tools/ipa.sh install APP.ipa...     install (unsigned apps are fine)
#   tools/ipa.sh uninstall BUNDLE_ID    remove an installed app
#   tools/ipa.sh list                   installed apps: bundle id, name
#
# Jobs go into work/state/inbox; the phone's emu-appd picks them up within a
# couple of seconds (helpers/emu-appd.c) and hands .ipa files to installd,
# as iTunes did. So the emulator must be running (booted to the lock screen
# or further); jobs left while it is off run at its next boot. This waits
# for each result and prints it.
#
# App Store downloads are encrypted for the Apple ID that bought them
# (FairPlay): they install but won't open.
R=$(cd "$(dirname "$0")/.." && pwd)
IN=$R/work/state/inbox
mkdir -p $IN

submit() {      # name, then the file to submit as it: wait for the result
    local name=$1 src=$2 t=0
    rm -f "$IN/$name.result"
    cp "$src" "$IN/.$name.part" && mv "$IN/.$name.part" "$IN/$name" || return 1
    pgrep -qf iOS6Emulator.app || echo "(the emulator isn't running: this waits for its next boot)"
    while [ ! -f "$IN/$name.result" ]; do
        sleep 1; t=$((t + 1))
        [ $((t % 15)) = 0 ] && echo "  ... still waiting ($t s)"
    done
    read -r status msg < "$IN/$name.result"
    [ -n "$msg" ] && echo "$msg"
    tail -n +2 "$IN/$name.result" | sed '/^$/d'
    rm -f "$IN/$name.result"
    [ "$status" = 0 ]
}

command() {
    local tmp; tmp=$(mktemp)
    echo "$*" > "$tmp"
    submit "cmd-$$-$(date +%s).cmd" "$tmp"; local r=$?
    rm -f "$tmp"; return $r
}

case $1 in
install)
    shift
    [ $# -gt 0 ] || { echo "usage: $0 install APP.ipa..." >&2; exit 2; }
    rc=0
    for f in "$@"; do
        [ -f "$f" ] || { echo "$f: no such file" >&2; rc=1; continue; }
        # a plain file name the guest accepts: no spaces, no leading dot
        name=$(basename "$f" | tr -c 'A-Za-z0-9._\n-' '_' | sed 's/^\.*//')
        case $name in *.ipa) ;; *) name=$name.ipa ;; esac
        echo "$(basename "$f"): installing ($(du -h "$f" | cut -f1))"
        submit "$name" "$f" || rc=1
    done
    exit $rc ;;
uninstall)
    [ -n "$2" ] || { echo "usage: $0 uninstall BUNDLE_ID" >&2; exit 2; }
    # installd reports success for apps that aren't there: check first
    command list | grep -q "^  $2 " || { echo "$2 is not installed"; exit 1; }
    command "uninstall $2" ;;
list)
    command list ;;
*)
    sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//'; exit 2 ;;
esac
