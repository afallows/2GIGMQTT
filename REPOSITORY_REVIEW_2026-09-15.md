 2GIGMQTT repository assessment — 2026-09-15

## Scope and verdict

Reviewed the tracked firmware, Home Assistant integration, dashboard templates,
metadata, documentation, and CI, with particular attention to PR #11.
The reviewed PR head is `d018c34d603f1df900a1f102c4950a6eedc9d975`.
PR #11 was merged during this review as
`5791ddc705efe819fd9fc1f4844ba9bf1c800066`. The merged main tree is identical
to the reviewed head tree (`9dddbd13051eaadf52acb2a215580d8cc90cd2b4`).

The architecture is a useful foundation, but the current implementation is not
yet dependable as a complete representation of the physical alarm. The most
important deficiencies concern missing alarm states, stale-data handling,
incomplete poll responses, and event/command ordering. These are correctness
issues, not dashboard styling issues.

Existing local dashboard changes and untracked personal files were not treated
as published repository content. The only local firmware difference was removal
of a comment in DeviceIdentity.cpp. No source fixes, uploads, GitHub comments,
or merges were performed by this review.

## Findings

### 1. P1 — Entry delay and triggered alarm states are never produced

Location: Gc2ConsoleParser.cpp:406–505; custom_components/gc2_panel/alarm_control_panel.py:20.

The Home Assistant entity and dashboard support `pending` and `triggered`, but
none of the firmware's calls to `recordAlarmState` produces either value.
`parseAlarmState` accepts arming, armed, ready, and not-ready, then ignores other
normalized states. The phrase parser only adds armed-stay, armed-away, and
disarmed handling.

Consequently, Home Assistant cannot display a real entry countdown or active
alarm through this path; it can keep displaying the previous armed state.
Alarm memory is a separate historical indicator and does not repair live state.

Required: capture the real panel's entry-delay, alarm, cancel, and restore
console sequences, implement their mappings, and retain sanitized replay tests.
Do not invent the console's state names from Home Assistant's names.

### 2. P1 — An unanswered trouble poll clears genuine trouble conditions

Location: Gc2ConsoleParser.cpp:108–125; Gc2State.cpp:129–134, 173–235;
PanelBridge.cpp:619–623.

Sending `trouble_memory` starts an empty pending snapshot. Two seconds later,
the parser commits it regardless of whether any valid response arrived.
Finishing that empty snapshot marks trouble data known and clears zone trouble,
tamper, supervision loss, and previously known low-battery flags.

A locked console, dropped UART response, or failed query can therefore become
an apparently healthy panel. A truncated response also removes missing entries.
Unlike alarm-memory polling, trouble polling has no evidence guard.

Required: distinguish a confirmed empty table from no response, validate response
completion, and preserve prior state with a stale/unknown indication on failure.

### 3. P1 — MQTT connectivity is mistaken for panel data availability

Location: MqttService.cpp:129, 831–833;
custom_components/gc2_panel/entity.py:19–22.

The bridge announces `online` upon broker connection, before UART synchronization.
Entity availability only follows that MQTT value. There is no timeout tied to
fresh, valid panel output. If UART is disconnected or stops decoding while Wi-Fi
remains connected, old panel and zone states remain available indefinitely.
During ESP startup, old retained values can also appear valid; unknown alarm
state is skipped rather than invalidating the old retained value.

Required: expose panel synchronization/freshness separately from bridge network
availability, invalidate relevant live entities when the source goes stale, and
use a boot/session identifier to distinguish reconnects from current observations.

### 4. P2 — PR #11 drops the state event when tamper changes in the same update

Location: custom_components/gc2_panel/event.py:120–141.

A zone MQTT payload contains both open/closed and tamper fields. When both
change, the entity calls `_trigger_event` twice, but `async_write_ha_state` only
once after the loop. Home Assistant's EventEntity stores the latest event in
`_trigger_event`; it does not publish each call automatically. The tamper event
therefore overwrites the open/close event before recording.

