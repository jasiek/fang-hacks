# make        builds build/fangd (static ARMv5 binary) in Docker
# make sdcard  dist/: SD card image and zip, with checksums
# make test   unit tests under qemu-arm, same compiler and libc as the camera
IMG = fangd-build
RUN = docker run --rm -v "$(CURDIR)":/w -w /w $(IMG)
SRC = $(wildcard src/*.c)
CFLAGS = -Os -std=gnu99 -Wall -Wextra -Wno-missing-field-initializers -ffunction-sections -fdata-sections -Wl,--gc-sections

all: image
	$(RUN) make inside
test: image
	$(RUN) make inside-test
	docker run --rm -v "$(CURDIR)":/w:ro -w /w busybox:1.36.1-musl sh test/wifi.sh
sdcard: all
	$(RUN) sh sdcard/pack.sh
image:
	@docker image inspect $(IMG) >/dev/null 2>&1 || docker build -t $(IMG) - < Dockerfile

inside: build/fangd
build/web.c: web/index.html
	@mkdir -p build
	gzip -9nc $< > build/index.gz
	{ echo '#include "../src/fangd.h"'; echo 'const u8 web_index_gz[] = {'; od -An -v -tu1 build/index.gz | sed 's/  */,/g;s/^,//;s/$$/,/'; echo '};'; echo 'const unsigned web_index_gz_len = sizeof web_index_gz;'; } > $@
build/fangd: $(SRC) $(wildcard src/*.h) build/web.c
	$(CC) $(CFLAGS) -o $@ $(SRC) build/web.c -lpthread
	$(STRIP) $@
	@ls -l $@; file $@
inside-test: build/web.c
	$(CC) $(CFLAGS) -Isrc -o build/test test/test.c src/util.c src/md5.c src/config.c src/h264.c src/mp4.c src/auth.c src/hub.c src/lan.c -lpthread
	qemu-arm-static build/test
clean:
	rm -rf build dist
.PHONY: all sdcard test image inside inside-test clean
