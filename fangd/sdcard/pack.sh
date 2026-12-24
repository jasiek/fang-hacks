#!/bin/sh
# Makes dist/ from build/fangd: a zip to copy onto a FAT32 card and an image to flash. Runs in the build container.
set -eu
V=$(sed -n 's/^#define VERSION  *"\(.*\)"/\1/p' src/fangd.h)
[ -n "$V" ] || { echo "no VERSION in src/fangd.h"; exit 1; }
N=xiaofang-fangd-$V
W=$(mktemp -d); C=$W/card
trap 'rm -rf "$W"' EXIT
export SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH:-1767225600} TZ=UTC0 MTOOLS_SKIP_CHECK=1
rm -rf dist; mkdir -p dist $C/fangd
cp sdcard/card/snx_autorun.sh sdcard/card/wifi.txt $C/
cp build/fangd THIRD_PARTY.md $C/fangd/
sed 's/$/\r/' INSTALL.md > $C/INSTALL.txt
chmod 755 $C/snx_autorun.sh $C/fangd/fangd
find $C -exec touch -h -d @$SOURCE_DATE_EPOCH {} +
(cd $C && find . -type f | sort | zip -qX9 $W/$N-files.zip -@)

# One FAT32 partition from 1 MiB on. 64 MiB: about the smallest that is valid FAT32, and quick to flash.
I=$W/$N.img
truncate -s 65M $I
printf 'label: dos\nlabel-id: 0xfa46d001\nstart=2048, type=c\n' | sfdisk -q $I
mkfs.vfat --invariant -F 32 -s 1 -n XIAOFANG --offset 2048 $I 65536 >/dev/null
mcopy -i $I@@1M -s -m $C/* ::/
dd if=$I of=$W/p1 bs=1M skip=1 status=none; fsck.vfat -n $W/p1
mdir -i $I@@1M -/ -b ::/
touch -d @$SOURCE_DATE_EPOCH $I
(cd $W && zip -qX9 $N.img.zip $N.img)
mv $W/$N.img.zip $W/$N-files.zip dist/
(cd dist && sha256sum *.zip > SHA256SUMS && cat SHA256SUMS && ls -l)
chmod -R a+rwX dist
