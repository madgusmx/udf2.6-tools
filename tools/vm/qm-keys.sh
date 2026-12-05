#!/bin/bash
# qm-keys.sh - Helpers to drive a Proxmox VM console from the host.
#
#   qm-keys.sh type VMID "text"     type text (US keyboard layout)
#   qm-keys.sh key  VMID combo...   send key combos, e.g. meta_l-r ctrl-shift-ret
#   qm-keys.sh shot VMID file.png   save a screenshot
#
# Keys go through one QEMU monitor session and are typed like a person would:
# each key is held down 70-130 ms (about 100 ms on average, a typical human
# dwell time) and released 60-150 ms before the next one. Windows drops
# keystrokes that arrive back to back or are held for too short a time.

set -euo pipefail
cmd="$1"; vmid="$2"; shift 2

keycode() {
    case "$1" in
        [a-z0-9]) echo "$1";;
        [A-Z]) echo "shift-${1,,}";;
        ' ') echo spc;; '-') echo minus;; '_') echo shift-minus;; '.') echo dot;; ',') echo comma;;
        '/') echo slash;; '\') echo backslash;; ':') echo shift-semicolon;; ';') echo semicolon;;
        '=') echo equal;; '"') echo shift-apostrophe;; "'") echo apostrophe;;
        '(') echo shift-9;; ')') echo shift-0;; '$') echo shift-4;; '|') echo shift-backslash;;
        '*') echo shift-8;; '>') echo shift-dot;; '<') echo shift-comma;; '?') echo shift-slash;;
        '{') echo shift-bracket_left;; '}') echo shift-bracket_right;;
        '[') echo bracket_left;; ']') echo bracket_right;; '@') echo shift-2;; '+') echo shift-equal;;
        '&') echo shift-7;; '%') echo shift-5;; '!') echo shift-1;; '#') echo shift-3;; '~') echo shift-grave_accent;;
        *) echo "unsupported character: $1" >&2; exit 1;;
    esac
}

send() {  # send keycodes, one per argument
    for k in "$@"; do
        hold=$((70 + RANDOM % 61))         # ms the key stays pressed
        gap=$((60 + RANDOM % 91))          # ms between release and next press
        echo "sendkey $k $hold"
        sleep "$(printf '0.%03d' $((hold + gap)))"
    done | sudo qm monitor "$vmid" >/dev/null 2>&1
}

case "$cmd" in
    type)
        s="$1"; codes=()
        for ((i = 0; i < ${#s}; i++)); do codes+=("$(keycode "${s:i:1}")"); done
        send "${codes[@]}";;
    key)
        send "$@";;
    shot)
        tmp="/tmp/qm-shot-$$.ppm"
        echo "screendump $tmp" | sudo qm monitor "$vmid" >/dev/null 2>&1
        sudo cat "$tmp" | convert - -resize 60% "$1"
        sudo rm -f "$tmp";;
    *)
        echo "usage: $0 type|key|shot VMID ..." >&2; exit 2;;
esac
