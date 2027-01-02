# Z-Wave topics

Z-Wave devices need panel firmware that answers the `zwb_` console commands. Stock GC2 firmware doesn't, and then none of these topics exist except `zwave/status`.

All topics are below the bridge's root topic, `<base>/<device>/`. Node numbers in topics have three digits. All topics are retained except `zwave/set` and `zwave/ping`.

The bridge's `manifest` has `"zwave":true` in its `capabilities`. Without it, ignore every `zwave/` topic: older bridge firmware leaves retained ones behind.

## `zwave/status`

```json
{"supported":true,"available":true,"control":false,"interface":1,"panel_build":20010,
 "device_count":2,"nodes":[5,20],"lists":4,"damaged_records":0,"lost_pushes":0}
```

- `supported`: `true`, `false`, or `null` while the bridge doesn't know yet. It can go back to `false` when a panel stops answering; its devices are kept.
- `interface` and `panel_build` are `0` until the panel has answered.
- `available`: the first complete list has arrived and the bridge can still talk to the panel. `false` in listen-only mode, during passthrough, while the panel restarts, and while its debug access is locked. When `false`, every Z-Wave entity is unavailable.
- `control`: the panel accepts Z-Wave commands.
- `nodes`: every node the bridge knows. Ignore retained topics of other nodes, and remove their entities, but only while `available` is `true`.

The bridge publishes `config`, `state` and `availability` of a node before the `status` that lists it. When a node's kind changes, it clears the node's topics and lists the node again only after the new `config`.

## `zwave/<node>/config`

```json
{"node":30,"kind":"thermostat","name":"Living Room","channels":1,"security":"s2a","zone":0,
 "controllable":true,
 "capabilities":{"mode":["off","heat","cool"],"fan":["auto","on"],
                 "heat":{"min":45.0,"max":85.0,"step":1.0},
                 "cool":{"min":60.0,"max":95.0,"step":1.0}}}
```

- `kind`: `switch`, `dimmer`, `lock`, `thermostat`, `sensor`, `other`.
- `channels`: 2 or more means a multi-relay device; its relays are channels 1, 2 and so on.
- `zone`: the alarm zone this sensor is linked to, `0` for none, or `null` while the panel doesn't know. Don't create or remove a contact entity while it is `null`.
- `security`: `none`, `s0`, `s2u`, `s2a`, `s2c` or `unknown`.
- `controllable`: whether the panel can control this device at all. For a lock it can change to `false` after the first command, when the panel refuses it because the lock was added without encryption.
- `capabilities` is `{}` for anything but a thermostat. An unknown limit is `null`.
- An empty message means the node was removed.

## `zwave/<node>/state` and `zwave/<node>/<channel>/state`

The first is for the whole device, the second for one relay of a multi-relay device.

```json
{"values":{"lock":{"value":"locked","source":"rep"},"bat":{"value":80,"source":"old"}}}
```

- `source`: `rep` reported by the device, `poll` asked by the panel, `old` the last value the panel remembers.
- `value` is `null` when unknown. Never show that as off, closed or locked.

| Value | Type |
|---|---|
| `on`, `open` | `true`, `false` |
| `level` | 0 to 99 |
| `lock` | `locked`, `unlocked`, `jammed` |
| `temp`, `heat`, `cool` | number |
| `unit` | `F`, `C` |
| `mode`, `fan` | text, as in `capabilities` |
| `bat` | 0 to 100, or `low` |

`bat` is only in the whole-device message. Only devices of kind `switch` and `dimmer` have relays. If a relay device temporarily reports one channel, its relay topics stay.

## `zwave/<node>/availability`

`online` or `offline`, from the panel's own failed-device mark. A device the panel hasn't judged yet is `online`. After a bridge restart, a device missing from the panel's first list stays listed but `offline` until a second list confirms that it is gone.

## `zwave/set`

Not retained. One command per message, for all devices:

```json
{"node":20,"channel":2,"property":"on","value":true,"request_id":"a1"}
```

