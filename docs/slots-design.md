# Slots: one model for RTS, iohc 1W and iohc 2W (design record)

Status: implemented. This is the design as reviewed before the code was written;
it explains why slots replaced the YAML `platform: somfy` covers and
`somfy_iohc_manager` with NVS-backed slots configured from the node's own web
page. The README is the reference for how it works today.

## As built: where the implementation differs

- Physical remotes are stored in each slot's record (up to 8 per slot), not in a
  separate remote table. One remote may still be linked to several slots.
- The backup has no `remote` rows: a `slot` row carries its linked remotes in a
  last `remotes` column (hex, space-separated). The first five columns are as in
  section 7, so counter-only rows from the YAML-cover firmware still restore.
- The RTS migration used a temporary `migrate:` block in YAML instead of a
  hand-written CSV (section 9). It filled empty slots only, pointed each at its
  existing counter and refused a counter key that did not exist. It was removed
  once done; moving a YAML cover is now a manual New remote on the page.
- A slot labelled like the old YAML cover keeps its Home Assistant entity id and
  saved position, so automations did not need adapting.
- Slot entities are registered at boot: a new, renamed or deleted slot reaches
  Home Assistant after a reboot (the page offers one).

## 1. Goals and non-goals

Goals
- YAML holds hardware and hubs only; every shade lives in NVS and is created,
  paired, calibrated and given physical remotes on the web page.
- One code path for all three protocols: a shared slot core, one adapter per protocol.
- Full backup and restore of every slot as a hand-editable CSV.
- Migration of a live RTS node without any rolling code moving or going backwards.

