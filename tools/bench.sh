#!/bin/bash
# UI performance benchmark. Boots the installed system headless with frame
# tracing (FPS_TRACE: one "fbchg <ms>" line per changed frame), runs fixed
# scenes, prints medians, and powers off cleanly.
#
#   tools/bench.sh [ENV=VALUE ...]        e.g. tools/bench.sh GL=0
#
# Scenes (each measured after a warm-up pass):
#   flick     home screen page flicks: fps over each page animation, and the
#             share of frame intervals under 20 ms (60 Hz = 16.7)
#   settings  dragging the Settings list: frames per second while the finger
#             moves (touch.sh feeds ~40 moves a second, so ~40 is the ceiling)
#   fling     flicking the Settings list: share of frames on time and frames
#             dropped while it coasts (8 flings)
#   launch    tap Settings on the home screen: ms until the screen settles
#   close     Home from Settings: ms until the screen settles
# Stops any running emulator first.
R=$(cd "$(dirname "$0")/.." && pwd)
T=$R/tools/touch.sh
PY=$R/work/venv/bin/python
LOG=$(mktemp -t bench).log
cd $R

state() { $T shot /tmp/bench-state.png && $PY tools/screen.py /tmp/bench-state.png; }
lines() { wc -l < $LOG; }
frames() { tail -n +$(($1 + 1)) $LOG | grep -a '^fbchg' | awk '{print $2}'; }

# fps of one burst of frames (list of ms timestamps on stdin)
burst_fps() { awk 'NR==1{f=$1} {l=$1; n++} END{ if (n < 2 || l == f) print 0; else printf "%.1f\n", (n-1)*1000/(l-f) }'; }
median() { sort -n | awk '{a[NR]=$1} END{ if (NR) printf "%.1f", a[int((NR+1)/2)]; else printf "-" }'; }

home() {
    for _ in 1 2 3; do
        [ "$(state)" = home ] && return 0
        $T springboard; sleep 1.5
    done
    echo "bench: cannot reach the home screen" >&2; return 1
}
settings() {
    home || return 1
    $T tap 548 690; sleep 4
    for _ in 1 2 3; do
        [ "$(state)" = settings ] && return 0
        $T tap 75 83; sleep 2        # back to the top page
    done
    echo "bench: cannot reach Settings" >&2; return 1
}
settle_ms() {   # start line, t0 ms: time from t0 to the last change in 3 s
    sleep 3
    frames $1 | awk -v t0=$2 '{l=$1} END{ if (l) printf "%d", l - t0; else printf "-" }'
}
now_ms() { $PY -c 'import time; print(int(time.time() * 1000))'; }

flick_scene() {
    local fps=() smooth n
    home || return
    for pass in warm measure; do
        : > /tmp/bench-intervals
        fps=()
        for i in 1 2 3 4 5 6; do
            for dir in "560 80" "80 560"; do
                set -- $dir
                n=$(lines)
                $T swipe $1 500 $2 500 100; sleep 1.0
                frames $n > /tmp/bench-burst
                fps+=($(burst_fps < /tmp/bench-burst))
                awk 'NR>1{print $1-p} {p=$1}' /tmp/bench-burst >> /tmp/bench-intervals
            done
        done
    done
    smooth=$(awk '{n++; if ($1 < 20) s++} END{ if (n) printf "%d", 100*s/n; else print 0 }' /tmp/bench-intervals)
    printf "flick     median %s fps, %s%% of frames on time\n" \
        "$(printf '%s\n' "${fps[@]}" | median)" "$smooth"
}

settings_scene() {
    local fps=() n
    settings || return
    for pass in warm measure; do
        fps=()
        for i in 1 2 3; do
            n=$(lines)
            $T swipe 320 800 320 500 2000
            fps+=($(frames $n | burst_fps))
            n=$(lines)
            $T swipe 320 500 320 800 2000
            fps+=($(frames $n | burst_fps))
        done
    done
    printf "settings  median %s fps while dragging\n" "$(printf '%s\n' "${fps[@]}" | median)"
    # flings: the list coasts on its own, so nothing caps the frame rate.
    # Frame intervals while it coasts: from 400 ms after the swipe starts
    # (touch.sh's 120 ms drag and the 50 ms it holds still before lifting,
    # neither of which has anything new to draw every frame) to 900 ms
    # (later the list moves less than a pixel some frames).
    : > /tmp/bench-intervals
    for i in 1 2 3 4; do
        for dir in "800 300" "300 800"; do
            set -- $dir
            n=$(lines); t0=$(now_ms)
            $T swipe 320 $1 320 $2 120; sleep 2
            frames $n | awk -v t0=$t0 '$1 >= t0 + 400 && $1 <= t0 + 900' |
                awk 'NR>1{print $1-p} {p=$1}' >> /tmp/bench-intervals
        done
    done
    printf "fling     %s%% of frames on time, %s dropped\n" \
        "$(awk '{n++; if ($1 < 20) s++} END{ if (n) printf "%d", 100*s/n; else print 0 }' /tmp/bench-intervals)" \
        "$(awk '$1 >= 20 {d += int(($1 + 8) / 16.7) - 1} END{print d + 0}' /tmp/bench-intervals)"
}

launch_scene() {
    local l=() c=() n t0
    for i in 1 2 3; do
        home || return
        sleep 1
        n=$(lines); t0=$(now_ms)
        $T tap 548 690
        l+=($(settle_ms $n $t0))
        n=$(lines); t0=$(now_ms)
        $T home 150
        c+=($(settle_ms $n $t0))
        sleep 1
    done
    printf "launch    median %s ms to settle\n" "$(printf '%s\n' "${l[@]}" | median)"
    printf "close     median %s ms to settle\n" "$(printf '%s\n' "${c[@]}" | median)"
}

tools/stop.sh
env "$@" FPS_TRACE=1 HEADLESS=1 AUDIO=none tools/run.sh 3600 > $LOG 2>&1 &
until grep -aq "Posting 'com.apple.iokit.hid.displayStatus'\|panic" $LOG; do sleep 3; done
if grep -aq panic $LOG; then echo "bench: guest panicked, see $LOG"; exit 1; fi
sleep 30
$T unlock; sleep 2; $T unlock; sleep 2
echo "bench ($*) $(date '+%Y-%m-%d %H:%M')"
flick_scene
settings_scene
launch_scene
$T home; sleep 1
tools/shutdown.sh > /dev/null
echo "log: $LOG"
