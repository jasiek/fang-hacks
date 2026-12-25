# fangd

One static binary (about 160 KB, no libraries or helper scripts) for the first-generation XiaoFang (SONiX SN98600):

- **Web page** with live 1080p video and sound, picture settings, stream settings, Wi-Fi, password, log
- **RTSP** over TCP and UDP: `rtsp://<camera>/main`, `/sub`, and `/unicast` (same address as the old server)
- **Found by name**: `http://xiaofang.local/`, and listed in Bonjour browsers. The name follows the camera name in the settings
- **Home Assistant** finds it through its ONVIF integration ([steps](INSTALL.md#home-assistant)). Video recorders that know ONVIF should too
- **Snapshots** at `/snapshot.jpg`, day/night switching, clock on the picture

**To install it, follow [INSTALL.md](INSTALL.md):** flash a card, type in your Wi-Fi, plug the camera in.

## Build

Needs Docker.

```
make            # build/fangd
make test       # unit tests under qemu-arm, boot script tests under busybox
make sdcard     # dist/: SD card image and zip, with checksums
```

GitHub Actions runs the same three on every push ([build.yml](../.github/workflows/build.yml)) and keeps the card files with the run.
To publish a release, set `VERSION` in `src/fangd.h`, then push the matching tag: `git tag v0.1.0 && git push origin v0.1.0`.

## Cameras that already run fang-hacks

`./install.sh 192.168.1.50` installs over SSH next to [fang-hacks](../README.md) and replaces its RTSP and night vision scripts.
`./install.sh 192.168.1.50 uninstall` brings them back. fang-hacks also starts FTP **without a password** and telnet;
the card from INSTALL.md does not.

## Good to know

- Settings live in `fangd/fangd.conf` on the card (`data/etc/fangd.conf` with fang-hacks). Forgot the password? Delete the two `auth.` lines and restart.
- In the dark the sensor drops to 10 frames per second by itself. Nothing in the driver changes that.
- The chip has two encoders. The substream uses one of them for H.264 or MJPEG, and a snapshot borrows it for one frame.
- Only 1/1, 1/2 and 1/4 of 1920x1080 are possible sizes.
- ONVIF only describes the streams: no events, no settings, no reboot. It checks the user name but not the password,
  because `fangd` stores only a hash. RTSP and snapshots check both.
- Web and RTSP are not encrypted. Keep the camera off the internet.

## Code

| File | What it does |
|---|---|
| `main.c` | Supervisor: restarts the worker after a crash, reboots if the video driver is stuck |
| `video.c` | Sensor and encoders, rate control, snapshots |
| `audio.c`, `isp.c` | Microphone; image controls, night vision, clock |
| `hub.c`, `net.c` | Frame hand-over between threads; the network loop |
| `conn.c`, `http.c`, `rtsp.c` | Connections and their queues; the web server; the RTSP server |
| `lan.c`, `mdns.c`, `onvif.c` | Local network address and multicast; the `.local` name and the Bonjour listing; ONVIF, by which Home Assistant finds the camera |
| `send.c`, `status.c` | RTP and MP4 packing, sending; load and viewers for the web page |
| `h264.c`, `mp4.c` | Bitstream parsing, low-delay SPS; fragmented MP4 |
| `auth.c`, `config.c`, `wifi.c` | Digest login; settings table; joining networks with fallback |
| `util.c`, `md5.c` | Logging, clocks, files, strings; the hash that Digest login needs |

Start reading at `src/fangd.h`: it shows the way of a picture through these files. Format changes with `clang-format`
(settings in `.clang-format`).

**Take care in `video.c`:** the vendor driver does not check its input. Carrying on after a failed call can crash the
kernel, and only a reboot clears that.
