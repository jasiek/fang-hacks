#!/bin/sh
# Installs or removes fangd over SSH. Usage: ./install.sh <camera address> [install|uninstall]
set -e
cd "$(dirname "$0")"
[ -n "$1" ] || { echo "usage: $0 <camera address> [install|uninstall]"; exit 2; }
[ -f build/fangd ] || make
COPYFILE_DISABLE=1 tar cf - -C build fangd -C ../camera 20-fangd setup.sh |
  ssh "root@$1" "rm -rf /tmp/fangd-setup && mkdir /tmp/fangd-setup && cd /tmp/fangd-setup && tar xf - && sh ./setup.sh ${2:-install}"
