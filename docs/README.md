# mimuz-link API reference

New to mimuz-link? Start with the [overview](overview.md) and the tutorials: [Quick start](tutorial-quick-start.md)
and [A new client device](tutorial-new-client.md). In Japanese: [概要](ja/overview.md), [クイックスタート](ja/tutorial-quick-start.md),
[新規デバイスの作成](ja/tutorial-new-client.md).

| Document | For |
|---|---|
| [Web driver API](js-driver.md) | Web pages and Node.js programs that use bridges and clients (`mimuz-link.mjs`): finding clients, MIDI, config commands. The base of the device drivers. |
| [Arduino library API](arduino-library.md) | Firmware of clients (XIAO ESP32-C6) and bridges (XIAO ESP32-S3) built on the `mimuz-link` library. |
| [Linux](linux.md) ([日本語](ja/linux.md)) | Installing the Linux bridge and client (`mlink-bridge`, `mlink-port`) with a USB Wi-Fi adapter, as services; pairing; use from MIDI programs and web pages. |
| [Config commands and SysEx](config-commands.md) | The setup commands of bridges and clients (USB serial, SysEx over USB-MIDI, relayed over the radio) and the SysEx messages of the bridge. |

These pages are also shown on the web site of this repository (`web/`, page **API reference**), from the same files.

Overview, building and the PC tools: [the top README](../README.md).
