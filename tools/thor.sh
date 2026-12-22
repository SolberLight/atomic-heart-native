#!/bin/sh
# Device helper for testing on an Android handheld over adb.
#   tools/thor.sh install            install the newest out/AtomicHeart-Android-Lazy-*.apk
#   tools/thor.sh start              launch the launcher
#   tools/thor.sh game-in            move the game folder from DroidDeck's SD Steam library into this app's SD folder
#   tools/thor.sh game-out           move it back to DroidDeck's library
#   tools/thor.sh where              show where the game folder currently is
#   tools/thor.sh env 'K=V;K2=V2'    debug environment for the next run (empty string clears it)
#   tools/thor.sh log [dest]         pull runtime.log (and files.log if present)
#   tools/thor.sh logcat             follow the app's logcat
# ADB_SERIAL selects the device; SD_ROOT the SD card volume (default: the first /storage/XXXX-XXXX);
# PKG the app's package (default dev.ahport.atomicheart).
set -e
PKG=${PKG:-dev.ahport.atomicheart}
ADB="adb${ADB_SERIAL:+ -s $ADB_SERIAL}"
ROOT=$(cd "$(dirname "$0")/.." && pwd)

sd_root() {
    if [ -n "$SD_ROOT" ]; then echo "$SD_ROOT"; return; fi
    $ADB shell 'for d in /storage/*-*; do [ -d "$d/Android" ] && { echo "$d"; break; }; done' | tr -d '\r'
}
DD_REL="Android/data/com.droiddeck.launcher/files/steam/steamapps/common/Atomic Heart"
PORT_REL="Android/data/$PKG/files/game"

case "$1" in
install)
    apk=$(ls -t "$ROOT"/out/AtomicHeart-Android-Lazy-*.apk 2>/dev/null | head -1)
    [ -n "$apk" ] || { echo "no APK in out/ (run ./build.sh --lazy)"; exit 1; }
    echo "installing $(basename "$apk")"
    $ADB install -r "$apk"
    ;;
start)
    $ADB shell monkey -p $PKG -c android.intent.category.LAUNCHER 1 >/dev/null
    ;;
where)
    sd=$(sd_root)
    $ADB shell "[ -d '$sd/$DD_REL' ] && echo 'DroidDeck library: $sd/$DD_REL'; [ -d '$sd/$PORT_REL/AtomicHeart' ] && echo 'port folder: $sd/$PORT_REL'; true"
    ;;
game-in)
    sd=$(sd_root)
    $ADB shell "set -e
        [ -d '$sd/$DD_REL/AtomicHeart' ] || { echo 'game not in DroidDeck library: $sd/$DD_REL'; exit 1; }
        [ -e '$sd/$PORT_REL' ] && { echo 'already present: $sd/$PORT_REL'; exit 1; }
        [ -d '$sd/Android/data/$PKG/files' ] || { echo 'open the app once first so Android creates $sd/Android/data/$PKG'; exit 1; }
        mv '$sd/$DD_REL' '$sd/$PORT_REL' && echo 'moved to $sd/$PORT_REL'"
    ;;
game-out)
    sd=$(sd_root)
    $ADB shell "set -e
        [ -d '$sd/$PORT_REL/AtomicHeart' ] || { echo 'game not in port folder: $sd/$PORT_REL'; exit 1; }
        [ -e '$sd/$DD_REL' ] && { echo 'DroidDeck library already has a folder: $sd/$DD_REL'; exit 1; }
        mv '$sd/$PORT_REL' '$sd/$DD_REL' && echo 'moved back to $sd/$DD_REL'"
    ;;
env)
    $ADB shell setprop debug.ahport.env "'$2'"
    echo "debug.ahport.env=$($ADB shell getprop debug.ahport.env | tr -d '\r')"
    ;;
log)
    dest=${2:-.}
    $ADB pull /sdcard/Android/data/$PKG/files/user/runtime.log "$dest/" && \
        $ADB pull /sdcard/Android/data/$PKG/files/user/files.log "$dest/" 2>/dev/null || true
    ;;
logcat)
    $ADB logcat -v time -s ahport AtomicHeartPort DEBUG libc
    ;;
*)
    sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'
    exit 1
    ;;
esac
