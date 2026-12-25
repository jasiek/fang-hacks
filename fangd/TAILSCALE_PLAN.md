# Plan: a small Tailscale client for the camera

**Status: not started.** This is a plan only. Facts were checked on 2026-12-25. Numbers marked *estimate* or *target* were not measured.

**Goal:** the camera joins a tailnet by itself, and its web page and RTSP can be opened from other devices there.

## Should it be built?

A [subnet router](https://tailscale.com/docs/features/subnet-routers) on another machine at home, such as the one running
Home Assistant, gives the same access without any change to the camera. Build this only if the camera must work without
such a machine.

The official client cannot be used:

| | Camera | Official client 1.104.7 |
|---|---|---|
| Kernel | 2.6.35 | 3.2 or newer, [required by Go](https://go.dev/wiki/MinimumRequirements) |
| Memory | 37 MB in total, 12.7 MB free with `fangd` running | 38 MB resident when idle and not logged in (measured on arm64) |

## Scope

| In the first version | Not planned |
|---|---|
| Connections **to** the camera: web page, RTSP over TCP, snapshots | Connections from the camera to other devices |
| Tailscale's own control server, and Headscale for tests | Subnet router, exit node, Tailscale SSH, MagicDNS, HTTPS certificates |
| Direct connections, and Tailscale's relays (DERP) when there is no direct way | Peer relays, port mapping on the router |
| IPv4 | IPv6, RTSP over UDP through the tunnel |
| The tailnet's access rules | Tailnet Lock |

## Design

```
other device ── WireGuard over UDP, or DERP over TLS ──► tunnel process ── 127.0.0.1:80, :554 ──► fangd, as today
                                                         (WireGuard, lwIP)
```

1. **A process of its own, in the same binary.** `main.c` already starts and watches a worker, and would do the same for the tunnel.
   A crash or a leak in the tunnel then does not stop the video. With the feature off, the process does not run.
2. **No TUN driver.** The camera has none. lwIP, a small TCP/IP stack, runs inside the process instead.
3. **A proxy to loopback.** The process accepts TCP on the tailnet address and connects to `fangd` at `127.0.0.1`. The web and RTSP
   code stays as it is. Loopback works on the camera (checked).
   Cost: the data is copied twice more, and the viewer list shows `127.0.0.1` unless the real address is passed on.
4. **One thread and a poll loop**, as in `net.c`. Everything has a fixed upper limit: peers, connections, buffers.

### Parts

| Part | What it does | Where it could come from |
|---|---|---|
| Control connection | `POST /ts2021`, then Noise IK (Curve25519, ChaCha20-Poly1305, BLAKE2s), with HTTP/2 inside | Port from MicroLink (`ml_noise.c`, `ml_h2.c`) |
| Registration and map | `/machine/register`, then a long `/machine/map` stream: JSON with peers, relays and access rules | New. MicroLink builds whole JSON trees in memory, which is too much here |
| WireGuard | Encrypts the packets | [wireguard-lwip](https://github.com/smartalock/wireguard-lwip) |
| TCP/IP | Turns packets into connections | [lwIP](https://github.com/lwip-tcpip/lwip) |
| Path finding | DISCO messages (NaCl box) and STUN | Port from MicroLink (`nacl_box.c`, `ml_stun.c`) |
| Relay | DERP over TLS, which also carries the first messages to a peer | New, on [Mbed TLS](https://github.com/Mbed-TLS/mbedtls) |
| Access rules | Decides who may open which port | Port from MicroLink (`ml_filter.c`) |
| Proxy | tailnet port ↔ `127.0.0.1` port | New |

[MicroLink](https://github.com/CamM2325/microlink) is an unofficial client in C for ESP32 chips. It works against Tailscale and Headscale according
to its own tests, but depends on ESP-IDF and FreeRTOS. The reference for the protocol is
[Tailscale's source](https://github.com/tailscale/tailscale): `control/controlbase`, `control/ts2021`, `tailcfg`, `derp`, `disco`.

**Licenses:** MicroLink is MIT; wireguard-lwip, lwIP and Tailscale are BSD-3-Clause; Mbed TLS is Apache-2.0 or GPL-2.0-or-later (take Apache-2.0).
All can go into this binary if their notices are added to `THIRD_PARTY.md`. Check each ported file: MicroLink contains code from other projects.

## Limits to stay within

| | Target | Why |
|---|---|---|
| Memory of the tunnel process | under 4 MB | 12.7 MB are free, and the video driver needs room |
| Processor, one viewer at 2 Mbit/s | under 25% more | `fangd` uses 9 to 12% with one or two viewers; the camera has one ARM926 core at 200 BogoMIPS |
| Growth of the binary | under 1 MB | `fangd` is 160 KB today |
| Peers | 16 | About 3 KB of map data per peer, by a measurement in MicroLink's README |

- TCP must keep sent data until it is confirmed. 2 Mbit/s at 200 ms delay needs about 50 KB per viewer. Limit viewers through the tunnel to 2.
- Over a slow connection, use the substream (800 kbit/s).

## Problems this camera brings

1. **The clock starts in 2018 after each power-on**, until NTP answers. WireGuard peers ignore handshakes with an older timestamp than the last one,
   and TLS certificates look invalid. So wait for NTP, and never send a timestamp lower than the last one stored on the card.
2. **Little randomness:** the kernel reported 29 bits of entropy, and there is no hardware generator. Create the long-lived keys only once,
   from `/dev/random` mixed with noise from the camera sensor and the microphone, and keep them on the card.
3. **Slow processor, old compiler target:** ARMv5 has no NEON and no unaligned access. Code written for ESP32 may assume the second.
4. **The kernel limits socket buffers** to 108 KB.
5. **musl 1.1.24 has 32-bit `time_t`.** Certificates that are valid beyond 2038 need care.

## Security

- **The access rules must be enforced in the camera.** The control server sends them, but each device applies them itself. Without a password in `fangd`,
  they are the only protection. If they are missing, too large or not understood, allow nothing.
- Off by default. Only ports 80 and 554 can be reached through the tunnel.
- The keys are stored readable on the card, like the Wi-Fi password. Whoever takes the card can act as the camera until it is removed from the tailnet.
- Verify the certificates of the key download and the relays. Never offer a switch that turns this off.
- All parsers get data from outside: test them with damaged input under ASan, as `test/test.c` does for mDNS and ONVIF.
- Bundled crypto has to be kept up to date by hand.

## Steps

Each step ends with a check. **If a check fails, stop there** and use a subnet router instead.

### 0. Measure first
- [ ] Time ChaCha20-Poly1305 and X25519 on the camera, with the C code from wireguard-lwip.
- [ ] Build a TLS client with Mbed TLS, connect to a relay, and measure its memory.
- [ ] **Check:** ChaCha20-Poly1305 reaches 2 MB/s, so that 2 Mbit/s take about an eighth of the processor. TLS stays under 200 KB.

### 1. WireGuard and the proxy, without Tailscale
- [ ] Tunnel process with lwIP, wireguard-lwip and the proxy, with a fixed peer from a file.
- [ ] Supervisor starts and restarts it.
- [ ] **Check:** the web page and RTSP work from a normal WireGuard client. Memory and processor are within the limits after 24 hours.

### 2. Join a tailnet
- [ ] Keys, Noise, HTTP/2, registration, map stream with a parser that needs no tree.
- [ ] Test against Headscale in Docker first: it needs no account and shows its log.
- [ ] **Check:** the camera appears in Headscale and then in Tailscale, and comes back after a restart, a lost Wi-Fi and a new address.

### 3. Reach it from anywhere
- [ ] DERP, then DISCO and STUN for direct connections.
- [ ] **Check:** video plays from a phone on mobile data, through a relay and directly.

### 4. Access rules
- [ ] Filter, including updates while running.
- [ ] **Check:** a device that the rules exclude cannot connect, and gets in within seconds after the rules allow it. No rules means no access.
- [ ] Do not use the client on a real tailnet for longer than a test before this step is done.

### 5. Settings and documentation
- [ ] **System** tab: on/off, a login link to open, state, tailnet address, "forget this tailnet".
- [ ] `INSTALL.md`, `README.md`, `THIRD_PARTY.md`.
- [ ] **Check:** someone who did not build it can join a tailnet by following `INSTALL.md`.

## What can go wrong later

- **Tailscale may change the protocol.** It is public but made for their own client. Each client reports a version number (154 is the newest today), and servers can
  refuse old ones: Headscale's current source accepts 123 and newer. Expect to adapt the client from time to time.
- **Keys expire**, after [180 days by default](https://tailscale.com/docs/features/access-control/key-expiry). The page must show it early, or expiry has to be switched off
  for the camera in the admin console. Devices with a tag do not expire by default.
- **Support:** Tailscale will not help with an unofficial client.

## Decisions to make before starting

1. Is a subnet router not enough?
2. Port MicroLink's parts, or write them anew from Tailscale's source? Porting is less work, but MicroLink calls itself beta.
3. Is watching through a relay needed? Without DERP there is no TLS and less memory, but many mobile networks will not connect, and Tailscale expects
   each device to have a home relay.

There is no time estimate yet. Step 0 decides whether the camera is fast enough, and step 2 is the largest and least certain part.
