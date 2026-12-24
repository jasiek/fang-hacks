#!/bin/sh
# wifi.txt handling of the boot script, run under busybox like on the camera
C=/tmp/card; bad=0; n=0
run() { # wifi.txt content
  rm -rf $C; mkdir -p $C/fangd; cp sdcard/card/snx_autorun.sh $C; printf "$1" > $C/wifi.txt; sh $C/snx_autorun.sh wifi; rc=$?; }
ok() { n=$((n + 1)); if ! eval "$2"; then echo "FAIL: $1"; bad=$((bad + 1)); fi; }
W=$C/fangd/wpa_supplicant.conf

run '# note\r\nSSID=My "net" \303\251\r\nPASSWORD=p\\ss "word"$x`\r\n'
ok "ssid as hex" 'grep -q "^	ssid=4d7920226e65742220c3a9$" $W'
ok "password kept literally" 'grep -qF "psk=\"p\\ss \"word\"\$x\`\"" $W'
ok "wifi.txt emptied" '[ "$(tr -d "\r" < $C/wifi.txt)" = "$(printf "# note\nSSID=\nPASSWORD=")" ]'
ok "nothing secret in the log" '! grep -qE "word|net\"" $C/fangd/boot.log'
run 'SSID=open\nPASSWORD=\n'
ok "open network" 'grep -q "key_mgmt=NONE" $W && ! grep -q psk $W'
run 'SSID=last\nPASSWORD=12345678'
ok "no newline at the end" 'grep -q "psk=\"12345678\"" $W'
cp sdcard/card/wifi.txt /tmp/tmpl; run ''; cp /tmp/tmpl $C/wifi.txt; sh $C/snx_autorun.sh wifi; rc=$?
ok "untouched template is ignored" '[ $rc = 0 ] && [ ! -e $W ] && cmp -s /tmp/tmpl $C/wifi.txt'
run 'SSID=x\nPASSWORD=short\n'
ok "short password refused and kept" '[ $rc = 1 ] && [ ! -e $W ] && grep -q short $C/wifi.txt'
run 'SSID=123456789012345678901234567890123\nPASSWORD=12345678\n'
ok "long name refused" '[ $rc = 1 ] && [ ! -e $W ]'
echo "$n boot script checks, $bad failed"; [ $bad = 0 ]