Reproduced using the real integration methods with a minimal state-write harness:
OFF/no-tamper -> ON/tamper records only `tampered`.

Required: write each event separately, or use an event transport that preserves
each observation. Add an entity-level regression test for simultaneous changes.

Reference: https://github.com/home-assistant/core/blob/dev/homeassistant/components/event/__init__.py

### 5. P2 — PR #11's startup/reconnect suppression is incomplete

Location: custom_components/gc2_panel/event.py:25–29, 78–92, 119–141;
Gc2State.cpp:242–278.

Tamper's known state is inferred from the aggregate `known`/`trouble_known`
flags. In firmware, receiving any panel-security field sets the whole security
snapshot known. If partial panel-status data is published before panel_tamper
has been sampled, its default false value is treated as an observation.

For an already-tampered panel after an ESP restart, a partial false snapshot
followed by the actual true value can create a false restore/tamper pair.
The event handlers also do not reset their baselines on offline/reconnect and
do not inspect MQTT retain/session metadata. Changed snapshots received while
offline still generate activity, with a new Home Assistant timestamp.

Reproduced at the entity boundary: false then true security snapshots after a
previous true value produce `panel_tamper_restored`, then `panel_tampered`.
A changed zone snapshot with bridge availability false produces `opened`.
Whether a particular panel emits its status across separate publish iterations
requires a hardware capture; the code currently permits this path.

Required: field-specific validity, complete snapshots, and explicit baseline
handling across source sessions. A comparison of two booleans alone does not
establish that both belong to the same live session.

### 6. P2 — Command deduplication can discard the user's final requested state

Location: PanelBridge.cpp:871–895.

When another protected command is in progress, the queue drops a new action if
an identical action exists anywhere in the pending queue. For example, pending
`bypass zone 2`, then `unbypass zone 2`, followed by another `bypass zone 2` keeps
only the first two. The final state becomes unbypassed despite the latest request.

The same ordering problem applies to volume/chime changes. This is not safe
deduplication of consecutive identical requests.

Required: preserve command order, or explicitly coalesce per-target desired
state by replacing earlier requests with the latest one. Test alternating bursts.

### 7. P2 — Automatic baud selection does not install UART error accounting

Location: PanelBridge.cpp:210–239, 345–373, 413–429.

The receive-error callback is only installed by `startPanelUart`, reached by a
manual baud override. Automatic detection begins the UART in another method and
marks it ready without installing the callback. Normal automatic operation can
therefore report zero UART receive errors despite errors occurring.

Required: share UART initialization and error registration between both paths.
Also distinguish overflow from framing/parity errors: the current callback counts
all error types, while the documentation describes the counter as lost bytes.

### 8. P2 — Routine zone publications fabricate user bypass actions

Location: MqttService.cpp:1085–1101; Gc2ConsoleParser.cpp:143–158.

Every published zone whose bypass state is known also publishes a user record
with `bypass_zone_N` or `unbypass_zone_N`. A periodic `zones` read sets bypass
information with user 0, so subsequent normal sensor updates overwrite the
Remote/system user entity with an unbypass action even when nobody unbypassed it.

Required: publish user actions from actual action observations, separately from
current bypass state. Polling should update state without manufacturing an actor.

### 9. P2 — Telnet's authentication limit is reset by reconnecting

Location: PanelBridge.cpp:1046–1066, 1176–1207.

Three failed attempts close a connection, but each new connection resets the
counter. There is no sustained backoff. Also, the single accepted client can hold
the connection indefinitely without authenticating, blocking legitimate access.

Required: an authentication deadline and bounded retry/backoff that survives
individual TCP sessions. This should not block the UART processing loop.

## Additional engineering observations

