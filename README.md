# 2GIGMQTT GC2 Bridge

Arduino firmware for a **Waveshare ESP32-S3-Zero** that listens to an
authorized 2GIG GC2 debug console, exposes it to one authenticated Tera Term
client on TCP port **4444**, and publishes conditioned panel data to MQTT.
The included Home Assistant custom integration turns that data into a complete
front end for the physical GC2 rather than creating a second alarm engine.

## Current behavior

- Opens an intentionally password-free captive setup network only when the
  bridge has no saved configuration.
- Saves Wi-Fi, Tera Term, and MQTT settings in ESP32 nonvolatile storage.
- Requires a separate 8-to-64-character password before a Telnet client can
  access the console. Only a salted, iterated hash of that password is stored.
- Begins passive UART baud detection 120 seconds after power-up and retries
  until it sees usable panel traffic. Hardware measurements only create an
  ordered candidate list. Each candidate must then decode recognizable panel
  text before it becomes the active baud.
- Defaults to **monitor mode** after baud detection. It unlocks the debug
  console, verifies it every 5 minutes, and automatically unlocks it again if
  needed. It reads live zone state and trouble memory every 30 seconds, panel
  security status every 60 seconds, and retained alarm memory after UART startup,
  network recovery, and every 5 minutes. It
  sends the larger read-only `zone_info 1` programming query after startup and
  every 6 hours.
- Decodes the panel's programmed `VoiceDesc` names and updates the retained
  MQTT inventory if a zone is renamed, enabled, disabled, or reprogrammed.
- Publishes zone activity, panel state, backup-battery status, firmware data,
  normalized panel/zone trouble conditions, alarm memory, RF/Z-Wave
  diagnostics, and transient events to MQTT.
- Exposes the GC2 chime and announcement sounder volume as both a synchronized
  Home Assistant fine-control slider and a preset dropdown, so automations can
  lower it overnight and restore it later.
- Uses a retained MQTT Last Will so Home Assistant marks the GC2 entities
  unavailable if the ESP32 or network disappears.

The current zone-name vocabulary is for the GC2 **EN_US** firmware family,
including the bench panel's V1.24 build. Unknown vocabulary tokens are ignored;
the zone number and type remain available as fallbacks. Live chime playback
labels are used only when no programmed name can be decoded; their internal
`chime_N-` prefix is never included in a Home Assistant entity name.

## Hardware

Default pin assignments are in `AppConfig.h`:

| J4 signal    | ESP32-S3-Zero pin | My wire colour |
|--------------|-------------------|----------------|
| 3.3 V        | 3V3      | Yellow         |
| GND          | GND               | Green          |
| TX (output)  | GPIO5 (ESP RX)    | Purple         |
| RX (input)   | GPIO6 (ESP TX)    | Red            |

On the GC2 the UART is the white 4-pin connector **J4**, on the back of the
board near TP2 and TP3. The pin order is not documented and wire colours can
differ, so identify each pin with a meter before connecting it. Connect J4's
3.3 V to the ESP32's 3V3 pin, not to 5V.

Powering the ESP32 from J4 loads the panel's own supply, and early firmware
caused random panel resets that way. If the panel restarts unexpectedly, power
the ESP32 over USB instead and leave J4's 3.3 V disconnected. Never connect USB
and J4's 3.3 V at the same time.

### Listen only

Tick **Listen only** on the setup page to make the bridge purely passive: it
never transmits to the panel, including after restarts, and does not unlock the
service console. The panel prints live sensor, arming, and Z-Wave activity
without being unlocked, so this is enough to follow zones and arming changes.
For a physical guarantee, also leave J4 RX (GPIO6) disconnected.

A bridge that has not been set up yet is always listen-only. The setting can be
changed later over Telnet with `/passive on` and `/passive off`, but
deliberately not over MQTT.

While listening only, arming state is unknown until it changes, and panel
trouble, tamper, alarm memory, and volume are not reported. Arm, disarm,
bypass, chime, and volume commands are rejected.

#### Getting zone names in listen-only mode

A listen-only bridge cannot ask the panel for its zone list, so zones start out
as "Zone 5" with no type. Fill them in one of two ways after setup:

