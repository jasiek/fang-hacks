#!/bin/sh
# Runs on the camera, from the folder that holds fangd and 20-fangd. Usage: setup.sh install|uninstall
# Replaced scripts are moved to etc/scripts.off, never deleted.
H=${HACKS_HOME:-/media/mmcblk0p2/data}
HERE=$(cd "$(dirname "$0")" && pwd)
D=$H/etc/scripts; OFF=$H/etc/scripts.off
OLD="20-rtsp-server 21-ir-control"
[ -d "$D" ] || { echo "$D not found: is fang-hacks set up on this card?"; exit 1; }

case "$1" in
  install)
    "$HERE/fangd" -v || { echo "this fangd does not run here"; exit 1; }
    mkdir -p "$OFF" "$H/usr/bin" || exit 1
    # copy first, and only then take the old scripts away
    cp "$HERE/fangd" "$H/usr/bin/fangd.new" && chmod 755 "$H/usr/bin/fangd.new" &&
      cp "$HERE/20-fangd" "$OFF/20-fangd.new" && chmod 755 "$OFF/20-fangd.new" && sync || { echo "copy failed"; exit 1; }
    [ -x "$D/20-fangd" ] && "$D/20-fangd" stop
    for s in $OLD; do [ -e "$D/$s" ] && { "$D/$s" stop; mv "$D/$s" "$OFF/$s"; }; done
    mv "$H/usr/bin/fangd.new" "$H/usr/bin/fangd" && mv "$OFF/20-fangd.new" "$D/20-fangd" || exit 1
    sync; sleep 1
    "$D/20-fangd" start; sleep 3
    cat /tmp/fangd.log; "$D/20-fangd" status || { echo "fangd is not running"; exit 1; } ;;
  uninstall)
    [ -x "$D/20-fangd" ] && { "$D/20-fangd" stop; rm "$D/20-fangd"; }
    for s in $OLD; do [ -e "$OFF/$s" ] && { mv "$OFF/$s" "$D/$s"; "$D/$s" start; }; done
    [ -x /tmp/boa ] && /tmp/boa </dev/null >/dev/null 2>&1
    sync; echo "fangd removed, old services restored (settings kept in $H/etc/fangd.conf)" ;;
  *) echo "usage: setup.sh install|uninstall"; exit 2 ;;
esac
