# ESPSomfy

An **external ESPHome component** that turns an ESP32 with a CC1101 radio into a bridge for Somfy motorised
covers. The YAML holds only the hardware: one `somfy:` hub per radio. The covers themselves are **slots**
kept in NVS and set up on the node's own web page: create a virtual remote, pair it with the motor, link the
physical remotes the cover should follow, edit or delete it. Each used slot becomes a cover entity in Home
Assistant.

Two protocols are supported:

| Type | Protocol | Frequency | Modulation | Use case |
|------|----------|-----------|------------|----------|
| `rts` | Somfy RTS | 433.42 MHz | OOK (Manchester) | Standard Somfy remotes/motors |
| `iohc` 1W | io-homecontrol 1W | 868.95 MHz | 2-FSK, 38.4 kbaud | Newer Somfy motors (one-way control) |
| `iohc` 2W | io-homecontrol 2W | 868.25/868.95/869.85 MHz | 2-FSK, 38.4 kbaud | Bidirectional with status feedback (**untested on hardware**) |

> [!IMPORTANT]
> Breaking change: the YAML `platform: somfy` covers, their `prog_button`/`my_button`/`detected_remote`
> entities and the `somfy_iohc_manager` component (with its Home Assistant actions and encrypted HA backup)
> are gone. RTS covers move into slots with a one-time [`migrate:`](#moving-from-yaml-covers) block that
> keeps their rolling codes and Home Assistant entities. The last release with YAML covers is the tag
> `yaml-covers-final`.

## Architecture

```
somfy:                  <- hub: owns the radio (YAML)
  - type: rts | iohc
    slots: 8            <- cover places, filled on the web page (NVS)

web page /              <- slots: virtual remote, counter, travel times, linked physical remotes
```

The hub does all radio TX/RX and protocol framing. Each slot holds one virtual remote: its id, rolling code
counter (RTS and iohc 1W), key (iohc), travel times, MY position and up to 8 linked physical remotes. A slot
drives the same time-based cover as before: commands from Home Assistant or the page are sent on the slot's
own counter, and a press on a linked physical remote moves the position estimate. A slot follows **only**
its linked remotes; a slot with none follows no remote.

## Required hardware

- **ESP32** (any variant)
- **For RTS:** CC1101 433 MHz module + antenna (via ESPHome `remote_transmitter` / `remote_receiver`)
- **For iohc:** CC1101 868 MHz module + antenna (via ESPHome native `cc1101` component in packet mode)

### Wiring

The example nodes are a Seeed Studio **XIAO ESP32-S3** wired to a CC1101 module. RTS and iohc wire the
CC1101 slightly differently (chip select and GDO0 move), so the table lists both. On another ESP32 board,
use the GPIO numbers. The pinout below shows the 433 MHz module and the RTS roles of GDO0/GDO2; the 868 MHz
module has the same 8-pin header.

![XIAO ESP32-S3 pinout](XIAO_ESP32-S3.png)

![CC1101 module pinout](CC1101_pinout.png)

| CC1101 pin | Signal | RTS (`somfy_rts.yaml`) | iohc (`somfy_iohc_1w.yaml`, `somfy_iohc_2w.yaml`) |
|---|---|---|---|
| 1 | GND | GND | GND |
| 2 | VCC | 3V3 (never 5 V) | 3V3 (never 5 V) |
| 3 | GDO0 | D3 / GPIO04 - TX data, `remote_transmitter` pin | D1 / GPIO02 - `cc1101: gdo0_pin` (packet mode) |
| 4 | CSN | D5 / GPIO06 - `cc1101: cs_pin` | D3 / GPIO04 - `cc1101: cs_pin` |
| 5 | SCK | D8 / GPIO07 - `spi: clk_pin` | D8 / GPIO07 - `spi: clk_pin` |
| 6 | MOSI | D10 / GPIO09 - `spi: mosi_pin` | D10 / GPIO09 - `spi: mosi_pin` |
| 7 | MISO / GDO1 | D9 / GPIO08 - `spi: miso_pin` | D9 / GPIO08 - `spi: miso_pin` |
| 8 | GDO2 | D2 / GPIO03 - RX data, `remote_receiver` pin | not used |

## Installation

Requires ESPHome 2026.11.0 or newer.

```yaml
external_components:
  source: github://leonardpitzu/esphome_somfy@master
  components: [somfy]
  refresh: 600s
```
---

## Configuration

Every node with slots needs `web_server:` (the page is where slots are made) and serves its own small
frontend; point `web_server` at it. This **replaces the stock ESPHome dashboard** on the node (no `local:`
key, no logs/OTA cards; OTA still works from the ESPHome dashboard add-on).

```yaml
web_server:
  port: 80
  version: 3
  js_url: "/somfy/app.js"      # served by the somfy hub
  css_url: "/somfy/style.css"  # (a custom js_url and 'local: true' are mutually exclusive)
  # auth:                      # advised on an untrusted network: the backup holds keys
  #   username: admin
  #   password: !secret web_password
```

### RTS hub

```yaml
spi:
  clk_pin: GPIO07
  mosi_pin: GPIO09
  miso_pin: GPIO08

cc1101:
  frequency: 433.42MHz
  cs_pin: GPIO6

remote_transmitter:
  id: transmitter
  non_blocking: true
  pin: GPIO04
  carrier_duty_percent: 100%
  on_transmit:
    then:
      - cc1101.begin_tx
  on_complete:
    then:
      - cc1101.begin_rx

remote_receiver:               # optional: follow physical remotes
  id: receiver
  pin: GPIO03

somfy:
  - id: rts_radio
    type: rts
    remote_transmitter: transmitter
    remote_receiver: receiver
    slots: 8
```

Without `remote_receiver` the covers still work, but they cannot follow physical remotes and the page
cannot list remotes heard on the air.

### iohc hub

Uses the native `cc1101` component in packet mode.

```yaml
spi:
  clk_pin: GPIO07
  mosi_pin: GPIO09
  miso_pin: GPIO08

cc1101:
  id: cc1101_radio
  cs_pin: GPIO04
  gdo0_pin: GPIO02
  frequency: 868.95MHz
  modulation_type: 2-FSK
  symbol_rate: 38400
  fsk_deviation: 19.2kHz
  filter_bandwidth: 100kHz
  output_power: 10
  manchester: false
  packet_mode: true
  packet_length: 0
  crc_enable: false
  sync_mode: "16/16"
  sync1: 0x57
  sync0: 0xFD
  # Register value 7 selects the CC1101 maximum 24-byte preamble.
  num_preamble: 7

somfy:
  - id: iohc_radio
    type: iohc
    cc1101_id: cc1101_radio
    slots: 8
```

One node may carry both hubs (two radios); each gets its own slots and both show on the same page.

### Hub options

| Option | Required | Description |
|--------|----------|-------------|
| `type` | yes | `rts` or `iohc` |
| `remote_transmitter` | RTS only | ESPHome `remote_transmitter` ID |
| `remote_receiver` | no, RTS | ESPHome `remote_receiver` ID (follow physical remotes, list heard remotes) |
| `cc1101_id` | iohc only | ESPHome `cc1101` component ID |
| `slots` | no | Cover places, 0 to 32 (default 8). Each reserves one cover entity at compile time; `0` builds a radio-only hub with no page |
| `migrate` | no, RTS | Temporary: YAML covers to move into slots on boot, see [Moving from YAML covers](#moving-from-yaml-covers) |

---

## The web page

Open the node's address in a browser. Besides the live entities, the **Remotes** card lists every slot.

- **New remote** on an empty slot: a label (the Home Assistant entity name), open and close times, the
  repeat count and, optionally, the remote id (blank generates a free one) and the starting counter. For
  iohc, pick 1W or 2W; a 1W slot gets a fresh random key, a 2W slot needs the system key and the motor's
  node id.
- **PROG** pairs the slot with a motor, like a new remote: put the motor in programming mode with an
  already paired remote (hold its PROG button until the motor jogs), then press PROG on the page within
  the window. The motor jogs again to confirm.
- **Learning physical remotes**: press a button on the remote; it appears under *Heard* with its id and
  command. Pick a slot and press **Link**. From then on a press on that remote moves the slot's position
  estimate in Home Assistant. One remote may be linked to several slots (a group remote), and a slot takes
  up to 8 remotes. Remove a link with the x on its chip.
- **Edit** changes the label, times, repeat count, MY position (iohc) and the counter. Moving the counter
  by hand resyncs a remote without pairing again; the motor ignores codes it has already seen, so move it
  back only to undo a mistake.
- **Delete** frees the slot. Its counter stays in NVS, so a slot made there later never replays old codes.
- Open, Stop, Close (and MY for iohc) test a slot directly.

The page offers as many slots as the hub's `slots:` (default 8, at most 32 per hub). The number is fixed
at compile time, because each slot reserves one cover entity: for more, raise it and flash again. Lowering
it hides the slots above the new number without erasing them; their records and counters stay in NVS and
come back when it is raised again. While hidden they are not checked for clashes, so don't reuse their
remote ids meanwhile.

Radio-side changes act at once. A new, renamed or deleted slot reaches Home Assistant only after a reboot:
the page shows a banner with a **Reboot** button. A label equal to an existing entity name keeps that
entity id and its saved position.

---

## Moving from YAML covers

Nodes built with YAML RTS covers move them into slots once, without pairing again. Add a `migrate:` block
to the RTS hub with one entry per old cover, flash, and check the page: every entry is reported as
`migrated` (later boots say `already migrated`) and its counter is shown at the value the old cover left.

```yaml
somfy:
  - id: rts_radio
    type: rts
    remote_transmitter: transmitter
    remote_receiver: receiver
    slots: 8
    migrate:
      - slot: 0
        label: "Patio Door"   # the old cover's name: keeps its HA entity and position
        remote_code: 0x123456       # the old remote_code
        storage_key: KeyDoor        # the old storage_key (storage_namespace defaults to somfy)
        open_duration: 40s
        close_duration: 40s
        repeat_command_count: 4     # optional, default 4
        remotes: [0xABCDEF]         # the old allowed_remotes
```

- The slot points at the **existing** counter (`storage_namespace`/`storage_key`); nothing is copied and
  the counter is never reset.
- An entry whose counter key does not exist in NVS (a typo) is refused and nothing is written. So is an
  entry for a slot that already holds a different remote.
- Before flashing, download a backup from the old firmware's page if it has one. After checking every
  cover and remote, take a fresh backup, delete the `migrate:` block and flash again. The block is
  temporary and will be removed from the component.
- An old cover with no `allowed_remotes` followed any remote; a slot follows only its linked ones. List
  the remotes, or link them on the page afterwards.
- The old `prog_button`/`detected_remote` entities disappear from Home Assistant; remove them there.

---

## Backup and restore

The **Backup & restore** card downloads one CSV file and uploads it again.

> [!WARNING]
> The backup holds every iohc slot's **AES key in plain hex**. Treat the file as a secret; on a network you
> don't trust, protect the web server with `auth:`, since anyone who reaches the page can download it.

- The file starts with `# somfy backup v2`, then the header
  `kind,key,namespace,id,counter,protocol,slot,label,encryption_key,target_node,open_ms,close_ms,my_position_bp,repeat_count,venetian,tilt_steps,tilt_inverted,my_tilt_step,remotes`.
  Each `kind` fills only its own columns:
  - `slot`: one row per used slot: the counter's `key` and `namespace`, the remote `id` (hex), the next
    rolling code as `counter`, then protocol, slot number, label, key and node id (iohc), times in ms, MY
    position in hundredths of a percent, repeat count, the tilt fields and the linked remotes (hex,
    space-separated).
  - `rts` / `iohc`: a counter only (the first five columns), as written by the YAML-cover firmware. It
    restores the counter of the slot that uses that `key`, `namespace` and `id`; other rows are skipped.
- Restore **validates the whole file before it writes anything**. A malformed row refuses the file and
  changes nothing.
- A restore only moves counters **forward**: a counter already ahead in NVS is kept. To move one back, edit
  the slot on the page.
- Restoring a slot clones a remote: the restored node commands the same motors with the same key and
  counter. Power off the node the backup came from; two nodes spending one counter lock each other out.
- Reboot after a restore so Home Assistant sees the slots.
- Backup and restore run on the node's main loop. If it doesn't take the request within 2 s, the node
  answers 503 and changes nothing; try again.

Routes: `GET /somfy/app.js`, `/somfy/style.css`, `/somfy/slots` (JSON), `/somfy/backup.csv`;
`POST /somfy/slot` (page actions), `/somfy/reboot`, `/somfy/restore` (the file as the body, up to 16 KB).

---

<details>
<summary><h2>iohc 1W notes</h2></summary>

- 1W commands (open/close/stop/MY) are sent on **868.95 MHz**. Ordinary commands use the virtual controller's private AES key; the public transfer key is used only to install that key during pairing.
- The component handles CRC-16 (Kermit) and AES-128 HMAC in software.
- STOP and MY are intentionally distinct transmissions even though both use the authenticated `CMD_EXECUTE` main parameter `0xD200`. STOP sends that frame alone, which stops movement but does not recall MY when idle. A dedicated MY action sends that safe stop-only frame first, waits 500 ms for the motor to settle, and then reproduces the real remote's complete short-press sequence: `0xD200`, followed by `cmd=0x20` payloads `02 FF 01 43 02 0C 00 00` and `02 FF 01 43 02 05 FF 00`. Each logical frame has its own rolling code and MAC. MY therefore means “go to the stored favourite” whether the motor was moving or idle, without relying on Home Assistant's estimated state.
- The slot's MY position only tells Home Assistant where to animate the 1W position estimate when MY recall begins; it is not used to choose the RF command.
- Presses on linked physical remotes update the time-based Home Assistant estimate; RF copies from one burst are collapsed into one action.
- On Venetian remotes, a wheel gesture can intentionally stop lift movement
  with a `D200` frame before sending its direction-bearing tilt event. The
  receiver correlates that pair into one tilt action for Home Assistant; a
  genuine standalone STOP/MY remains visible and functional. Larger wheel
  rolls carry a signed magnitude around `0xCCE8`; received rolls are converted
  to an estimated effective step count. Home Assistant tilt transmission uses
  hardware-verified two-step compound gestures plus an exact one-step remainder
  instead of unsafe arbitrary-size synthetic rolls.
- For bidirectional (2W) support, see the 2W section below.

### Receive-only raw capture (experimental)

`somfy_iohc_capture` is a diagnostic component for investigating commands from
real io-homecontrol remotes before implementing new device types. It has no
controller key, rolling-code storage, transmit method, pairing action or API
service. Every CRC-valid RF copy is published separately; do not press PROG
during a capture.

Include `somfy_iohc_capture` in the `external_components` list and add:

```yaml
somfy_iohc_capture:
  id: iohc_raw_capture
  somfy_id: iohc_radio
  # Optional after the first capture. Omit to hear every valid iohc frame.
  # remote_code: 0x112233
  capture:
    name: "IOHC Raw Frame Capture"
```

The diagnostic state and the `somfy.iohc.capture` INFO log contain a unique
event number, source/destination, command ID, both frame-control bytes, RSSI,
LQI, complete command data, and the complete logical frame. Raw frames contain
controller identifiers and authenticated values, so treat captures as private
diagnostic material.

</details>

---

<details>
<summary><h2>iohc configuration (2W - bidirectional)</h2></summary>

2W mode enables authenticated bidirectional communication with io-homecontrol actuators. The controller sends a command, the actuator replies with a cryptographic challenge, and the controller responds to prove it holds the system key. This provides command acknowledgement and status feedback.

### Requirements

- ESPHome 2026.11.0+ with the native `cc1101` component in packet mode
- The **system key** (per-installation AES-128 key) - obtained during initial pairing or from a paired controller backup
- The actuator's **node address** (3-byte, e.g. `0xABCDEF`)

### Protocol overview

1. Controller sends CMD_EXECUTE (0x00) on 868.95 MHz
2. Actuator replies with challenge (CMD 0x3C, 6 random bytes) on one of 3 RX channels (868.25 / 868.95 / 869.85 MHz)
3. Controller computes AES-128-ECB response from IV (frame data + rolling checksum + challenge) and sends CMD 0x3D
4. Actuator validates and executes; sends status (CMD 0xFE) back

### Creating a 2W slot

On the page, make a new iohc remote with protocol **2W**, the system key (32 hex digits) and the actuator's
node id (6 hex digits). The PROG action sends the 1W pairing sequence and is not meant for 2W slots.

### Notes

- TX is always on **868.95 MHz**; RX hops across 3 channels (868.25 / 868.95 / 869.85 MHz) with 2.7 ms dwell time.
- The session has a 3-second timeout with up to 2 retries.
- Unlike 1W, 2W frames do not use a rolling code - authentication is challenge/response based.
- The system key is specific to your installation. It is **not** the public transfer key used by 1W.

</details>

---

## Adding shutters safely

- Give each independently controlled shutter its own slot. The page refuses a remote id, counter or label
  already used by another slot. One virtual remote may be paired with several motors on purpose, but then
  they always move together: model that as one slot, not several.
- To calibrate a shutter, first drive it fully closed. Time one uninterrupted trip to fully open, then one
  back to fully closed, and add a small allowance (a few tenths of a second) so the estimate reaches the end
  stop. From a known end stop, recall MY and work out its percentage from the elapsed travel divided by the
  full-travel time. Verify 25%, 50%, 75%, MY, physical-remote sync, reboot persistence and both end stops
  before relying on automations.
- The position is dead reckoning, not motor feedback (RTS and iohc 1W). End-stop runs correct the
  accumulated error.
- A factory erase of the ESP32, a lost counter or an accidental PROG can cost a motor pairing slot: take a
  backup after every change on the page and before replacing hardware.

## Development

`requirements.txt` pins the ESPHome version CI builds with (the one the ESPHome add-on runs) and
`requirements_test.txt` the test tools; dependabot proposes bumps monthly.

```bash
pip install -r requirements.txt -r requirements_test.txt
ruff check .
pytest tests/                                             # component Python, ESPHome mocked
bash tests/cpp/run.sh                                     # host-side C++ suites (slot store, RTS bank, covers)
esphome compile tests/fixtures/test_rts_rx.yaml           # firmware build (also test_rts_tx_only, test_iohc_1w, test_rts_iohc_arduino)
```

## Credits

This project builds on prior work:
- https://github.com/HarmEllis/esphome-somfy-cover-remote (basic rts implementation)
- https://github.com/fawick/somfy_cover_2025.12 (same basic rts implementation but using esphome's standard cc1101 component)
- https://github.com/rstrouse/ESPSomfy-RTS (rts rx decoder reference)
- https://github.com/Velocet/iown-homecontrol (io-homecontrol protocol documentation)
- https://github.com/rspaargaren/iohomecontrol (io-homecontrol implementation reference)

## License

This project is licensed under the MIT License - see the [LICENSE](LICENSE) file for details.