1. **Turn listen-only off briefly (best result).** Over Telnet, enter
   `/passive off` and wait for "Refreshing read-only zone names", usually within
   two minutes. Check the list with `/zones`, then enter `/passive on`. This
   reads the name and type of every zone. The bridge transmits to the panel
   during this time, so J4 RX (GPIO6) must be connected.
2. **Do a walk test (never transmits).** With the system disarmed, open and
   close every door and window and walk past every motion sensor. Leave a few
   seconds between zones so that each announcement is matched to the right one.
   The bridge learns a zone's type when it opens, and its name if the panel
   announces it. Zones without a voice chime get a type but no name.

Do not set off smoke, carbon monoxide, or other 24-hour sensors to name them:
they can cause an alarm even when the system is disarmed.

Names and types are saved and survive restarts. In full-control mode they are
always read from the panel, and those values take priority over learned ones. A
learned value changes only after the new one has been heard twice. Use
`/zones forget` to clear them, for example after removing zones. Anything still
unnamed can be renamed in Home Assistant.

## Arduino IDE setup

1. Install **ESP32 by Espressif Systems** version 3.3.5 or newer in Boards
   Manager.
2. Install **PubSubClient by Nick O'Leary** version 2.8 from Library Manager.
3. Select **Waveshare ESP32-S3-Zero** as the board.
4. Set **USB CDC On Boot** to **Enabled**. To include
   [USB passthrough](#usb-passthrough), also set **USB Mode** to
   **USB-OTG (TinyUSB)**.
5. Open `2GIGMQTT.ino`, compile, and upload.
6. Open Serial Monitor at 115200 baud for status messages.

## Authenticated OTA updates

After this firmware has been installed once by USB, later sketches can be
uploaded over the normal Wi-Fi network directly from Arduino IDE. OTA is not
started on the open provisioning access point. It uses port **3232**, advertises
the bridge's MAC-derived hostname, and requires the same 8-to-64-character
bridge password used by Tera Term. Only a SHA-256 password hash is retained for
OTA authentication.

For a newly provisioned bridge, OTA is ready as soon as Wi-Fi connects. A
bridge that was already provisioned before OTA support was installed does not
yet have the required SHA-256 hash: connect to port 4444 and successfully enter
the existing bridge password once. Within a few seconds Serial Monitor shows:

```text
[ota] Arduino IDE network upload ready as gc2-bridge-aabbccddeeff.local on port 3232
```

To upload:

1. Keep the computer and bridge on the same local network.
2. In Arduino IDE, open **Tools > Port** and select the network port named
   `gc2-bridge-aabbccddeeff`.
3. Click **Upload** and enter the bridge password when requested.
4. Leave power connected until the upload completes and the bridge reboots.

Saved Wi-Fi, bridge, and MQTT settings survive a successful OTA update. Holding
BOOT for the documented factory-reset interval erases the OTA credential along
with the other saved settings. If the network port is absent, first confirm the
`[ota] ... ready` message, then disable any VPN and allow local mDNS and TCP/UDP
port 3232 through the computer's firewall.

## Provisioning

When no saved configuration exists, Serial Monitor shows a temporary network:

```text
[wifi] Network:  GC2-Bridge-AABBCCDDEEFF
[wifi] Password: none (open network)
```

Join it and use the captive page. If the page does not appear automatically,
open `http://192.168.4.1/`. Configure:

- the normal Wi-Fi network and password;
- an 8-to-64-character Tera Term bridge password;
- MQTT broker hostname/IP and port;
- optional MQTT username and password;
- base topic, normally `2gig/gc2`;
- Home Assistant GC2-integration discovery, normally enabled.

The setup access point shuts down after the station connection succeeds.
Once settings have been saved, losing Wi-Fi never reopens the setup access
point: the bridge remains provisioned and continues retrying the saved network.
Hold BOOT for the documented factory reset to erase settings and authorize a
new provisioning session.

## Tera Term and console modes

Create a TCP/IP connection using Telnet, host
`gc2-bridge-aabbccddeeff.local` (or the IP shown in Serial Monitor), port
**4444**, with local echo off. The 12 hexadecimal digits are that ESP's
factory-programmed Wi-Fi station MAC. Enter the bridge password when prompted.

The ESP32 handles these local commands and never forwards them verbatim:

| Command | Action |
|---|---|
| `/monitor` | Automatic-control monitor mode. Blocks arbitrary typed panel commands, resumes persistent debug-unlock supervision, and schedules a zone-programming refresh. |
| `/status` | Show firmware, panel access, baud rate, receive-error and dropped-output counters, and whether the panel supports Z-Wave. |
| `/zones` | List known zones with their type, name, and whether they came from the panel or were learned. |
| `/zones forget` | Clear saved zone names and types and start again. |
| `/passive on` | Save listen-only: never transmit to the panel, including after restarts. |
| `/passive off` | Save full control and return to monitor mode. |
| `/listen on` | Strictly passive mode until the next restart. Clears queued input and blocks **all** UART transmissions, including unlock checks and metadata polls. |
| `/listen off` | Maintenance mode. Allows authenticated typed commands and resumes persistent debug-unlock supervision. |
| `/unlock` | Immediately schedules the automatic debug-unlock sequence in monitor or maintenance mode. |
| `/baud auto` | Stop the current UART and immediately restart automatic baud detection. |
| `/passthrough` | Connect USB straight to the panel until RESET is pressed. Needs a PC on USB; see [USB passthrough](#usb-passthrough). |
| `/baud 115200` | Immediately set the UART to the supplied hardware-valid baud rate. Any valid integer rate is accepted. |

Normal typed panel commands are allowed only in maintenance mode and are paced
at one command per second. Panel output continues to stream in every mode.
Unless listen-only is saved, the bridge starts in Monitor mode. It is safe from arbitrary typed maintenance
input, but it is not zero-TX: it maintains debug access, requests zone
programming, and can issue allow-listed MQTT control commands. Use `/listen on`
whenever the ESP32 must remain completely passive; MQTT control is rejected
until `/monitor` or `/listen off` restores transmission.

GPIO6 starts and remains electrically high-impedance while listening and while
baud candidates are validated. For a deliberate monitor or maintenance
command, the bridge attaches the UART transmitter only for the command bytes,
waits for the final stop bit, and immediately releases GPIO6 back to an input.
This prevents the UART's normal driven-high idle state from continuously
holding off a 345 MHz receiver that shares the panel line. `/listen on` also
releases GPIO6 immediately. If GPIO6 is wired directly against the receiver's
push-pull UART output, intentional writes still require electrical isolation or
a separate console input; two push-pull outputs must not drive one wire.

Automatic baud validation is fully passive. Trial bytes are not forwarded to
Tera Term, parsed into MQTT, or allowed to trigger `zone_info` polling. A baud
is accepted only after it produces a mostly printable line containing generic
panel evidence such as firmware/build information, EVENT, sensor/zone output,
battery data, subsystem logging, or a correctly shaped console timestamp. The
match does not depend on an exact firmware version, programmed zone name, or
sensor identifier. Automatic trials run in the observed-panel order **19200,
115200, then 38400**, with each candidate receiving a full 60-second passive
window unless recognizable text validates it sooner. Garbage never causes an
early switch. Other hardware-valid rates remain available through `/baud` and
the MQTT recovery control, but are not included in automatic detection.

## USB passthrough

The ESP32 can stand in for a USB-to-serial cable, for the panel's firmware
updater or its console. The alarm bridge is offline while it does.

**Arduino IDE settings:** USB Mode **USB-OTG (TinyUSB)** and USB CDC On Boot
**Enabled**. With any other USB Mode the bridge works normally but passthrough
is left out. Windows gives a TinyUSB build a different COM port number.

**Power:** never connect USB and the panel's 3V3 wire together. Disconnect the
3V3 (yellow) wire first and keep ground, GP5, and GP6 connected. USB also keeps
the ESP32 running while the panel is power-cycled.

The panel side follows the baud rate, parity, and stop bits chosen in the PC
program, from 300 baud up, including changes made while connected. Passthrough
starts, and the LED turns **blue**, when any of these happens:

- the panel updater sends its connect message, at any baud rate
- a PC program sends anything at a baud rate other than 115200
- `/passthrough` is entered on the Telnet console, for a console at 115200; it
  is refused unless a PC is connected by USB

To update panel firmware, start connecting in the updater, wait for the blue
LED, and then power-cycle the panel while the updater is still trying.

Passthrough never ends by itself, and the PC cannot reset the ESP32 while it is
on. **Press RESET to return to bridge mode.** Until then Wi-Fi, MQTT, Telnet,
wireless upload, and the USB log are off, and only bytes from the PC reach the
panel. **This applies even when listen-only is saved.**

The panel's 345 MHz receiver shares the line that the bridge sends on, and a
panel that starts while that line is driven may not find its receiver. So the
bridge holds the line for the whole update and lets go when the updater restarts
the panel, or when the updater closes the port. With a console, it lets go after
2 seconds without input. If sensors are missing after an update, press RESET on
the ESP32 and then power-cycle the panel.

To upload ESP32 firmware over USB, press RESET first; if the upload cannot
connect, hold BOOT while pressing RESET. Wireless upload also works.

An interrupted update can leave the panel unable to start. Have a JTAG recovery
path, disable sleep on the PC, and do a read-only operation first.
To check the ESP32 and cable without a panel, run
`tools/passthrough_loopback.py` with GP5 joined to GP6.

## MQTT topic layout

Each board derives its setup SSID, network hostname, and stable MQTT device ID
from the full factory-programmed ESP Wi-Fi station MAC. With the default base
topic, topics resemble:

```text
2gig/gc2/gc2_bridge_aabbccddeeff/availability
2gig/gc2/gc2_bridge_aabbccddeeff/manifest
2gig/gc2/gc2_bridge_aabbccddeeff/version
2gig/gc2/gc2_bridge_aabbccddeeff/panel/state
2gig/gc2/gc2_bridge_aabbccddeeff/panel/status
2gig/gc2/gc2_bridge_aabbccddeeff/panel/security
2gig/gc2/gc2_bridge_aabbccddeeff/panel/trouble
2gig/gc2/gc2_bridge_aabbccddeeff/panel/trouble/00
2gig/gc2/gc2_bridge_aabbccddeeff/panel/alarm_memory
2gig/gc2/gc2_bridge_aabbccddeeff/panel/set
2gig/gc2/gc2_bridge_aabbccddeeff/panel/bypass/set
2gig/gc2/gc2_bridge_aabbccddeeff/panel/zone_chime/set
2gig/gc2/gc2_bridge_aabbccddeeff/panel/sounder_volume
2gig/gc2/gc2_bridge_aabbccddeeff/panel/sounder_volume/set
2gig/gc2/gc2_bridge_aabbccddeeff/panel/command_status
2gig/gc2/gc2_bridge_aabbccddeeff/panel/battery
2gig/gc2/gc2_bridge_aabbccddeeff/panel/firmware
2gig/gc2/gc2_bridge_aabbccddeeff/uart/baud
2gig/gc2/gc2_bridge_aabbccddeeff/uart/baud/set
2gig/gc2/gc2_bridge_aabbccddeeff/zone/02/state
2gig/gc2/gc2_bridge_aabbccddeeff/user/001/state
2gig/gc2/gc2_bridge_aabbccddeeff/diagnostic
2gig/gc2/gc2_bridge_aabbccddeeff/event
```

The manifest, availability, state, zone, and observed-user topics are retained.
The `event` topic is not retained. The manifest identifies the transport schema,
full MAC-derived device ID, selected root topic, bridge version, and supported
capabilities. This lets Home Assistant reconstruct the panel even if it was not
running during the GC2's initial programming poll.

A zone state payload includes `state` (`ON`, `OFF`, or `UNKNOWN`), programmed
name, zone type, enabled/input fields, RF ID, raw panel values, last-seen
uptime, per-zone `battery_known`/`battery_low` fields, and separate bypass
fields. It also contains normalized `trouble_active`, `tamper`, and
`supervision_lost` fields. The bridge initializes state from the panel's read-only `zones` query,
then conditions live RF packets and open/restore messages. A bypassed open
sensor remains `ON`; the bridge never hides an open contact by reporting it
closed. `state_live` is `true` when the panel printed the change as it happened,
and `false` when a poll or a sensor's routine check-in supplied the state.

Every zone transition is taken from three independent console lines so a
single lost line cannot leave a stale state: the sensor-layer RF packet
(`SENSOR -- rf_id ... status`), the sensor-layer `Zone N OPENED/RESTORED`
text, and the alarm engine's own `EVENT_ZONE_OPENED OPEN/CLOSE on zone N`.
The RF status byte is decoded per zone: bit `0x80` is loop 1, `0x20` loop 2,
`0x10` loop 3, `0x40` the cover tamper switch, and `0x08` low battery. Only
the loop bit matching the zone's programmed input (the `In` column of
`zone_info`) is treated as open/closed, because a door wired to loop 2 keeps
its unused loop 1 bit set permanently. Each transition is queued and
published in order, so a door that opens and closes within one publish cycle
still reaches Home Assistant as `ON` followed by `OFF`. The 30-second `zones`
poll remains the reconciliation source; every time it disagrees with the
live-tracked state the `poll_corrections` diagnostic counter increments.

Sensor tamper is tracked live from the packet bit and from the panel's
`Zone N TAMPERED` / `TAMPER RESTORE` / `TAMPER DETECTED` / `TAMPER restored`
lines, and live `trouble_memory_add` / `trouble_memory_restore` lines update a
zone's tamper, low-battery, and supervision-loss fields the moment the panel
records them instead of waiting for the next trouble-memory poll. Panel
enclosure tamper is likewise updated from the live `PANEL TAMPER DETECTED` /
`restored` lines.

The `diagnostic` topic also reports `uart_rx_errors` (UART driver overflow
events, which mean panel bytes were lost), `mqtt_reconnects`, and
`poll_corrections`. The panel UART receive buffer is 32 KB, about 2.8 s of
continuous output at 115200 baud.

`panel/trouble` contains retained aggregate counts. Each populated
`panel/trouble/NN` topic contains the GC2 trouble-memory slot, zone, description,
active/restored state, acknowledgement state, and panel ticks. Empty slots are
deleted after each complete poll. `panel/security` is conditioned from the
read-only `panel_status` command and reports AC loss, panel/siren tamper, RF
jamming, communication failures, and reset-required state. The similarly named
GC2 simulator commands are never used.

`panel/alarm_memory` recovers the panel's retained alarm-memory flags after the
UART starts and after network connectivity returns. It is refreshed every five
minutes so an ESP32 or Home Assistant restart does not silently discard a
latched GC2 alarm indication.

An observed-user payload contains the numeric GC2 user ID, its last reported
action, origin, and bridge uptime. User `0` is the GC2 remote/system actor seen
with Alarm.com operations; positive IDs are panel users. Keypad codes and other
credentials are never published. The integration adds new user-ID entities as
they appear in normal panel activity.

`panel/state` is the retained Home Assistant alarm state: `disarmed`, `arming`,
`armed_home`, or `armed_away`. `panel/status` adds the detected mode, origin,
panel user, raw arming flags, and change time. Publish one of the following
non-retained payloads to `panel/set`:

```text
ARM_HOME
ARM_AWAY
DISARM
```

After baud detection, the bridge obtains the panel's daily debug unlock and
keeps that session available. It verifies `debug_lock_state` with `panel_misc`
every 5 minutes and runs the full unlock sequence again if the panel reports
locked; a failed attempt is retried after 30 seconds. MQTT control can therefore
send its single allow-listed command (`arm_stay 0`, `arm_flags 0 A00`, or `disarm 0`)
as soon as unlock is confirmed, without a per-command unlock/relock delay. The
result is retained on `panel/command_status`. `submitted` means the panel
command was transmitted; the actual result is determined only from subsequent
console state output. Strict `/listen on` mode rejects MQTT control and pauses
unlock supervision.

GC2 firmware 1.5 support is experimental. That version has no `arm_flags`
command, so the bridge falls back to `arm_away 0`. The panel may then arm Stay
instead of Away if no exit door opens during the exit delay.

Physical zone bypass uses `panel/bypass/set` with a non-retained JSON payload:

```json
{"zone":2,"bypassed":true}
```

`false` requests an unbypass. Only zones 1 through 74 are accepted. Each
request waits for the shared persistent unlock if necessary, then maps to the
panel's literal `bypass <zone>` or `unbypass <zone>` command. Stale retained
alarm, bypass, chime, and volume commands are deleted before the bridge
subscribes.

Per-zone chime type uses `panel/zone_chime/set` with a non-retained JSON
payload:

```json
{"zone":2,"mode":0}
```

`mode` follows the console's `zone_chime` help: `0` none, `1` voice,
`2` voice and ding-dong, `3` loud ding-dong, `4` voice and loud ding-dong,
`5` ding-dong. The bridge sends the literal `zone_chime <zone> <mode>`
command, which the panel commits to its settings flash. Each zone's current
value is reported as `chime_known`/`chime_mode` in its retained state record,
taken from the `Ch` column of `zone_info 1`. A request whose mode already
matches the retained value is skipped without touching the panel, so repeated
automations never cause needless flash writes. After a change is submitted the
bridge pulls the next `zone_info 1` programming read forward so the new value
is confirmed from the panel rather than from the command echo.

Protected MQTT commands (alarm, bypass, chime, volume) that arrive while one
is already in flight are queued, up to eight deep, and sent one at a time
through the bridge's single command-pacing gate. An automation that changes
several zones at once is therefore carried out in full instead of only its
first zone.

Chime and announcement volume uses the GC2 console's normalized
`sounder_volume 0-100` control. Publish an integer from `0` through `100` to
the non-retained `panel/sounder_volume/set` topic. The bridge sends only that
allow-listed command after debug access is confirmed. It does not update the
retained state from the echoed request: it waits for an applied
`master_volume` trace or a live sounder/chime line. The read-only
`sounder_status` command is polled after a change and every 30 seconds, but its
separate transient output-channel volume is deliberately ignored.
On restart the bridge clears a stale retained volume until a fresh physical
panel value is observed, so Home Assistant cannot present yesterday's value as
current.
Strict `/listen on` mode rejects volume control along with the other MQTT
controls.

The retained `uart/baud` topic reports `detecting` or the active numeric baud.
The bridge mirrors that applied value as a retained message on `uart/baud/set`
as well. Publish `auto` or any hardware-valid integer baud to the `/set` topic
to recover or override the connection remotely. External commands should not
be retained; the bridge clears stale commands when connecting and then restores
the current applied value.
The Home Assistant integration exposes the applied UART baud and persistent
debug-unlock state as diagnostic entities. Manual baud recovery remains
available by publishing to the `/set` topic.

Serial Monitor prints each candidate as it is tested and the recognizable line
that validates the selected rate. If a panel uses a different rate, set it
directly using Tera Term or MQTT and use `/baud auto` later to retry the normal
three-rate sequence.

Firmware upgrading from the original direct MQTT-discovery releases
automatically deletes those retained Home Assistant entities. The custom
integration then owns the alarm panel, zones, bypass controls, and diagnostics,
preventing duplicate alarm entities.

## Z-Wave devices

The bridge can publish and control the panel's own Z-Wave devices: switches,
dimmers, locks, thermostats, and sensors. This needs **custom panel firmware**
that answers the `zwb_` console commands. Stock GC2 firmware does not; the
bridge then asks up to three times after each debug unlock, and everything else
works as usual.

Alarm commands always go before Z-Wave commands, and a Z-Wave command that
waits too long is dropped instead of being carried out late. See
[the Z-Wave topics](docs/zwave-mqtt.md) for the MQTT messages. Anyone who can
publish to the broker can unlock a door, so use a broker with a password on a
trusted network.

## Home Assistant GC2 integration

The project includes `custom_components/gc2_panel` in the root layout required
by HACS. It treats the
GC2 as the alarm engine and Home Assistant as its front end. After one bridge
topic is selected it subscribes to that complete topic tree and automatically
creates:

- one `alarm_control_panel` for the physical GC2;
- one `binary_sensor` for every active programmed zone, using the programmed
  name and appropriate device class;
- one event entity for panel arming changes and enclosure tamper, and one per
  zone for meaningful activity including sensor tamper and its restore;
  initial synchronization, reconnect recovery, and repeated supervisory reads
  do not emit events;
- one diagnostic low-battery binary sensor for every zone;
- zone trouble, tamper, and supervision-loss binary sensors;
- panel trouble, tamper, siren tamper, RF-jam, AC-loss, communication-failure,
  reset-required, and latched-alarm-memory binary sensors;
- one physical bypass switch for every zone;
- one chime-type selector for every zone (off, voice, ding-dong, and the
  panel's combined variants), read back from the panel's zone programming
  table and written through the console's `zone_chime` command;
- confirmation-protected bypass and restore actions from dashboard Attention
  cards, matched to the correct bridge and zone number;
- one fine-control volume slider from 0% through 100% and a dashboard-friendly
  preset dropdown for 0%, 10%, 25%, 50%, 75%, and 100%;
- panel battery, firmware, UART, debug-unlock, command-status, and console
  diagnostic sensors;
- a diagnostic sensor for every GC2 user ID observed in panel activity.

Install it through HACS by adding
`https://github.com/afallows/2GIGMQTT` as a custom **Integration** repository.
For a manual installation, copy `custom_components/gc2_panel` into Home
Assistant's `/config/custom_components/` directory and restart Home Assistant.
MQTT must already be configured in Home Assistant. With integration discovery enabled in
the bridge portal, Home Assistant shows the MAC-identified GC2 under
**Settings > Devices & services > Discovered**. Select it and confirm its MQTT
topic. If discovery was disabled, choose **Add Integration > 2GIG GC2 Panel**
and enter the full topic, for example
`2gig/gc2/gc2_bridge_aabbccddeeff`.

The integration uses the MAC-derived config-entry device ID from the beginning
of platform setup. Its device-registry identity therefore cannot change based
on which retained MQTT message arrives first. During an upgrade it removes an
empty legacy `2GIG GC2 Panel` registry device after all entities have migrated
to the MAC-identified device; a device containing any entity is never removed.
Firmware also re-sends deletion
messages for the obsolete native MQTT discovery entities whenever Home
Assistant announces that it is online.

Retained zone records make setup independent of timing. New zones and user IDs
are added while the integration is running; renamed zones update without
changing their unique IDs. A disabled zone's retained record is deleted after
the next programming poll so it is no longer treated as part of the inventory.

Zone device classes are conditioned as follows:

| GC2 meaning | Home Assistant device class |
|---|---|
| Door, entry, or gate | `door` |
| Garage door | `garage_door` |
| Window | `window` |
| Motion/interior | `motion` |
| Smoke/fire | `smoke` |
| Carbon monoxide | `carbon_monoxide` |
| Gas | `gas` |
| Water/flood | `moisture` |
| Glass break | `sound` |
| High / low temperature | `heat` / `cold` |
| Unclassified contact | `opening` |

Home and Away arming, disarming, bypass, and zone-chime changes go to the
actual GC2. The integration does not optimistically change state: it waits for
the console to report what the panel really did. The ESP bridge maintains and periodically
verifies debug access so allow-listed controls do not pay the full unlock delay
for every action. An open zone continues to report open when physically
bypassed; bypass is separate GC2 state.

Alarmo is not required and should not be configured as a second independent
alarm engine for the same system. The integration uses Home Assistant's standard
alarm and binary-sensor interfaces, so ordinary dashboards and automations can
display and control the GC2 directly.

## Factory reset

After the sketch is running, hold the board's **BOOT** button for 10 seconds.
The bridge erases Wi-Fi, the Tera Term password hash, and all MQTT settings,
then restarts in provisioning mode. Do not hold BOOT while resetting or
applying power because GPIO0 is also the ESP32-S3 boot-mode strap.

## Security notes

Telnet and ordinary MQTT are plaintext protocols. Credentials and panel data
can be observed by anyone able to capture traffic on that LAN. Use a trusted,
isolated network and equipment you are authorized to service.

The provisioning network is open by design. Provision in a controlled location
because anyone within radio range can submit new settings while it is active.
The setup network is disabled after a successful connection and is never
reopened merely because the configured Wi-Fi network is unavailable. A physical
10-second BOOT-button factory reset is required before it can return.

Monitor and maintenance modes deliberately keep the GC2 debug console unlocked;
`/listen on` is the only strict zero-transmit mode and pauses those checks.
Maintenance mode additionally exposes state-changing GC2 commands to an
authenticated user. The pacing limit prevents overrunning the console but does
not make dangerous panel commands safe. Keep deployed or monitored alarm
services disconnected during bench work.
