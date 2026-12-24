#!/bin/sh
# The stock firmware runs this file when it mounts the card, also at power-on. Nothing is written to the camera's own
# memory: without the card it is a stock camera again. Uses only programs of the stock firmware (no awk, no seq).
# Boot order and timing follow xiaofang-free, see fangd/THIRD_PARTY.md.
CARD=$(cd "$(dirname "$0")" && pwd)
F=$CARD/fangd
RUN=/tmp/fangd
WIFI=$F/wpa_supplicant.conf
export PATH=/bin:/sbin:/usr/bin:/usr/sbin

log() { echo "$(TZ=UTC0 date '+%Y-%m-%d %H:%M:%S') $*" >> "$F/boot.log"; }
field() { sed -n "s/^$1=//p" "$CARD/wifi.txt" | tr -d '\r' | head -n 1; }

# wifi.txt -> wpa_supplicant.conf. Never logs the name or the password.
wifi_txt() {
  [ -f "$CARD/wifi.txt" ] || return 0
  ssid=$(field SSID); pass=$(field PASSWORD)
  [ -n "$ssid" ] || return 0
  hex=$(printf '%s' "$ssid" | hexdump -v -e '1/1 "%02x"')   # hex: any character is safe
  if [ ${#hex} -gt 64 ]; then log "wifi.txt: SSID is longer than 32 bytes"; return 1; fi
  if [ -n "$pass" ] && { [ ${#pass} -lt 8 ] || [ ${#pass} -gt 63 ]; }; then log "wifi.txt: PASSWORD must have 8 to 63 characters"; return 1; fi
  {
    printf 'ctrl_interface=/var/run/wpa_supplicant\nctrl_interface_group=0\nap_scan=1\n\nnetwork={\n\tssid=%s\n' "$hex"
    if [ -n "$pass" ]; then printf '\tkey_mgmt=WPA-PSK\n\tpsk="%s"\n' "$pass"; else printf '\tkey_mgmt=NONE\n'; fi
    printf '\tscan_ssid=1\n\tpriority=2\n}\n'
  } > "$WIFI.new" && sync && mv "$WIFI.new" "$WIFI" || { log "wifi.txt: the card could not be written"; return 1; }
  sed 's/^SSID=.*/SSID=\r/; s/^PASSWORD=.*/PASSWORD=\r/' "$CARD/wifi.txt" > "$RUN/wifi.txt" && cat "$RUN/wifi.txt" > "$CARD/wifi.txt"
  rm -f "$RUN/wifi.txt"; sync
  log "wifi.txt: network saved"
}

G=/sys/class/gpio
leds_init() { for n in 3 4; do [ -d $G/gpio$n ] || echo $n > $G/export; echo out > $G/gpio$n/direction; done; }
led() { # blue | orange | off. The blue one is active low.
  case $1 in blue) o=0; b=0 ;; orange) o=1; b=1 ;; *) o=0; b=1 ;; esac
  echo $o > $G/gpio3/value; echo $b > $G/gpio4/value
}
address() { ifconfig wlan0 | sed -n 's/.*inet addr:\([0-9.]*\).*/\1/p'; }
status() { printf '%s\r\n' "$@" > "$CARD/status.txt"; sync; }

# The Xiaomi apps start a little after the card. Done when none was seen for 8 s, or after 40 s.
stop_stock() {
  n=0; seen=; quiet=0
  while [ $n -lt 40 ] && [ $quiet -lt 8 ]; do
    found=
    for a in test_UP iSC3S iCamera miio_client; do
      for p in $(pidof $a); do kill -9 $p && found=1 && log "stopped $a"; done
    done
    if [ "$found" ]; then seen=1; quiet=0; elif [ "$seen" ]; then quiet=$((quiet + 1)); fi
    n=$((n + 1)); sleep 1
  done
  # only those apps feed the watchdog: left loaded, it would restart the camera
  n=0
  while lsmod | grep -q '^snx_wdt' && [ $n -lt 30 ]; do modprobe -rf snx_wdt; n=$((n + 1)); sleep 1; done
  lsmod | grep -q '^snx_wdt' && log "the watchdog is still loaded, the camera may restart"
  for p in $(pidof boa); do kill -9 $p; done   # stock web server, holds port 80 and ignores TERM
}

boot() {
  : > "$F/boot.log"
  log "starting"
  status "Starting. If this text is still here after 3 minutes, see INSTALL.txt."
  wifi_txt; bad=$?
  stop_stock
  leds_init
  # runs from memory, so pulling the card out does not crash it
  if ! { cp "$F/fangd" $RUN/fangd && chmod 755 $RUN/fangd && $RUN/fangd -v; }; then
    log "fangd/fangd is missing or damaged"; led orange
    status "fangd/fangd is missing or damaged. Copy the files to this card again."
    return 1
  fi

  if [ -f "$WIFI" ]; then
    for p in $(pidof wpa_supplicant) $(pidof udhcpc); do kill $p; done
    sleep 1
    ifconfig wlan0 up
    wpa_supplicant -B -i wlan0 -c "$WIFI" -P /var/run/wpa_supplicant.pid
    udhcpc -i wlan0 -b -p /var/run/udhcpc.pid
    n=0
    while [ -z "$(address)" ] && [ $n -lt 45 ]; do led blue; sleep 1; led off; sleep 1; n=$((n + 1)); done
  fi
  $RUN/fangd -d -c "$F/fangd.conf" -w "$WIFI" -l /tmp/fangd.log -p $RUN/pid
  log "$($RUN/fangd -v) started"

  if [ -z "$(address)" ]; then
    sleep 3; led orange   # after fangd, which sets the lights when it starts
    if [ $bad -ne 0 ]; then why="wifi.txt was not accepted, see fangd/boot.log for the reason."
    elif [ -f "$WIFI" ]; then why="Could not connect. Check the name and password, and that the network is 2.4 GHz."
    else why="No network set."; fi
    log "no Wi-Fi: $why"
    status "$why" "Fill in wifi.txt on this card and start the camera again."
    while [ -z "$(address)" ]; do sleep 10; done
    led blue
  fi
  log "connected, address $(address)"
  status "Connected. Open http://$(address)/ in a browser."
  n=0
  until ntpd -p pool.ntp.org || [ $n -ge 60 ]; do n=$((n + 1)); sleep 30; done   # it gives up at once while DNS is down
}

mkdir $RUN 2>/dev/null || exit 0   # already running: the card was taken out and put back
[ "$1" = wifi ] && { wifi_txt; rc=$?; rm -rf $RUN; exit $rc; }   # for the tests
boot </dev/null >/dev/null 2>&1 &
