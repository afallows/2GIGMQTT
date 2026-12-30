 2GIGMQTT repository review — 2026-09-28

Scope: all tracked firmware, the `gc2_panel` Home Assistant integration,
dashboards, CI, plus uncommitted/untracked working-tree files. `main` is
`5791ddc`, unchanged since the 2026-09-15 review. Read-only: nothing was
edited, built, uploaded, or committed. Parser claims were checked against the
real console captures in `logs/`.

## Status of the 2026-09-15 findings

All nine are **still present** (no code has changed):

| # | Finding | Still valid |
|---|---|---|
| 1 | Entry delay / triggered never produced (`Gc2ConsoleParser.cpp:406-443`) | Yes — and no capture of an alarm/entry sequence exists yet |
| 2 | Unanswered trouble poll clears real trouble (`Gc2ConsoleParser.cpp:118-123`, `Gc2State.cpp:173-235`) | Yes |
| 3 | MQTT `online` ≠ panel data fresh (`MqttService.cpp:129`, `entity.py:17-20`) | Yes — `diagnostic.last_panel_line_ms` is published but unused by HA |
| 4 | Zone event lost when tamper changes in same update (`event.py:131-141`) | Yes |
| 5 | Startup/reconnect event suppression incomplete | Yes |
| 6 | Command dedup discards final requested state (`PanelBridge.cpp:878-880`) | Yes |
| 7 | Auto-baud path never installs UART error callback (`PanelBridge.cpp:220-226,345`) | Yes |
| 8 | Routine `zones` poll fabricates bypass user actions (`Gc2ConsoleParser.cpp:143-157`, `MqttService.cpp:1084-1101`) | Yes |
| 9 | Telnet auth counter resets per connection; no auth deadline | Yes |

## New findings

### P1

**N1. Disarm/bypass have no authorization beyond MQTT publish rights.**
`MqttService.cpp:175-223` accepts `disarm`/`arm_*`/`bypass` from any publisher
to `<root>/panel/set`; the topic is predictable and advertised via discovery
(`:569`). A blank MQTT username is accepted (`CredentialStore.cpp:201`), and the
Telnet password does not cover MQTT. On the HA side
`alarm_control_panel.py:51-75` has no `code_format` and disarms without a code,
so any HA user, dashboard tablet, or automation can disarm; `switch.py` bypass
likewise. Fix: optional code in the options flow (`code_format=NUMBER`,
`hmac.compare_digest`), refuse controls without broker credentials or behind an
opt-in flag, document the broker ACL for `panel/set` and `panel/bypass/set`.

**N2. Every disarm fabricates "unbypass" actions (confirmed from logs).**
`Gc2ConsoleParser.cpp:548-564` treats any line containing "unbypass" + "zone "
as a manual unbypass. The panel prints
`COMMAND_PANEL_PSEUDO_UNBYPASS_ZONE 9` / `15` on each disarm
(`logs/gc2-arm-disarm-20260816-1115.log`), and
`alarm_unbypass_zone: warning -- zone 2 is not bypassed` also matches. Result:
spurious `zone_bypass` events and user `unbypass_zone_N` actions every disarm.
Fix: anchor on the `manually unbypassing zone` line only; treat PSEUDO
(un)bypass as automatic.

**N3. Event-driven re-poll triggers never fire (confirmed).**
`PanelBridge.cpp:494-499` waits for `TROUBLE_MEMORY_UPDATED` /
`ALARM_MEMORY_UPDATED`; neither string appears in any capture. The panel emits
`trouble_memory_status_refresh:`, `trouble_memory_add:`/`_restore:` instead.
Combined with #1, an active alarm is visible only via the 5-minute alarm-memory
poll (`AppConfig.h:35`) — HA can show "armed" while the siren sounds.

**N4. A stalled Telnet client can freeze the main loop.**
`writePanelDataToClient` (`PanelBridge.cpp:1344-1360`) writes synchronously;
Arduino-ESP32 `WiFiClient::write` retries with 1 s selects. A laptop that
sleeps while connected fills the TCP window within seconds, then every write
blocks → 32 KB RX buffer overflows, zone transitions lost, MQTT keepalive
fails. No `SO_KEEPALIVE` or idle timeout. Fix: gate on `availableForWrite()`,
drop-and-count, add keepalive and idle/auth deadlines. (Plausible, high
confidence; relevant to overnight Telnet logging.)

### P2

- **N5. Alarm-control deadlock until reboot.** If `unlockPhase_` returns to
  `NotStarted` while `alarmControlPhase_ == Unlocking` (via
  `restartBaudDetection` `:387`, `startPanelUart` `:435`, or the panel printing
  "debug is now locked" `:551-555`), nothing advances it; commands, polling and
  manual Telnet commands all stop. Reset both phases together and add an
  Unlocking deadline.
- **N6. Queued protected commands never expire.** `protectedQueue_` has no TTL;
  a disarm/bypass can execute minutes late after a slow unlock.
- **N7. Trouble poll overwrites live tamper/battery without events**
  (`Gc2State.cpp:155-171,233`) → tamper/battery flapping and repeated PR #11
  events every poll; tamper restore seen only by poll emits nothing.
- **N8. Unsolicited trouble rows are lost.** The panel prints `#00 …` rows on
  each `trouble_memory_add`; `recordTrouble` starts a state snapshot but the
  parser's settle timer never starts, so it is never committed. In passive mode
  trouble never becomes known.
