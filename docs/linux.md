# mimuz-link on Linux

How to install mimuz-link on a Linux computer (such as a Raspberry Pi) with a USB Wi-Fi adapter, run it as a service,
pair devices with it, and use it from MIDI programs and web pages. In Japanese: [Linux での使い方](ja/linux.md).

Linux runs mimuz-link on [ta-link](https://github.com/tadfmac/ta-link) only. It works with ESP32 devices whose firmware
is built for ta-link (the **ta-link** firmware on the firmware page; see [Radios](../README.md#radios-esp-now-and-ta-link)),
not with ESP-NOW firmware. Status: experimental.

| Program | Role | What MIDI programs see |
|---|---|---|
| `mlink-bridge` | Bridge, like the ESP32-S3 bridge: up to 8 clients (ESP32-C6 clients with ta-link firmware, or `mlink-port` on another computer) | One ALSA client `mi:muz:bridgeLinux-<unique ID>` with 8 ports, `mi:muz:bridgeLinux-<unique ID> 1` to `8` (the label of the client is added to the port name) |
| `mlink-port` | Client, like the ESP32-C6 client: connects to a bridge (an ESP32-S3 bridge with ta-link firmware, or `mlink-bridge`) | One ALSA port `mimuz-link` |

## Contents

- [What you need](#what-you-need)
- [Install](#install)
- [Keep the adapter away from NetworkManager](#keep-the-adapter-away-from-networkmanager)
- [Bridge: mlink-bridge](#bridge-mlink-bridge)
- [Client: mlink-port](#client-mlink-port)
- [Use it from MIDI programs and web pages](#use-it-from-midi-programs-and-web-pages)
- [Commands on the computer](#commands-on-the-computer)
- [Uninstall](#uninstall)
- [Troubleshooting](#troubleshooting)

## What you need

- Linux with the ALSA sequencer (`/dev/snd/seq`). Tested: Raspberry Pi 4, Raspberry Pi OS (Debian 13, Linux 6.12).
- A USB Wi-Fi adapter that ta-link supports, see the table in ta-link's
  [port/linux/README.md](https://github.com/tadfmac/ta-link/blob/main/port/linux/README.md). Tested: MT7612U.
  The adapter is used only for mimuz-link (it is put into monitor mode); the computer needs another interface for its
  own network (Ethernet or the built-in Wi-Fi).
- A C compiler, `make` and `git` (`sudo apt install build-essential git`). No other development package is needed.
- `alsa-utils` for `aconnect` (`sudo apt install alsa-utils`), to check and connect the ports.

In the examples below the adapter is `wlan1`. Find yours with `ip link` (or `iw dev`): it is the one that appears when
the adapter is plugged in.

## Install

```sh
git clone --recursive https://github.com/mimuz/mimuz-link.git
cd mimuz-link/linux
make                  # build/mlink-bridge, build/mlink-port
make test             # optional: ALSA sequencer round trip (no radio)
sudo make install     # /usr/local/bin, and the systemd units mlink-bridge@.service and mlink-port@.service
```

If the repository was cloned without `--recursive`, run `git submodule update --init` first (ta-link is a submodule in
`third_party/ta-link`). `make install` also puts the licenses into `/usr/local/share/doc/mimuz-link` (mimuz-link: MIT;
ta-link: Apache License 2.0 with its NOTICE). `PREFIX=` changes `/usr/local`.

## Keep the adapter away from NetworkManager

Both programs take the adapter off NetworkManager when they start (`--setup`, which the services use). To keep
NetworkManager from taking it back after a restart of NetworkManager or of the computer, tell it not to manage the
adapter. Using its MAC address is safest, because `wlan0` and `wlan1` can swap between starts:

```sh
cat /sys/class/net/wlan1/address          # e.g. 40:a5:ef:5f:68:aa
sudo tee /etc/NetworkManager/conf.d/mimuz-link.conf <<'EOF'
[keyfile]
unmanaged-devices=mac:40:a5:ef:5f:68:aa
EOF
sudo systemctl reload NetworkManager
```

On systems without NetworkManager there is nothing to do. Do not run `wpa_supplicant` or another Wi-Fi manager on the
adapter.

## Bridge: mlink-bridge

**1. Start it as a service.** The instance name is the adapter. Options go into `/etc/mimuz-link/bridge-<adapter>.env`:

```sh
sudo mkdir -p /etc/mimuz-link
echo 'MLINK_BRIDGE_OPTS="--ch 13"' | sudo tee /etc/mimuz-link/bridge-wlan1.env    # radio channel 1-13
sudo systemctl enable --now mlink-bridge@wlan1
systemctl status mlink-bridge@wlan1
aconnect -l               # client "mi:muz:bridgeLinux-<unique ID>" with ports 1-8
```

- The Linux bridge does not survey the radio channels at start (the ESP32 bridge does). It uses `--ch`, else the
  channel it saved, else 13. Pick a channel that the Wi-Fi networks around use little. `switch_channel` moves it and
  its clients later.
- Other options (`mlink-bridge` without arguments lists them): `--no-pair` (accept no new pairing), `--rate N`
  (radio rate), `-v` (log connections and statistics every 10 s).
- The log: `journalctl -u mlink-bridge@wlan1 -f`.
- State (channel, registered clients): `/var/lib/mimuz-link/bridge-wlan1.conf`.

**2. Pair the clients.** As with the ESP32 bridge, a client pairs only right next to the bridge: hold it within a few
centimetres of the USB Wi-Fi adapter (the bridge accepts a pairing request only with a signal of -55 dBm or more).

- An ESP32-C6 client with ta-link firmware pairs by itself when it has no bridge (a new client, or after `unpair`).
- A client that was paired with an ESP-NOW bridge before is rejected by this bridge ("not registered"); erase its
  pairing (`unpair`) and pair it again here.
- Once paired, a client connects from anywhere in radio range, also after the bridge or the computer restarts.

**3. Check.** `aconnect -l` shows the label of each connected client in its port name (for example
`mi:muz:bridgeLinux-GANlNsYg000 1 N1`). See also [Commands on the computer](#commands-on-the-computer).

## Client: mlink-port

**1. Pair it once,** with the adapter close to the bridge (an ESP32-S3 bridge with ta-link firmware, or
`mlink-bridge` on another computer), and give it a label:

```sh
sudo mlink-port wlan1 --setup --pair --label linux1
```

It searches channels 1-13 for a bridge, registers, saves the bridge and connects. Stop it with Ctrl-C.

**2. Start it as a service:**

```sh
echo 'MLINK_PORT_OPTS="--listen 0000"' | sudo tee /etc/mimuz-link/port-wlan1.env   # optional
sudo systemctl enable --now mlink-port@wlan1
aconnect -l               # client "mimuz-link", port "mimuz-link port"
```

- It connects to the saved bridge from anywhere in range, and follows it when the bridge changes channel.
- The bridge (and web pages through it) can change its label, receive channels and Note On age with config commands,
  and use its application area, as with an ESP32-C6 client. It never sleeps (`awake_max_ms=0`).
- If the bridge no longer knows it, or `unpair` was sent to it, it stops and the service is not restarted: pair it
  again (step 1), then `sudo systemctl restart mlink-port@wlan1`.
- State (bridge, channel, label, receive channels): `/var/lib/mimuz-link/port-wlan1.conf`; application area:
  `port-wlan1.conf.app`.

## Use it from MIDI programs and web pages

- **MIDI programs (DAWs, synthesizers, `aconnect`).** The ports are ordinary ALSA sequencer ports. With the bridge, a
  client is on the port it got when it connected, as on the ESP32 bridge: the lowest free port. The port name shows its
  label. With PipeWire or JACK, the ALSA ports appear through their ALSA MIDI bridge.
- **Web pages and Node.js (the mimuz-link web driver, the console).** The driver finds the Linux bridge by the name
  `mi:muz:bridgeLinux-<unique ID>` and talks to it with the same SysEx as to the ESP32 bridge: which client is on which
  port, connect and leave notices, config commands for the bridge and relayed to its clients. Use Chromium or Chrome
  on the same computer and allow MIDI (with SysEx) when asked. Clients are chosen by name, label or model, not by port.
- Several programs can use a port at the same time. The SysEx replies of the bridge go to all programs connected to the
  port; MIDI programs that never send SysEx to the bridge get none.

## Commands on the computer

Both the services and web pages can send the bridge's [config commands](config-commands.md). On the computer, write a
line into the bridge's command FIFO; the reply appears in the log:

```sh
echo ports | sudo tee /var/lib/mimuz-link/bridge-wlan1.ctl
journalctl -u mlink-bridge@wlan1 -n 5 -o cat
```

| Command | What it does |
|---|---|
| `info` | Name, version, channel, ports in use, registrations, radio (`platform=linux`) |
| `ports` | The connected clients (port, MAC, label, model, signal …) |
| `registry` | The registered clients |
| `unregister <MAC\|all>` | Removes registrations |
| `port <n> <command>` | Runs a config command on the client of port n, e.g. `port 1 set label N1` |
| `switch_channel <1-13>` | Moves the bridge and its clients to another channel (saved) |
| `label_request [<port>\|all]` | Asks clients to tell their labels again |
| `get`, `set noteon_max_age_ms <0-2000>` | Note On age for MIDI to the clients (saved) |
| `stats` | Counters (Linux only) |

`survey` and `resurvey` are not supported on Linux. A line may start with `@<id>` as on the serial port.

## Uninstall

```sh
sudo systemctl disable --now mlink-bridge@wlan1 mlink-port@wlan1
cd mimuz-link/linux && sudo make uninstall
sudo rm -f /etc/NetworkManager/conf.d/mimuz-link.conf
sudo rm -rf /etc/mimuz-link /var/lib/mimuz-link        # settings and registrations, if they are not needed any more
```

To give the adapter back to NetworkManager, unplug it and plug it in again, or restart the computer (reloading NetworkManager is not enough: it does not pick up the adapter again).

## Troubleshooting

| Symptom | Check |
|---|---|
| The service stops at once | `journalctl -u mlink-bridge@wlan1`: the adapter name, a supported adapter, root. |
| A client does not pair | Hold it closer to the adapter; with `-v` the bridge logs "pairing request ignored (RSSI …)". |
| A client is rejected ("not registered") | It was paired with another bridge or on ESP-NOW: `unpair` it and pair it again. ESP32 clients need ta-link firmware. |
| The web console does not find the bridge | Chromium on the same computer, MIDI with SysEx allowed; `aconnect -l` shows `mi:muz:bridgeLinux-…`. |
| MIDI is late or lost | Another channel (`switch_channel`), the adapter away from USB 3 ports and the computer's own Wi-Fi. |

More about the programs (all options, measured results): [linux/README.md](../linux/README.md).
