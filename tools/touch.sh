#!/bin/bash
# Drive the emulated touchscreen through the QEMU monitor (tcp:4555).
# Coordinates are screen pixels (640 x 960, portrait, origin top left).
#   touch.sh tap X Y
#   touch.sh swipe X1 Y1 X2 Y2 [MS]     drag, default 400 ms
#   touch.sh hold X1 Y1 X2 Y2 [MS]      drag and keep the finger down
#   touch.sh up                         lift the finger
#   touch.sh shot FILE.png              screenshot
#   touch.sh home [MS]                  press Home (default 300 ms: wakes)
#   touch.sh type TEXT                  letters, space, "." and "," on the
#                                       portrait keyboard. Capitals press
#                                       shift, so skip them where iOS already
#                                       auto-capitalises (start of a sentence)
#   touch.sh url TEXT                   letters, digits, ".", "/", ":" on
#                                       Safari's URL keyboard
#   touch.sh unlock                     wake and slide to unlock if needed
#                                       (does nothing when already unlocked)
#   touch.sh springboard                unlock if needed and go to the first
#                                       home screen page (from apps, Spotlight)
#   touch.sh power [MS]                 press Sleep/Wake (4000: power-off slider)
# Each call is one monitor connection; commands inside it are timed with
# sleep, so gestures run at the intended speed.
send() { nc 127.0.0.1 ${EMU_MON_PORT:-4555} >/dev/null; }  # EMU_MON_PORT: another emulator
drag() {    # x1 y1 x2 y2 ms: emit monitor commands for a drag, finger down
    local steps=$(( ${5:-400} / 20 )) i
    echo "mouse_move -4000 -4000"           # pointer clamps to 0,0
    echo "mouse_move $1 $2"; echo "mouse_button 1"; sleep 0.05
    for ((i = 1; i <= steps; i++)); do
        echo "mouse_move $(( ($3 - $1) * i / steps - ($3 - $1) * (i - 1) / steps )) $(( ($4 - $2) * i / steps - ($4 - $2) * (i - 1) / steps ))"
        sleep 0.02
    done
}
case $1 in
tap)   { echo "mouse_move -4000 -4000"; echo "mouse_move $2 $3"; echo "mouse_button 1"
         sleep 0.1; echo "mouse_button 0"; sleep 0.1; } | send ;;
swipe) { drag "$2" "$3" "$4" "$5" "$6"; sleep 0.05; echo "mouse_button 0"; sleep 0.1; } | send ;;
hold)  { drag "$2" "$3" "$4" "$5" "$6"; sleep 0.1; } | send ;;
up)    { echo "mouse_button 0"; sleep 0.1; } | send ;;
shot)  ppm=${2%.png}.ppm
       { echo "screendump $ppm"; sleep 0.5; } | send
       sips -s format png "$ppm" --out "$2" >/dev/null && rm -f "$ppm" ;;
home)  { echo "sendkey h ${2:-300}"; sleep 0.1; } | send ;;
type)  { echo "mouse_move -4000 -4000"; x=0; y=0
         key() { echo "mouse_move $(($1 - x)) $(($2 - y))"; x=$1; y=$2
                 echo "mouse_button 1"; sleep 0.08; echo "mouse_button 0"; sleep 0.12; }
         rows=(qwertyuiop asdfghjkl zxcvbnm); ry=(590 698 805); rx=(32 64 128)
         t=$2; num=0
         for ((i = 0; i < ${#t}; i++)); do
             c=${t:i:1}; l=$(printf %s "$c" | tr A-Z a-z)
             case $c in
             " ") key 320 915; num=0; continue ;;           # space returns to ABC
             .|,) [ $num = 1 ] || { key 80 915; sleep 0.2; num=1; }   # .?123
                  [ "$c" = . ] && key 173 805 || key 257 805
                  continue ;;
             esac
             [ $num = 1 ] && { key 80 915; sleep 0.2; num=0; }        # ABC
             [ "$c" != "$l" ] && key 42 805                           # shift
             for r in 0 1 2; do
                 k=${rows[r]%%$l*}
                 [ "$k" != "${rows[r]}" ] && { key $((rx[r] + 64 * ${#k})) ${ry[r]}; break; }
             done
         done; sleep 0.1; } | send ;;
url)   t=$2; num=0
       for ((i = 0; i < ${#t}; i++)); do
           c=${t:i:1}
           case $c in
           .) "$0" tap 213 915 ;;
           /) "$0" tap 320 915 ;;
           [0-9]|:)
               [ $num = 1 ] || { "$0" tap 80 915; sleep 0.2; num=1; }  # @123
               if [ "$c" = : ]; then "$0" tap 265 805
               else "$0" tap $(( 32 + 64 * ((c + 9) % 10) )) 590; fi ;;
           *)  [ $num = 1 ] && { "$0" tap 80 915; sleep 0.2; num=0; }  # ABC
               "$0" type "$c" ;;
           esac
       done ;;
unlock) # only acts on a dark display or the lock screen
       st() { "$0" shot /tmp/emu-touch-state.png
              "$(dirname "$0")/../work/venv/bin/python" "$(dirname "$0")/screen.py" \
                  /tmp/emu-touch-state.png; }
       [ "$(st)" = off ] && { "$0" home; sleep 2; }
       [ "$(st)" = locked ] && { "$0" swipe 105 862 590 862 400; sleep 1; } ;;
springboard)
       "$0" unlock
       for _ in 1 2 3; do
           "$0" shot /tmp/emu-touch-state.png
           case $("$(dirname "$0")/../work/venv/bin/python" "$(dirname "$0")/screen.py" \
                  /tmp/emu-touch-state.png) in
           home) exit 0 ;;
           off|locked) "$0" unlock ;;
           *) "$0" home; sleep 2 ;;
           esac
       done ;;
power) { echo "sendkey p ${2:-300}"; sleep 0.1; } | send ;;
*)     sed -n 2,20p "$0"; exit 1 ;;
esac