- **N9. MQTT connect blocks the loop.** `connectIfNeeded`
  (`MqttService.cpp:104-118`) does DNS/mDNS + ~3 s TCP + ~2 s wait; retry timer
  set before the attempt → loop blocked much of the time while the broker is
  down. Contradicts the ≤2.8 s stall budget in `AppConfig.h:48-50`.
- **N10. unique_ids derive from `root_topic`, not `device_id`**
  (e.g. `binary_sensor.py:111`); changing the base topic duplicates every
  entity and orphans history. Migrate to `CONF_DEVICE_ID`.
- **N11. Personal data in the public repo.** Committed
  `home_assistant/full_dashboard_with_gc2_security.yaml` contains household
  device trackers, vehicles and an appliance serial. The uncommitted diff adds
  household locks/valve to the "generic" `gc2_security_dashboard.yaml`.
  Untracked `Dashboard.*.yaml`, `home_dashboard_*.yaml`, `build_*.ps1`,
  `test_household_hero.cjs` are personal and not gitignored. Move to
  `home_assistant/private/` (gitignored); removing what is already pushed needs
  a history rewrite or accepted exposure.
- **N12. Tracked hero layout overflows on phones** — fixed grid needs ~794 px
  (`gc2_security_dashboard.yaml:178` in the diff); household copies have a
  width fallback, tracked ones don't.
- **N13. `zones` row matching depends on a trailing space** after trim
  (`Gc2ConsoleParser.cpp:142-154`); OPEN wins over BYPASSED. Unverified — no
  `zones` output exists in any capture.
- **N14. Arm state unknown after bridge reboot** until the next transition;
  `alarm_eeprom_info_update: is_armed …` lines could seed it.
- **N15. `DataUpdateCoordinator` without `config_entry=`** (`coordinator.py:28`)
  — deprecated fallback; check HA logs.

### P3

- `/listen on` isn't persisted; maintenance mode sticks after client disconnect
  and stops read-only polling.
- One oversized MQTT payload (>2048 B) blocks all later publishes (retried
  every 25 ms).
- ~326 retained cleanup publishes on every reconnect delay real state ~8 s.
- `publishBaudState` publishes retained to its own command topic (`:1138`).
- Legacy device ID uses the OUI bits of the MAC — shared across all ESP32s.
- MQTT password plaintext in NVS; unsalted OTA hash is password-equivalent; no
  flash encryption or OTA rate limit.
- No loop watchdog; no heap/largest-free-block diagnostic.
- Over-long line tail (>511 chars) parsed as a fresh line
  (`PanelBridge.cpp:513-518`).
- Voice-descriptor parse assumes 15–16 hex digits
  (`ZoneVocabulary.cpp:300-305`).
- `Chime: vol 24 chime-off` can name a zone "chime off"
  (`parseChimeName`).
- `classifyZone` substrings: "interior" → motion, "fireplace" → smoke.
- HA: no min HA version in `hacs.json` (needs ≥2025.2); internal
  `mqtt.models` import; missing `flow_title` / `already_in_progress` strings;
  setup ignores MQTT-unavailable; removed zones never leave the registry; event
  feed filter now depends on the default device name.
- `DeviceIdentity.cpp` local diff only removes a comment; the fallback it
  described (all-zero MAC on read failure) is silent and can collide.
- CI builds no firmware and runs no Python tests; `hacs/action@main` and
  `hassfest@master` unpinned.

## Verified OK

No command injection (Telnet input 0x20-0x7E, allowlisted MQTT payloads); TX
pin released after each send; millis() rollover handled; stale retained
commands cleared before subscribe; no credentials logged; OTA fails closed;
Telnet password check constant-time, salted, 4096 rounds; all HA topics/fields
match firmware publishes; unsubscribe on unload correct; sscanf widths and zone
bounds checked; live SENSOR/Zone/EVENT/trouble/tamper/arm formats parse
correctly against captures.

## Tests run

- 8/8 `tests/test_models.py` functions pass (run directly; pytest not
  installed, CI doesn't run them).
- All dashboard YAMLs parse; `test_household_hero.cjs` passes.
- No firmware build attempted.

## Capture gaps (what the overnight log can and can't fill)

No capture yet contains: entry delay, alarm/siren, cancel/restore, fire/panic,
or the replies to `zones`, `zone_info`, `panel_status`, `alarm_memory`,
`trouble_memory`. `parseZoneSnapshot`, `parseZoneInfo`, `parsePanelSecurity`,
`parseAlarmMemory` and live bypass parsing have never been validated against
real output. A quiet overnight log will mostly add supervision/Z-Wave/trouble
traffic; findings #1, N3 and N13 need a deliberate entry-delay/alarm test
(monitoring station on test) and a maintenance-mode capture of the poll
commands.

## Recommended order

1. Controls authorization (N1) and broker ACLs.
2. Parser: PSEUDO-unbypass (N2), real re-poll triggers (N3), trouble snapshot
   evidence guard (#2) and unsolicited rows (N8).
3. Capture entry-delay/alarm and poll replies; implement #1, validate N13.
4. Loop liveness: non-blocking Telnet (N4), MQTT connect (N9), unlock deadlock
   (N5), command TTL (N6), watchdog.
5. HA: freshness/availability (#3), event write-per-trigger (#4), unique_id
   migration (N10).
6. Move personal dashboards out of the repo (N11).
7. CI: firmware build + Python tests.
