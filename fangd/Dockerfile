# Cross toolchain for the XiaoFang (SONiX SN98600, ARM926EJ-S, kernel 2.6.35).
# musl 1.1.24 is deliberate: from 1.2 on, 32-bit time_t is gone and libc prefers
# *_time64 syscalls that this kernel predates.
FROM debian:bookworm-slim
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends gcc-arm-linux-gnueabi libc6-dev-armel-cross linux-libc-dev-armel-cross make qemu-user-static gcc libc6-dev curl ca-certificates bzip2 xz-utils file zip dosfstools mtools fdisk >/dev/null && rm -rf /var/lib/apt/lists/*
# musl.libc.org is sometimes unreachable; the checksum makes any mirror as good
RUN for u in https://musl.libc.org/releases https://sources.buildroot.net/musl https://sources.openwrt.org; do \
      curl -fsSL --retry 2 --retry-all-errors --connect-timeout 8 -m 60 $u/musl-1.1.24.tar.gz -o /tmp/m.tgz \
      && echo "1370c9a812b2cf2a7d92802510cca0058cc37e66a7bedd70051f0a34015022a3  /tmp/m.tgz" | sha256sum -c && exit 0; done; exit 1
RUN mkdir /tmp/m && tar xzf /tmp/m.tgz -C /tmp/m --strip-components=1 && cd /tmp/m \
 && CROSS_COMPILE=arm-linux-gnueabi- CC="arm-linux-gnueabi-gcc -march=armv5te -marm" ./configure --target=arm-linux-gnueabi --prefix=/opt/musl --disable-shared --enable-wrapper=gcc >/dev/null \
 && make -j8 >/dev/null 2>/tmp/err || { tail -20 /tmp/err; exit 1; } ; cd /tmp/m && make install >/dev/null && ls /opt/musl/bin && rm -rf /tmp/m /tmp/m.tgz
ENV REALGCC=arm-linux-gnueabi-gcc CC="/opt/musl/bin/musl-gcc -static -march=armv5te -marm -idirafter /usr/arm-linux-gnueabi/include" STRIP=arm-linux-gnueabi-strip