- MQTT and Telnet use unencrypted TCP. The Telnet password does not protect MQTT
  commands; broker permissions are the authorization boundary for disarm/bypass.
  Give the bridge and Home Assistant narrowly scoped broker permissions. TLS or
  an explicitly isolated network would reduce exposure.
- The open provisioning network is intentional. It carries submitted Wi-Fi,
  MQTT, and bridge credentials over HTTP. Treat that as an explicit design
  tradeoff, not as a surprise regression.
- The iterated Telnet hash is accompanied by an unsalted SHA-256 hash of the
  same password for OTA. The README's opening claim that only a salted/iterated
  hash is stored is therefore incomplete; its OTA section describes the other
  hash correctly.
- Synchronous MQTT connection attempts and Telnet writes share the main loop
  with UART processing. The 32 KB RX buffer is useful but finite. Test broker
  timeouts and a slow Telnet reader under sustained serial traffic.
- Commands report `submitted` after sending bytes; there is no complete
  request/acknowledgement/timeout lifecycle proving the panel applied each action.
- Only open/close transitions have a dedicated ordered queue. Fast tamper
  changes can collapse before snapshot publication. The raw event queue exists,
  but the integration's snapshot model does not consume that event topic.
- Legacy MQTT discovery publishing helpers remain even though normal operation
  removes those entities and uses the custom component. This increases the
  maintenance surface and makes the active ownership model harder to follow.
- Dashboard hero counts select all binary sensors with a zone_type attribute,
  rather than restricting them to the selected bridge. Multiple panels can mix
  counts and zone lists. Separate personal household dashboards from a reusable
  public example. The tracked full dashboard contains household-specific entities.

## What is working well

- Firmware separates serial parsing, state, MQTT, provisioning, identity, OTA,
  and LED responsibilities.
- Normal transmission explicitly releases the UART TX pin afterward.
- UART detection validates decoded text rather than trusting edge timing alone.
- Network outages retain provisioning, and reset requires a physical button hold.
- Bounded queues and loss counters are better than unbounded memory growth.
- MAC-based device identity and centralized device information address duplicate
  device creation.
- Controls generally wait for observed state instead of assuming success.
- MQTT command values are allowlisted; the integration does not expose arbitrary
  serial commands through its normal service entities.
- PR #11's isolated tamper transition helper behaves correctly for unknown,
  unchanged, set, and clear values.

## Validation and limits

- GitHub HACS and Hassfest checks passed. CI does not run the Python tests,
  firmware builds, or entity/transport regression tests.
- All eight existing pure-model tests passed using the bundled Python runtime.
- All integration Python files parsed successfully.
- Four JSON configuration/translation files parsed successfully.
- Embedded JavaScript syntax checks passed for all 30 blocks in the tracked
  security dashboard and all 124 blocks in the tracked full dashboard. This is
  not a live Home Assistant render test or full YAML schema validation.
- The entity harness reproduced simultaneous-event loss, offline snapshot
  activity, and the partial-snapshot false tamper sequence. It also confirmed
  that ordinary open/close and isolated tamper/restore events work. The harness
  uses small Home Assistant stand-ins; it is not a full Home Assistant runtime.
- Attempted an ESP32-S3-Zero build using installed Espressif core 3.3.11 and
  USB CDC enabled. Stopped the review's build after roughly 15 minutes of
  unusually slow progress, as local commands also became sluggish. No completed
  compiler/linker result was obtained; firmware build success is unverified.
- No panel commands or OTA uploads were issued. Electrical behavior, actual
  alarm-state vocabulary, and performance under serial/network load still need
  bench validation.

## Recommended order

1. Correct incomplete trouble snapshots and add panel freshness/session handling.
2. Capture and implement entry-delay and active-alarm state transitions.
3. Fix PR #11 event publishing and establish reconnect baselines.
4. Fix command ordering and false user-action publications.
5. Add parser replay, entity, queue, and reconnect tests to CI alongside an S3 build.
6. Verify UART diagnostics, slow-client behavior, and authentication backoff.
