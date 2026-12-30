# mimuz-link on Linux

mimuz-link for Linux, on [ta-link](https://github.com/tadfmac/ta-link) with a USB Wi-Fi adapter. **Installing it, running it as a service and pairing: [docs/linux.md](../docs/linux.md)** ([日本語](../docs/ja/linux.md)). This page is about the programs themselves. Linux runs ta-link only: it works with ESP32 devices whose firmware is built for ta-link (see [Radios](../README.md#radios-esp-now-and-ta-link)), not with ESP-NOW firmware.

| Program | Role | MIDI on Linux |
|---|---|---|
| `mlink-port` | Client, like the ESP32-C6 client: pairs with a bridge and connects to it | One ALSA sequencer port, "mimuz-link" |
| `mlink-bridge` | Bridge, like the ESP32-S3 bridge: accepts up to 8 clients (ESP32 clients or `mlink-port`) | One ALSA client "mi:muz:bridgeLinux-&lt;unique ID&gt;" with eight ports "mi:muz:bridgeLinux-&lt;unique ID&gt; 1" to "8" (the bridge's USB-MIDI ports 1-8), with the client's label added |

Both follow the same rules as the ESP32 library and share its packet format (`libs/mimuz-link/src/mimuz_link_wire.h`). ALSA is used through the kernel interface (`/dev/snd/seq`) directly, so no development package is needed. Status: experimental.

## Requirements

- Linux with a USB Wi-Fi adapter that ta-link supports: see the table in ta-link's [port/linux/README.md](https://github.com/tadfmac/ta-link/blob/main/port/linux/README.md). Tested on a Raspberry Pi 4 (Linux 6.12) with an MT7612U adapter, the best of the adapters tried.
- The adapter is taken off NetworkManager and put into monitor mode (`--setup`), so it cannot be used for a normal Wi-Fi connection at the same time. Use another interface for the network.
- root (raw sockets and the interface setup).

## Build

```sh
git submodule update --init      # ta-link (third_party/ta-link)
cd linux
make                             # build/mlink-port, build/mlink-bridge, build/test-seqmidi
make test                        # ALSA sequencer round trip (no radio)
sudo make install                # optional: /usr/local/bin and the systemd units (systemd/), see docs/linux.md
```

## mlink-port (client)

```sh
sudo ./build/mlink-port wlan1 --setup --pair --label linux1   # the first time: pair, close to the bridge
sudo ./build/mlink-port wlan1 --setup -v                      # then: connect to the saved bridge
aconnect -l                                                    # the "mimuz-link" client; connect it with aconnect or a DAW
```

- The bridge must run ta-link firmware (or be `mlink-bridge`). Pairing needs a strong signal (as on ESP32), so hold the adapter close to the bridge.
- State (bridge MAC address, channel, label, receive channels, Note On age, `radio=talink`): `/var/lib/mimuz-link/port-<if>.conf` (`--state FILE`); the application area in `<state file>.app`.
- Config commands relayed by the bridge (`port <n> …`): `info`, `get`, `set` (`rx_channels`, `noteon_max_age_ms`, `label`), `reset`, `unpair` (it then exits with status 1), `awake` (`awake_max_ms=0`: it never sleeps), `stat`, `app …` (1024 bytes, as on the ESP32 client).
- Run `./build/mlink-port` without arguments for all options.

## mlink-bridge (bridge)

```sh
sudo ./build/mlink-bridge wlan1 --setup --ch 13 -v
echo ports > /var/lib/mimuz-link/bridge-wlan1.ctl    # a command; the reply is printed in the log
```

- The same as the ESP32 bridge:
  - pairing (registration) only with a strong signal;
  - connection and port assignment (the lowest free port; a client that comes back while it still holds its port keeps it);
  - batching, Note Off resend, and dropping late Note On;
  - delivery between clients by MIDI channel;
  - labels (shown in the ALSA port names);
  - SysEx from MIDI programs ("SysEx over USB-MIDI" in [config-commands.md](../docs/config-commands.md)): port and bridge inquiries, config commands, and the port notices when a client connects, leaves or tells its label, so the web driver and the console work with it as with the ESP32 bridge;
  - relaying config commands to clients (`port <n> …`);
  - idle sleep;
  - channel moves (`switch_channel`).
- Commands, through the FIFO (`--ctl PATH`; `<command>` or `@<id> <command>`) or SysEx: `info`, `get`, `set noteon_max_age_ms`, `ports`, `registry`, `unregister <MAC|all>`, `port <n> <command>`, `switch_channel <1-13>`, `label_request [<port>|all]`, `stats` (Linux only). `survey` and `resurvey`: `err not_supported`.
- State (channel, Note On age, registrations, `radio=talink`): `/var/lib/mimuz-link/bridge-<if>.conf` (`--state FILE`).
- Not done:
  - choosing the channel by measuring at start (it uses `--ch`, else the saved channel, else 13);
  - a PHY rate per client.

## Notes

- **Adapter retries.** By default, both programs send individually addressed frames without asking for an 802.11 ACK (`--hw-retries -1`); ta-link resends by itself. With the adapter's own retries, an MT7612U sending to a client with a weak signal queued over 200 frames in the driver and delayed everything by about 1 s.
- **T_ack.** `mlink-bridge` uses a fixed T_ack of 2 ms (`--tack`). The automatic adjustment (`--tack-adaptive`) shrank it to about 1.4 ms and caused needless resends, because the ACKs received through a USB adapter arrive late now and then.
- **Channel changes.** An MT7612U needs 0.9-1.8 s to change channel, so `mlink-port` takes longer than an ESP32 to search all channels for its bridge.

## Tested (Raspberry Pi 4 with MT7612U, December 2026)

| Test | Result |
|---|---|
| `mlink-port` to an ESP32-S3 bridge: PING/PONG, 1000 times | No loss. Round trip p50 1.01 ms, p99 2.93 ms |
| PC → ESP32 bridge → `mlink-port` (echoed by ALSA) → bridge → PC | p50 1.65 ms, against 1.61 ms with an ESP32-C6 client in the same place (round trip including USB) |
| The same with 0.2.2 (ta-link 0.1.5), about 2.5 m apart, 2000 times per run | ch 13 (2 runs): p50 1.56-1.58 ms, 1 and 2 lost. ch 6: p50 1.57 ms, no loss |
| `mlink-bridge` with an ESP32-C6 client: MIDI round trip from ALSA, 10 ms apart, 3000 times | No loss. p50 1.00-1.02 ms, p99 2.54-2.70 ms |
| The same with ta-link 0.1.5: 10 ms apart, 2 x 2000 times | No loss. p50 0.98-1.00 ms, p99 3.18-3.31 ms |
| `mlink-bridge` with three ESP32-C6 clients: delivery between clients (four radio hops) | p50 2.1-3.1 ms. One loss in 8000 |

## License

[MIT](../LICENSE). The programs include ta-link ([Apache License 2.0](../third_party/ta-link/LICENSE), see its [NOTICE](../third_party/ta-link/NOTICE)); give both files with the binaries.