Non-goals
- Home Assistant actions for learning or configuration (HA sees covers, that's all).
- Stable HA entity ids across the migration (automations get adapted once).
- 2W hardware testing: 2W is built in and flagged untested.
- Mandatory web auth: `web_server` `auth:` stays the owner's choice.

## 2. YAML after

```yaml
web_server:
  port: 80
  version: 3
  js_url: "/somfy/app.js"
  css_url: "/somfy/style.css"

somfy:
  - id: rts_radio
    type: rts
    remote_transmitter: transmitter
    remote_receiver: receiver   # optional; without it nothing can be learned
    slots: 8                    # cover entities created at compile time (1..32)
  - id: io_radio
    type: iohc
    cc1101_id: cc1101_radio
    slots: 4
```

- At most one hub per protocol family (rts, iohc) per node; slots replace
  `cover:` blocks, PROG buttons and `detected_remote`.
- Slot entities are named `Somfy RTS 01..NN` / `Somfy io 01..NN`, disabled by
  default in HA until the slot is in use (as the manager does today). The page
  shows a free-text label per slot; HA names are set in HA.
- The page and the backup routes are always on when any hub has slots
  (`web_backup` goes away); slots require a `web_server`.

## 3. Data model (NVS namespace `somfy_slots`)

One record per slot, key `<p>s<NN>` (`p` = `r` for RTS, `i` for iohc), packed,
FNV-1a checksum like the manager's records:

| Field | Type | Notes |
|---|---|---|
| magic, version | u32, u8 | `SLOT`, 1 |
| protocol | u8 | rts, iohc_1w, iohc_2w |
| state | u8 | empty, staged, pair_sent, active, archived |
| remote_id | u32 | RTS remote code / iohc node id, 24 bits |
| counter_ns, counter_key | char[16] x2 | where the rolling code lives (section 4) |
| open_ms, close_ms | u32 x2 | travel times |
| my_position_bp | u16 | MY position, 0..10000 |
| repeat_count | u8 | RF repeats |
| tilt_steps, tilt_inverted, my_tilt_step | u8 x3 | 0 steps = not venetian |
| key | u8[16] | iohc controller key (1W) or system key (2W); zero for RTS |
| target_node | u32 | 2W only |
| label | char[24] | shown on the page and in the CSV |
| checksum | u32 | |

Physical remotes are a separate table per hub, key `<p>m<NN>`, up to 32
entries: `{remote_id u24, slot_mask u32}`. One remote may drive several slots (a
group remote is one entry with several bits), one slot may follow several remotes.
This replaces `allowed_remotes`, the manager's single `physical_remote` and its
alias records.

A record that fails its checksum loads as archived and is never overwritten
(manager rule, kept).

## 4. Rolling codes

- Storage stays `NVSRollingCodeStorage`, persist-before-TX unchanged.
- A new slot gets `counter_ns = somfy_slots`, `counter_key = <p>c<NN>`.
- A slot may point at any existing key instead. That is how the migration works:
  the record says `somfy` / `KeyExample` and the code keeps advancing in the key
  it has always lived in. Nothing is copied, so nothing can go backwards, and the
  old firmware still finds the same counter on a rollback.
- 2W has no rolling code: counter fields empty.

## 5. Code structure

```
components/somfy/
  slot_record.{h,cpp}     pure: record, remote table, codec, CSV            host-tested
  slot_store.{h,cpp}      NVS I/O behind an interface (fake in tests)     host-tested
  slot_manager.{h,cpp}    owns slots, state machine, RX dispatch, learning host-tested
  slot_cover.{h,cpp}      one cover class on SomfyTimeBasedCover
  adapter_rts.{h,cpp}     frames, PROG, RX decode (from somfy_rts / hub)
  adapter_iohc.{h,cpp}    1W pairing (from the manager), 2W (untested)
  slot_web.{h,cpp}        routes, JSON, main-loop hand-off (loop_call)
webserver/app.js, style.css
```

Adapter interface (sketch):

```cpp
class ProtocolAdapter {
 public:
  virtual bool transmit(const SlotRecord &slot, SlotCommand cmd, RollingCode &code) = 0;
  virtual bool start_pairing(const SlotRecord &slot, RollingCode &code) = 0;  // RTS: PROG; 1W: key transfer
  virtual bool start_unpairing(const SlotRecord &slot, RollingCode &code) = 0;
  // RX: the hub decodes and calls the manager with (remote_id, SlotCommand).
};
```

The manager maps a heard remote through the remote table to slot covers, which
animate as the YAML covers do today. While a slot is learning, the next valid
frame from an unknown remote is offered on the page instead.

## 6. Flows on the page

- Add: choose a free slot, protocol, label, timings. A random remote id is
  generated (`esp_random`, 24 bits, never 0, never in use, as the manager does);
  1W also gets a random key. State `staged`.
- Pair: RTS: put the motor in programming mode with an existing remote, click
  Pair (sends PROG), motor jogs, click Confirm, state `active`. 1W: the manager's
  flow (discover remote, arm 60 s, key transfer, confirm). `pair_sent` is saved
  before any RF, a failed TX never looks retryable (manager rule, kept).
- Learn a physical remote: click Learn on a slot, press the remote within 120 s,
  the page shows what was heard, click Add. Remotes can also be typed in by hand
  (TX-only nodes).
- Calibrate: open/close times, MY, repeats, tilt; Jog buttons to test.
- Unpair and delete: RTS deletion warns that the motor still knows the remote and
  offers Unpair (PROG while the motor is in programming mode) first.
- Backup / restore: section 7.
- A live "heard" list (last frames: remote, command, matched slots) replaces the
  `detected_remote` text sensor.

All writes go through the existing main-loop hand-off (503 when busy).

## 7. CSV (label stays `v2`, as in the other esphome_* repos)

The first five columns keep the meaning they have in the file the current
release exports, so that file still restores counters after the migration.

```
# somfy backup v2
kind,key,namespace,id,counter,protocol,slot,state,label,encryption_key,target_node,open_ms,close_ms,my_position_bp,repeat_count,tilt_steps,tilt_inverted,my_tilt_step,slots
slot,KeyExample,somfy,0A1B2C,,rts,0,active,Example,,,40000,40000,5000,4,,,,
remote,,,1D2E3F,,rts,,,,,,,,,,,,,0 3 4
rts,KeyExample,somfy,0A1B2C,1234
```

- `slot` rows: the whole record. `key,namespace` say where the counter lives,
  `id` is the remote id; an empty `counter` means "keep what is stored there", a
  number seeds it (resync).
- `remote` rows: one physical remote (`id`), its protocol family and the slots it drives.
- `rts` / `iohc` rows (the current release's counter rows): seed the counter of
  the slot whose counter `namespace,key` and `id` match; skipped and logged if no
  slot matches. This is what makes today's backup the safety net.
- The current release's manager `slot`/`alias` rows are not understood and
  refuse the file (no installation depends on them).
- Restore validates the whole file before writing: a slot holding a different
  remote id, a remote id used twice, a counter key used by two slots, a pending
  pairing: the file is refused and nothing changes.

## 8. Manager features: keep or drop

| Feature | Proposal |
|---|---|
| Staging, discovery, arm, key transfer, confirm (1W) | keep, in the 1W adapter, driven from the page |
| Calibrate, venetian/tilt, MY sequences, control | keep (page and cover entity) |
| Physical remote + aliases | keep, merged into the remote table |
| Corrupt record loads as archived | keep |
| Move / swap between slots (journals) | drop: edit the slot number in the CSV and restore; the counter key moves with the row, nothing is copied |
| Transfer between bridges (`xfer_v1`) | drop: CSV backup on one node, restore on the other, power the first off |
| Relay / redundant control between bridges | drop |
| Observe (estimate without TX) | drop |
| AES-GCM backup to an HA text sensor, `backup_key`, `relay_key` | drop: the CSV replaces it |
| Status sensor, events to HA | drop: the page shows state |
| YAML `imports:` | drop: migration is a CSV upload (section 9) |

Consequence: existing manager installs (records in `somfy_mgr`) are not read
by the new code; a 1W user re-pairs, or a one-off CSV is written by hand for them
the same way as below.