- `property` is `on`, `level`, `lock`, `mode`, `fan`, `heat` or `cool`. `value` has the type from the table above.
- `channel` is `0` unless the device has relays, and may be left out. `request_id` is optional, up to 32 characters from `A-Z a-z 0-9 - _`.
- A command is never carried out late. If it is still waiting after 10 seconds (lock) or 30 seconds (everything else), it is dropped and reported as `expired`. Commands go out at most once a second, so 20 devices at once take about 20 seconds.
- The message is read strictly: unknown or repeated keys, and `1` instead of `true`, are refused.
- Lock commands go ahead of other waiting commands, but never ahead of an earlier one for the same device.
- Up to 32 commands can wait. When the queue is full, a lock command takes the place of the last other command, which ends as `failed` with `busy`. Further ones are refused with `busy`.

## `zwave/ping`

Not retained. Checks whether one device answers, for example to bring a device back that the panel has marked as failed:

```json
{"node":20,"request_id":"p1"}
```

- `request_id` is optional, as in `zwave/set`, and the message is read just as strictly.
- It works while the device is `offline`. Only send it when a person asks for it, never on a timer: it uses up lock batteries.
- One ping per device at a time. Another one is refused with `busy` while it runs, and for 5 seconds after it was sent. If the panel never reported how a ping ended, this lasts 40 seconds.
- Pings run one after another, also for different devices, and commands go first. One that can't be sent within 60 seconds ends as `failed` with the reason `busy`. It ends as `failed` with the reason `unavailable` when the bridge doesn't know the panel's clock.
- A ping never changes `availability` by itself: a device that answers comes back `online` when the panel says so. A device without power can also stay `online` for a long time after a ping without an answer.

## `zwave/ping_status`

```json
{"request_id":"p1","node":20,"status":"answered","reason":""}
```

| `status` | Meaning |
|---|---|
| `sent` | On its way to the panel |
| `answered` | The device received the ping. This doesn't prove that it would obey a command |
| `no_answer` | The device didn't answer |
| `failed` | The ping was not sent to the device, or its result was lost; see `reason`, with the same words as in `command_status` |
| `unknown` | This panel build can't tell, and nothing came from the device within 5 seconds |

Every `zwave/ping` message that isn't empty ends with exactly one `answered`, `no_answer`, `failed` or `unknown`. A message that can't be read has `node` `0` and the reason `invalid`. Only a restart of the bridge, or a flood of messages, can lose it.

If the panel restarts before the result is known, the ping ends as `failed` with the reason `restart`. If the console locks or USB passthrough starts, the reason is `unavailable`. Neither says anything about the device.

Panel builds from 20011 ping the device themselves. With older builds the bridge asks the device for its state instead: a new report from the device means `answered`, and silence means `unknown`, because a device that answers without a change looks the same.

## `zwave/command_status`

```json
{"request_id":"a1","node":20,"channel":2,"property":"on","status":"done","reason":""}
```

| `status` | Meaning |
|---|---|
| `sent` | On its way to the panel |
| `accepted` | The panel took the command |
| `done` | The device took the command |
| `failed` | The device or the panel refused; see `reason` |
| `no_answer` | Nothing came back. **The device may still have acted** |
| `expired` | Dropped before it was sent |

Every accepted `zwave/set` message ends with exactly one `done`, `failed`, `no_answer` or `expired`, also when the panel or the bridge connection restarts meanwhile. Only a restart of the bridge, or more than 80 commands at once, can lose it. `request_id` is returned unchanged.

| `reason` | Meaning |
|---|---|
| `invalid` | The message couldn't be read |
| `unsupported` | This panel can't control Z-Wave devices |
| `unavailable` | The bridge can't send to the panel now |
| `busy` | Too many commands, or the panel is adding or removing devices |
| `node` | No such device or relay |
| `property` | The device doesn't have this property, or it can't be set |
| `value` | Out of range or not supported by the device |
| `not_controllable` | The panel can only show this device |
| `dead` | The panel has marked the device as failed. Only from panel builds before 20011; later ones send the command anyway |
| `late` | The panel got to the command too late and didn't run it |
| `device` | The device refused or reported a failure, or the panel gave a reason the bridge doesn't know |
| `damaged` | The command was damaged on the way, and repeating it didn't help or came too late |
| `restart` | The panel restarted before answering |

`no_answer` has an empty reason, or `restart`. A command that was sent when the panel restarted always ends in `no_answer`, because the device may already have acted. `failed` therefore means the panel answered, or the command never left the bridge.

The device's new state always comes from its `state` topic, never from this one.
