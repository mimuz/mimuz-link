# Web driver API (`mimuz-link.mjs`)

The low-level driver for applications in the browser (Web MIDI) and in Node.js. It finds the bridges among the MIDI
ports, learns which client is on which bridge port, and lets the application pick a client by its device name, label
or model and exchange MIDI with it, whichever port it is on and however often it reconnects.

Drivers for particular devices (what their buttons, knobs or sounds are; one per model) extend its base class
[`MimuzDevice`](#device-drivers-mimuzdevice). An application that uses device drivers imports only them: the link
under them is made and shared by the drivers themselves. `MimuzLink` is used directly by tools that deal with all
bridges and clients (such as the web console). The driver itself knows nothing about particular devices.

- Files: `web/www/drivers/mimuz-link.mjs` (ES module, no dependencies) and, for Node.js only,
  `web/www/drivers/node-midi-access.mjs`.
- A client plugged into the PC by itself is reached over its USB serial port with Web Serial
  ([`SerialClient`](#serialclient), [`openSerial()`](#members-1) of a device driver): settings without a bridge.
- Needs: Web MIDI **with SysEx** in the browser (Chrome or Edge; the page must be in a secure context such as
  `https://` or `http://localhost`), or Node.js 20 or later with [@julusian/midi](https://www.npmjs.com/package/@julusian/midi).
- Talks to the bridges with the SysEx messages described in [Config commands and SysEx](config-commands.md#sysex-over-usb-midi).

## Contents

- [Quick start](#quick-start)
- [Concepts](#concepts)
- [MimuzLink](#mimuzlink)
- [Client](#client)
- [Application area](#application-area)
- [ClientRef](#clientref)
- [SerialClient](#serialclient)
- [Bridge](#bridge)
- [Command results](#command-results)
- [Sending MIDI](#sending-midi)
- [Module exports](#module-exports)
- [Node.js](#nodejs)
- [Device drivers (MimuzDevice)](#device-drivers-mimuzdevice)

## Quick start

```js
import MimuzLink from './drivers/mimuz-link.mjs';

const link = new MimuzLink();
if (!(await link.init())) throw new Error(link.error);   // init() resolves null without Web MIDI with SysEx

const knob = link.client({ model: 'knob4' });  // follows the first connected client of that model
knob.addEventListener('connect', () => knob.noteOn(1, 60, 100));   // channels are 1-16
knob.addEventListener('midi', (e) => console.log(e.detail.data, e.detail.timeStamp));
knob.addEventListener('disconnect', () => console.log('gone'));

const r = await knob.command('get rx_channels');  // config command, relayed by its bridge
if (r.ok) console.log(r.fields.rx_channels);

link.addEventListener('change', () => console.log(link.bridges, link.clients));
```

## Concepts

| Term | Meaning |
|---|---|
| bridge | A XIAO ESP32-S3 plugged into the PC. It appears as one USB-MIDI device with 8 ports, named `mi:muz:bridgeESPS3-<unique ID> Port 1` … `Port 8` (the exact port names depend on the operating system). The Linux bridge (`mlink-bridge`, see [Linux](linux.md)) is found the same way, by `mi:muz:bridgeLinux-<unique ID>` in its ALSA port names, and answers the same SysEx. |
| client | A XIAO ESP32-C6 device (controller, sound module, …). It is reached through a bridge (`via: 'espnow'`; the value is the same whatever the radio, ESP-NOW or ta-link, and for the Linux bridge), or directly as a BLE-MIDI device when no bridge is reachable (`via: 'ble'`). |
| port | The bridge port (1-8) a client is on. A client gets the lowest free port when it connects, so the port of a device can change from one connection to the next. Applications should not keep port numbers. |
| device name | `mi:muz:conESP32C6-<unique ID>`: unique per device and fixed. Use it to pick one particular device. |
| label | A name the user gives a client (up to 30 of `A-Z a-z 0-9 - _ .`), saved on the client. Several clients may share one on purpose. |
| model | What kind of device the client is (up to 16 of `A-Z a-z 0-9 - _ .`, e.g. `knob4`), fixed by its firmware. Device drivers look for clients by model. Empty on firmware before 0.1.3 and over BLE. |

Over BLE only the device name is known: no label, no model, and no config commands (they need a bridge).

## MimuzLink

The default export: all bridges and clients the application can reach.

### `new MimuzLink(options)`

| Option | Default | Meaning |
|---|---|---|
| `pollMs` | `1000` | How often bridges older than SysEx format version 2 (firmware before 0.1.3) are asked about their ports. They do not tell changes by themselves. |
| `pollMs2` | `0` | The same for bridges of format version 2 or later, which tell changes by themselves. `0` = never ask. |
| `clientPrefixes` | `['mi:muz:conESP32C6-']` | Device name prefixes of clients that appear on BLE-MIDI. |
| `nodeMidi` | — | Node.js only: the `@julusian/midi` module (see [Node.js](#nodejs)). |

### Members

| Member | Description |
|---|---|
| `await init()` | Asks for Web MIDI with SysEx (in Node.js: opens RtMidi) and starts looking for bridges and clients. Resolves the link itself, or `null` when MIDI is not available. The reason is then in `error`. |
| `error` | Why `init()` resolved `null` (a message for the user), otherwise `''`. |
| `close()` | Stops everything: bridges are dropped, `ClientRef`s released, and in Node.js the MIDI ports are closed so that the process can end. |
| `bridges` | `Bridge[]`: the bridges found (also those still starting). |
| `clients` | `Client[]`: the connected clients, those on bridges first (by bridge and port), then those on BLE. |
| `find(sel)` | The first connected client matching `sel`, or `null`. |
| `findAll(sel)` | All connected clients matching `sel`. |
| `matches(client, sel)` | Whether a client matches `sel`. |
| `client(sel)` | A new [`ClientRef`](#clientref) that follows the first connected client matching `sel`. |
| `midi` | The `MIDIAccess` in use (read only; `null` before `init()`). |
| `options` | The options in effect. |

A selector `sel` is an object with any of `name`, `label`, `model` and `via` (`'espnow'` or `'ble'`). All keys given
must match exactly. An empty selector `{}` matches any client.

```js
link.find({ name: 'mi:muz:conESP32C6-j3f5__w9GK0' });   // one particular device
link.findAll({ model: 'knob4' });                        // every connected knob4
link.find({ label: 'left', via: 'espnow' });             // the client labelled "left", through a bridge
```

### Events

| Event | `detail` | When |
|---|---|---|
| `change` | `{ reason, reasons }`. `reason` is the first of `reasons` (`'midi'`: MIDI ports came or went; `'bridge'`: a bridge started or its information changed; `'port'`: a client connected, left, moved or changed its label) | Bridges or clients came, went or changed. Several changes in a row are told once, after every `ClientRef` has followed them. |
| `midi` | `{ client, data, timeStamp }` | MIDI from any client (`data`: `Uint8Array`, `timeStamp`: as in Web MIDI, ms on the `performance.now()` clock). |

## Client

One client device, by its device name. The object stays the same while the client disconnects, comes back, or moves
to another port or bridge, so it may be kept. Get clients from `link.clients`, `link.find()` or `link.findAll()`.

### Properties

| Property | Description |
|---|---|
| `name` | Device name (unique). |
| `label` | Label (`''` if none). |
| `model` | Model (`''` if not given). |
| `connected` | `true` while it is reachable. |
| `via` | `'espnow'` (through a bridge), `'ble'` (BLE-MIDI) or `null` (not connected). |
| `bridge` | The `Bridge` it is on (`via === 'espnow'`), otherwise `null`. |
| `port` | Its bridge port 1-8 (`via === 'espnow'`), otherwise `0`. |
| `output` | The `MIDIOutput` used for sending, `null` while not connected (or while its bridge port is still being learned). |

### Methods

| Method | Description |
|---|---|
| `send(data, timeStamp?)` | Sends one MIDI message (`data`: array or `Uint8Array`). Returns `false` if the client is not connected or the port refused it. Throws on SysEx, which is not carried to clients. |
| `noteOn(ch, note, vel = 100, timeStamp?)` … | Helpers for the channel messages, see [Sending MIDI](#sending-midi). |
| `await command(text, { timeout })` | Runs a [config command](config-commands.md) on the client, relayed by its bridge (`port <n> <text>`). Resolves a [command result](#command-results). Fails with `not_connected`, or `not_available_over_ble` over BLE. Default timeout 5000 ms. |
| `await setLabel(label)` | `set label <label>` (`''` clears it), then asks the bridge for the port again so that `label` is updated. Resolves the command result. |
| `await appRead(offset = 0, length?)`, `await appWrite(offset, data)`, `await appClear()`, `await appFlush()` | The client's [application area](#application-area). |

### Events

| Event | `detail` | When |
|---|---|---|
| `connect` | — | It became reachable. |
| `disconnect` | — | It left. |
| `change` | — | Its label, model, port or bridge changed while connected. |
| `midi` | `{ data, timeStamp, client }` | MIDI from it. |

## Application area

Every client keeps 1024 bytes (`APP_SIZE`) of non-volatile memory for the application: the data shared by its sketch
and its device driver, such as the settings of the device. What the bytes mean is up to them. The sketch uses the same
area with [`appRead()` / `appWrite()` of the Arduino library](arduino-library.md#application-area). These methods are
on `Client`, `ClientRef`, `SerialClient` and `MimuzDevice`.

| Method | Resolves |
|---|---|
| `await appRead(offset = 0, length = APP_SIZE - offset)` | `{ ok: true, data }` with `data` a `Uint8Array` of `length` bytes, or `{ ok: false, error, data: null }`. Without arguments: the whole area. |
| `await appWrite(offset, data)` | `{ ok: true, length }`, or `{ ok: false, error, length }` with `length` the bytes written before the failure. `data`: `Uint8Array`, another typed array, `DataView`, `ArrayBuffer`, or an array of bytes. Written to the client's cache: its sketch is told and can use it at once, but it is **not saved until `appFlush()`**. |
| `await appClear()` | `{ ok: true }` or `{ ok: false, error }`. The whole area back to zeros, in the cache (not saved until `appFlush()`). |
| `await appFlush()` | `{ ok: true }` or `{ ok: false, error }`. Saves the client's cache to its flash. |

The client keeps the area in a cache in memory. `appRead()`, `appWrite()` and `appClear()` work on the cache and
never touch the flash; `appFlush()` saves what changed. Write as many values as needed, then flush once: this keeps
the flash from wearing. **What is not flushed is lost when the client restarts.**

- The data travels as [`app` config commands](config-commands.md#application-area) of 64 bytes (`APP_CHUNK`) each,
  relayed by the bridge: the whole area takes 16 commands. Read and write only the part in use.
- They work through a bridge and over the client's own USB serial port ([`SerialClient`](#serialclient),
  `openSerial()`), not over BLE-MIDI.
- `error`: `bad_range` (outside the area) and `bad_value` (not bytes) before anything is sent; otherwise that of the
  command (`not_connected`, `not_available_over_ble`, `timeout`, `save_failed` from `appFlush()`, `unknown_command`
  from firmware 0.1.5 and older, …). Like `command()`, they reject when the bridge does not reply in time.
- A write of more than 64 bytes is not one step: the sketch sees it arrive in pieces, and other commands may run in
  between. A failure in the middle leaves the first `length` bytes written.
- An area never written reads as zeros.

```js
const r = await knob.appRead(0, 5);                      // [version, cc of knob 1..4]
if (r.ok && r.data[0] === 1) console.log('knob 1 sends CC', r.data[1]);
await knob.appWrite(1, [30, 31, 32, 33]);                // new CC numbers; the sketch is told at once

const text = new TextEncoder().encode(JSON.stringify({ name: 'left' }));   // text or JSON, with its length in front
await knob.appWrite(16, [text.length, ...text]);
await knob.appFlush();                                   // save both changes
```

## ClientRef

The handle a device driver keeps. It follows whichever connected client matches its selector: when that client
leaves, it moves to another matching client if there is one, and it comes back by itself when one connects again.
Create one with `link.client(sel)`.

It has the same properties (`name`, `label`, `model`, `connected`, `via`, `bridge`, `port`), sending methods,
`command()`, `setLabel()`, `appRead()`, `appWrite()`, `appClear()`, `appFlush()` and events (`connect`, `disconnect`, `change`,
`midi`) as `Client`, forwarded to the client it follows. While it follows none, the properties are empty, sending
returns `false` and `command()` and the others resolve `{ ok: false, error: 'not_connected' }`.

| Member | Description |
|---|---|
| `selector` | The selector it was made with. |
| `client` | The `Client` it follows now, or `null`. |
| `await ready({ timeout = 0 })` | Resolves the `ClientRef` once a matching client is connected (at once if one is). Rejects with `Error('timeout')` after `timeout` ms; `0` = wait for ever. |
| `release()` | Stops following. The link keeps no reference to it afterwards. |

- It first looks for a client in a microtask after it is created, so listeners added right after `link.client()` hear
  the first `connect`.
- `change` is also sent when it switches from one matching client to another without a gap.

```js
const pad = link.client({ model: 'pad8' });
pad.addEventListener('connect', () => console.log('pad on', pad.bridge?.name, 'port', pad.port));
await pad.ready({ timeout: 10000 });
pad.controlChange(1, 7, 100);
```

## SerialClient

One client plugged into the PC, on its own USB serial port (Web Serial: Chrome or Edge, in a secure context). It is
for setting a device up without a bridge, for example on a settings page given out with a device: the user needs only
the device, a USB cable and the page. It takes the same [config commands](config-commands.md) as lines of text.
**No MIDI goes over the serial port.**

Applications that use a device driver do not make one themselves: they call the driver's
[`openSerial()`](#members-1).

```js
import { SerialClient } from './drivers/mimuz-link.mjs';

button.addEventListener('click', async () => {       // the browser's port chooser needs a click
  const dev = await SerialClient.request();
  await dev.open();
  console.log(dev.name, dev.model, dev.label);
  await dev.appWrite(0, [1, 2, 3]);
  await dev.appFlush();
  await dev.close();
});
```

| Member | Description |
|---|---|
| `SerialClient.available` | Whether the browser has Web Serial. |
| `await SerialClient.request(options)` | Shows the browser's port chooser (`options`: those of `navigator.serial.requestPort()`, e.g. `{ filters }`) and resolves a `SerialClient` that is not open yet. Rejects when the chooser is closed or there is no Web Serial. Call it from a click. |
| `new SerialClient(port)` | For a `SerialPort` the page already has. |
| `await open()` | Opens the port (115200, DTR on) and asks `info`. A client that is still starting does not answer at once (it looks for its bridge first); it is asked again for up to 15 s. Rejects, with the port closed again, when the port does not open (for example another program has it), nothing answers, or the device is not a client. |
| `await close()` | Closes the port. |
| `name`, `label`, `model`, `info` | As told by `info` (`info`: all its fields, e.g. `fw`, `transport`). |
| `connected`, `via` | `true` and `'serial'` while open. |
| `await command(text, { timeout = 3000 })` | Runs a config command. Queued, one at a time. Resolves a [command result](#command-results); rejects with `Error('timeout: …')`. |
| `await setLabel(label)` | `set label`. |
| `await appRead()`, `appWrite()`, `appClear()`, `appFlush()` | The [application area](#application-area). |
| `send()` and the MIDI helpers | `send()` returns `false`: no MIDI over the serial port. |

Events: `connect`, `disconnect` (closed or unplugged), `change` (the label changed), `line` (`{ dir: 'out' | 'in',
text }`: every line to and from the device, including its log).

- The serial port works whatever the client is connected to (a bridge, BLE-MIDI, nothing).
- Only one program can have a serial port open: close the Arduino IDE's serial monitor and the web console first.
- Not in Node.js (no Web Serial); there, `examples/pc/mlink_config.py` sends the same commands.

## Bridge

One bridge on USB-MIDI. Get bridges from `link.bridges` (or `client.bridge`).

| Member | Description |
|---|---|
| `key` | `mi:muz:bridgeESPS3-<unique ID>` (or `mi:muz:bridgeLinux-<unique ID>`), as in its MIDI port names. |
| `name` | Its device name once it has answered, `key` before. |
| `ready` | `true` once it has answered. A bridge does not answer for about 12 s after it starts (radio channel survey). |
| `info` | `{ name, fw, channel, portsUsed, ports, format }` once it has answered, otherwise `null`. `channel`: radio channel; `format`: SysEx format version (2 from firmware 0.1.3). |
| `ports` | `ports[1]` … `ports[8]`: `{ state, name, label, model }`. `state`: 0 = free, 1 = a client is connected but has not told its name yet, 2 = connected and known. |
| `busy` | `true` while a command is running. |
| `output(port)` | The `MIDIOutput` of bridge port 1-8, or `null` while it is not learned yet. |
| `inquirePort(port)` | Asks the bridge about one port again (the answer updates `ports` and the clients). |
| `await command(text, { timeout = 3000 })` | Runs a [config command](config-commands.md) on the bridge. `port <n> …` relays it to a client. Commands are queued and sent one at a time. Resolves a [command result](#command-results); **rejects** with `Error('timeout: …')` when no reply arrives in time. |

| Event | `detail` | When |
|---|---|---|
| `ready` | — | It answered for the first time (after starting, or after its ports came back). |
| `change` | `{ port }` | A port's client changed. |
| `line` | `{ dir: 'out' \| 'in', text }` | Every config command line sent and received (for a console). |
| `busy` | — | `busy` changed. |

## Command results

`Bridge.command()`, `Client.command()` and `ClientRef.command()` resolve an object made from the reply lines (see
[Config commands](config-commands.md#line-format)):

| Field | Description |
|---|---|
| `ok` | `true` for an `ok` reply, `false` for `err` (and for failures before sending). |
| `fields` | The `key=value` pairs of the `ok` line. Values that look like numbers become numbers, except `label`, `name`, `mac`, `bridge`, `fw`, `model` and `data`, which stay strings. Hex values such as `0x00FF` stay strings. |
| `items` | One object per intermediate `+` line (for example one per port of `ports`), parsed like `fields`. |
| `error` | The reason of an `err` reply (e.g. `unknown_key`, `timeout`), or why it could not be sent (`not_connected`, `bridge removed`, `only ASCII characters can be sent`, …). |
| `text` | The rest of the final line as received. |

```js
const r = await bridge.command('ports');
for (const p of r.items) console.log(p.port, p.label, p.rssi);   // { port, mac, rx_channels, phy_rate, idle_ms, rssi, tx_fail, label, name, model }
```

Only printable ASCII can be sent. A relayed command fails with `err timeout` when the client does not answer within
1.5 s.

## Sending MIDI

`Client` and `ClientRef` have these helpers. Channels are **1-16**. Each returns what `send()` returns.
`timeStamp` (optional) is as in Web MIDI: a time on the `performance.now()` clock at which to send.

| Method | Message |
|---|---|
| `noteOn(ch, note, vel = 100, timeStamp?)` | `9n note vel` |
| `noteOff(ch, note, vel = 0, timeStamp?)` | `8n note vel` |
| `polyAftertouch(ch, note, value, timeStamp?)` | `An note value` |
| `controlChange(ch, number, value, timeStamp?)` | `Bn number value` |
| `programChange(ch, program, timeStamp?)` | `Cn program` |
| `channelAftertouch(ch, value, timeStamp?)` | `Dn value` |
| `pitchBend(ch, value, timeStamp?)` | `En lsb msb`, `value` -8192…8191 (0 = center) |
| `send(data, timeStamp?)` | Any message except SysEx, including channel-less ones (clock `F8`, start `FA`, …). |

The link carries channel messages and channel-less messages, not SysEx. What is sent to a client's port always reaches
that client. Its `rx_channels` setting (see [Config commands](config-commands.md#client-settings)) only chooses which
messages it also receives from the other clients on the same bridge.

### Host awake

A battery client may sleep when idle ([`setIdleSleep()`](arduino-library.md#settings)): after some seconds without
sending, it stops listening, and the bridge drops what the PC sends to it. Only the application knows when the device
is still in use (for example while its song plays and its LEDs follow it), so a client can allow the application to
keep it awake ([`allowHostAwake()`](arduino-library.md#settings), shown as `awake_max_ms` by `info`).

`keepAwake(true)` sends the config command [`awake <ms>`](config-commands.md#client-commands) and renews it at a third
of the time the device granted. `keepAwake(false)` stops renewing, and the device sleeps again when the time is over:
pages that use the same device then do not end each other's hold. A device that does not allow it (`err
not_allowed`) or has older firmware (`err unknown_command`) is not asked again until it connects again.

A sleeping client cannot be woken from the PC. What could not be sent (`timeout`, `not_connected`, …) is sent when the
device next sends something or connects.

```js
playButton.onclick = () => { play(); knob.keepAwake(true); };
stopButton.onclick = () => { stop(); knob.keepAwake(false); };
```

## Module exports

```js
import MimuzLink, { MimuzDevice, Client, ClientRef, SerialClient, Bridge, parseFields, NAME_PREFIX, UID_LEN, NUM_PORTS, APP_SIZE, APP_CHUNK, AWAKE_LEASE_MS } from './drivers/mimuz-link.mjs';
```

| Export | Description |
|---|---|
| `default` | `MimuzLink` |
| `MimuzDevice` | The base class of device drivers, see [Device drivers](#device-drivers-mimuzdevice). |
| `Client`, `ClientRef`, `Bridge` | The classes above (for `instanceof`; they are created by the link). |
| `SerialClient` | A client on its own USB serial port, see [SerialClient](#serialclient). |
| `parseFields(text)` | `'a=1 b=x'` → `{ a: 1, b: 'x' }`, as used for command results. |
| `NAME_PREFIX` | `{ bridge: 'mi:muz:bridgeESPS3-', bridgeLinux: 'mi:muz:bridgeLinux-', client: 'mi:muz:conESP32C6-' }` |
| `BRIDGE_PREFIXES` | `[NAME_PREFIX.bridge, NAME_PREFIX.bridgeLinux]`: the names the driver looks for to find bridges. |
| `UID_LEN` | `11`, the length of the unique ID in device names. |
| `NUM_PORTS` | `8`, ports per bridge. |
| `APP_SIZE`, `APP_CHUNK` | `1024`, the bytes in a client's [application area](#application-area); `64`, the bytes one command carries. |
| `AWAKE_LEASE_MS` | `30000`, how long one renewal of [`keepAwake()`](#host-awake) holds by default. |

## Node.js

The same driver runs in Node.js 20 or later on [@julusian/midi](https://www.npmjs.com/package/@julusian/midi) (RtMidi).
`init()` loads `node-midi-access.mjs`, which gives the driver the part of Web MIDI it uses. Pass the module so that it
is found in the application's `node_modules`, and close the link at the end: open MIDI ports keep the process running.

```js
import MimuzLink from './drivers/mimuz-link.mjs';

const link = await new MimuzLink({ nodeMidi: await import('@julusian/midi') }).init();
// ... the same as in the browser ...
link.close();
```

- Ports coming and going are found by comparing the port names every 500 ms (RtMidi does not report them). A bridge
  that restarts within that time may be missed.
- The ports are listed by two RtMidi objects kept for the whole run, and each open port is closed and destroyed when
  it goes away (a new RtMidi object per scan would leak memory and MIDI clients).
- Only the ports of bridges and clients are opened; other MIDI devices are left alone.
- `send(data, timeStamp)` waits for a future time stamp with a timer (RtMidi has no scheduling). Received messages are
  stamped with `performance.now()`.
- Tested on macOS only.
- Example: `examples/node/monitor.mjs` (`cd examples/node && npm install && node monitor.mjs --ping N1`).

## Device drivers (MimuzDevice)

A device driver is a class for one model that extends `MimuzDevice` and turns MIDI into what the device means. The
application imports only the driver. Start a new driver from the template `drivers/device-template.mjs`: copy it to
`drivers/<model>.mjs` and follow the steps in its first comment. `drivers/basic-device.mjs`, the driver of the basic
client example (`examples/client/basic`), is one made this way. Another one:

```js
// drivers/knob4.mjs
import { MimuzDevice } from './mimuz-link.mjs';

export default class Knob4 extends MimuzDevice {
  static model = 'knob4';                 // the clients it looks for

  onMidi(data) {                          // every message from the device
    const [st, num, val] = data;
    if ((st & 0xF0) === 0xB0 && num >= 20 && num < 24) this.emit('knob', { index: num - 20, value: val });
  }

  setLed(index, on) { return this.noteOn(1, 36 + index, on ? 127 : 0); }
}
```

```js
// the application
import Knob4 from './drivers/knob4.mjs';

const knob = new Knob4();                 // or new Knob4({ label: 'left' }) when there are several
knob.addEventListener('knob', (e) => console.log(e.detail.index, e.detail.value));
knob.addEventListener('connect', () => knob.setLed(0, true));
try {
  await knob.open();                      // asks for MIDI (with SysEx)
} catch (e) {
  console.log(e.message);                 // why MIDI is not available
}
```

### Members

| Member | Description |
|---|---|
| `static model` | Set by the driver: the model of its clients (added to the selector). |
| `new Driver(sel = {})` | `sel`: a [selector](#members) to pick one of several devices (`label`, `name`, `via`); the model comes from the class. |
| `await open(options)` | Starts following the first connected client that matches. The first driver opened makes the link, which every driver of the page then shares (one MIDI access, one permission); `options` are those of [`new MimuzLink()`](#new-mimuzlinkoptions) for it (in Node.js `{ nodeMidi: await import('@julusian/midi') }`). `{ link }` uses a `MimuzLink` of the application's own instead. Rejects with the reason (`Error.message`) when MIDI is not available; `open()` can be called again later. Resolves the driver. |
| `await openSerial(options)` | Instead of `open()`: opens a device plugged into the PC by itself over its USB serial port ([`SerialClient`](#serialclient)), to set it up without a bridge. Call it from a click (the browser shows its port chooser) while the driver is not open. `options`: those of `navigator.serial.requestPort()` (e.g. `{ filters }`), or `{ port }` for a `SerialPort` the page already has. Rejects with the reason when the chooser is closed, nothing answers, or the device is of another model. Then `command()`, `setLabel()` and the application area work as through a bridge, `via` is `'serial'`, and there is no MIDI (sending returns `false`, no `midi` events). `connect` is told as with `open()`, `disconnect` when it is unplugged. |
| `close()` | Stops following. The shared link is closed when no driver uses it any more (in Node.js the process can then end). A serial port opened with `openSerial()` is closed. |
| `onMidi(data, timeStamp)` | Overridden by the driver: called with every message from the device (`data`: `Uint8Array`), before the `midi` event. |
| `emit(type, detail)` | Sends an event of the driver (`CustomEvent` with `detail`). |
| `await ready({ timeout })` | As on [`ClientRef`](#clientref): resolves the driver once a matching client is connected. |
| `opened`, `client`, `link` | Whether it is open; the `Client` it follows (or `null`); the `MimuzLink` under it. |
| `connected`, `name`, `label`, `model`, `via`, `port`, `bridge` | As on `ClientRef`. |
| `send()`, `noteOn()` …, `command()`, `setLabel()` | As on `ClientRef` ([Sending MIDI](#sending-midi)). Before `open()`, sending returns `false` and `command()` resolves `{ ok: false, error: 'not_open' }`. |
| `appRead()`, `appWrite()`, `appClear()`, `appFlush()` | The device's [application area](#application-area): where a driver keeps the settings of its device. Before `open()` they resolve `{ ok: false, error: 'not_open' }`. |
| `keepAwake(on, { leaseMs, release })` | [Host awake](#host-awake): `true` while the application uses the device, so that a client that sleeps when idle keeps listening. `leaseMs` (default `AWAKE_LEASE_MS`, 30000): how long one renewal holds. `false` stops renewing; with `{ release: true }` it also ends the hold at once. |
| `keepingAwake`, `awakeMaxMs` | `keepAwake()` is on; the longest hold the device allows (`0` = not allowed or older firmware, `null` until it has answered). |

Events: `connect`, `disconnect`, `change` (as on `ClientRef`), `midi` (`{ data, timeStamp, client }`, every message,
after `onMidi`), and the driver's own.

- Pick clients by `model` (and, when the user has several of the same model, by `label` or `name`). Do not keep port
  numbers: the driver follows reconnections and port changes.
- Use `command()` for the link's settings that live on the device, and `appRead()` / `appWrite()` / `appFlush()` for
  the device's own; they are relayed over the radio and take a few ms to 1.5 s per command.
- Over BLE-MIDI the model is not known, so a driver finds its device only through a bridge.
- A driver's methods for the device's settings (built on `command()` and `appRead()` / `appWrite()` / `appFlush()`)
  work unchanged after `openSerial()`: one settings page serves a device on a bridge and a device on a USB cable.
- A full example, from the sketch to the driver: [Tutorial 2: A new client device](tutorial-new-client.md).
