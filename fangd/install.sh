#!/bin/sh
# Installs or removes fangd over SSH. Usage: ./install.sh <camera address> [install|uninstall]
set -e
cd "$(dirname "$0")"
action=${2:-install}
case "$1:$action" in
  :*) usage=1 ;;
  *:install) [ -f build/fangd ] || make; set -- "$1" -C build fangd -C ../camera 20-fangd setup.sh ;;
  *:uninstall) set -- "$1" -C camera setup.sh ;;
  *) usage=1 ;;
esac
[ -z "$usage" ] || { echo "usage: $0 <camera address> [install|uninstall]"; exit 2; }
host=$1; shift
COPYFILE_DISABLE=1 tar cf - "$@" |
  ssh "root@$host" "rm -rf /tmp/fangd-setup && mkdir /tmp/fangd-setup && cd /tmp/fangd-setup && tar xf - && sh ./setup.sh $action; rc=\$?; rm -rf /tmp/fangd-setup; exit \$rc"
