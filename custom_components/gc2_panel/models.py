"""Pure MQTT state model for a GC2 panel."""

from __future__ import annotations

from dataclasses import dataclass, field
import json
import re
from typing import Any

_ZONE_TOPIC = re.compile(r"zone/(\d{2})/state$")
_USER_TOPIC = re.compile(r"user/(\d{3})/state$")
_TROUBLE_TOPIC = re.compile(r"panel/trouble/(\d{2})$")
_ZWAVE_NODE_TOPIC = re.compile(r"zwave/(\d{3})/(config|state|availability)$")
_ZWAVE_CHANNEL_TOPIC = re.compile(r"zwave/(\d{3})/(\d{1,3})/state$")

ZWAVE_KINDS = ("switch", "dimmer", "lock", "thermostat", "sensor", "other")
# Reasons of a failed command that have their own message.
ZWAVE_FAILURE_REASONS = (
    "invalid",
    "unsupported",
    "unavailable",
    "busy",
    "node",
    "property",
    "value",
    "not_controllable",
    "dead",
    "late",
    "device",
    "damaged",
    "restart",
)
# Those whose message also fits a ping.
_ZWAVE_SHARED_PING_REASONS = (
    "invalid",
    "unsupported",
    "unavailable",
    "node",
    "not_controllable",
    "dead",
    "damaged",
)
# How a ping can end, and the state that shows it. Home Assistant uses the
# state `unknown` itself, for a device that was never pinged.
ZWAVE_PING_RESULTS = {
    "answered": "answered",
    "no_answer": "no_answer",
    "failed": "failed",
    "unknown": "not_reported",
}
# Kinds with one entity per relay when the device has several channels.
ZWAVE_RELAY_KINDS = ("switch", "dimmer")

PANEL_STATE_EVENT_TYPES = (
    "disarmed",
    "arming",
    "armed_home",
    "armed_away",
    "pending",
    "triggered",
)
PANEL_ACTIVITY_EVENT_TYPES = PANEL_STATE_EVENT_TYPES + (
    "panel_tampered",
    "panel_tamper_restored",
)
ZONE_ACTIVITY_EVENT_TYPES = (
    "opened",
    "closed",
    "detected",
    "clear",
    "wet",
    "dry",
    "smoke",
    "carbon_monoxide",
    "gas",
    "temperature_alarm",
    "normal",
    "glass_break",
    "active",
    "idle",
    "tampered",
    "tamper_restored",
)


def panel_activity_transition(previous: str, current: str) -> str | None:
    """Return a genuine panel transition, excluding initialization states."""
    if (
        previous not in PANEL_STATE_EVENT_TYPES
        or current not in PANEL_STATE_EVENT_TYPES
        or previous == current
    ):
        return None
    return current


def tamper_transition(
    previous: bool | None, current: bool | None, prefix: str = ""
) -> str | None:
    """Describe a tamper change once both sides are known; None otherwise.

    The first report after startup (previous unknown) is not an event, so a
    bridge or Home Assistant restart never logs a tamper that did not happen.
    """
    if previous is None or current is None or previous == current:
        return None
    return f"{prefix}tampered" if current else f"{prefix}tamper_restored"


def zone_device_class(zone: dict[str, Any]) -> str:
    """Return the Home Assistant binary sensor class describing a zone."""
    text = f"{zone.get('name', '')} {zone.get('zone_type', '')}".lower()
    if "carbon monoxide" in text:
        return "carbon_monoxide"
    if "smoke" in text or "fire" in text:
        return "smoke"
    if "water" in text or "flood" in text:
        return "moisture"
    if "gas" in text:
        return "gas"
    if "motion" in text or "interior" in text:
        return "motion"
    # Before the location words: a glass break or temperature sensor in the
    # garage is not a garage door.
    if "glass break" in text:
        return "sound"
    if "temperature" in text or "freezer" in text:
        if "high" in text:
            return "heat"
        return "cold" if "low" in text else "problem"
    if "window" in text:
        return "window"
    if "garage" in text:
        return "garage_door"
    if any(value in text for value in ("door", "entry", "gate")):
        return "door"
    return "opening"


def zone_activity_transition(
    zone: dict[str, Any], previous: str | None, current: str | None
) -> str | None:
    """Describe a genuine zone transition, excluding initialization states.

    A listen-only bridge starts with every zone unknown. The first change is
    still genuine when the bridge marks it as seen live (firmware 0.10.1).
    """
    if current not in ("ON", "OFF"):
        return None
    if previous not in ("ON", "OFF") and not (
        previous == "UNKNOWN" and zone.get("state_live") is True
    ):
        return None
    if previous == current:
        return None

    active = current == "ON"
    text = f"{zone.get('name', '')} {zone.get('zone_type', '')}".lower()
    if "carbon monoxide" in text:
        return "carbon_monoxide" if active else "clear"
    if "smoke" in text or "fire" in text:
        return "smoke" if active else "clear"
    if "water" in text or "flood" in text:
        return "wet" if active else "dry"
    if "gas" in text:
        return "gas" if active else "clear"
    if "motion" in text or "interior" in text:
        return "detected" if active else "clear"
    if "glass break" in text:
        return "glass_break" if active else "clear"
    if "temperature" in text or "freezer" in text:
        return "temperature_alarm" if active else "normal"
    if "keyfob" in text:
        return "active" if active else "idle"
    if any(value in text for value in ("door", "entry", "gate", "window")):
        return "opened" if active else "closed"
    return "active" if active else "clear"


def _json_object(payload: str) -> dict[str, Any] | None:
    try:
        value = json.loads(payload)
    except (TypeError, ValueError):
        return None
    return value if isinstance(value, dict) else None


def _number(value: Any) -> float | int | None:
    """Return a JSON number; booleans and text are not numbers."""
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    return value


def zwave_level_to_brightness(level: Any) -> int | None:
    """Convert a Z-Wave level (0 to 99) to a brightness (0 to 255)."""
    number = _number(level)
    if number is None or not 0 <= number <= 99:
        return None
    return round(number * 255 / 99)


def zwave_brightness_to_level(brightness: float) -> int:
    """Convert a brightness to a Z-Wave level; only 0 may switch off."""
    if brightness <= 0:
        return 0
    return min(99, max(1, round(brightness * 99 / 255)))


def zwave_snap_to_step(
    value: float, low: float | None, high: float | None, step: float | None
) -> float | None:
    """Fit a setpoint to the device's steps; None when it is out of range.

    Home Assistant converts between F and C, so a value that was a whole step
    in one unit arrives slightly beside it in the other.
    """
    if step is not None and step > 0:
        base = low if low is not None else 0.0
        value = base + round((value - base) / step) * step
    value = round(value, 1)
    if (low is not None and value < low) or (high is not None and value > high):
        return None
    return value


def zwave_command_error(status: str, reason: str) -> str | None:
    """Return the message key for a command that ended badly, else None.

    Only a command that may have reached the device gets a message warning
    that it may have acted. `no_answer` always does, whatever its reason.
    """
    if status == "expired":
        return "zwave_expired"
    if status == "no_answer":
        if reason in ("", "restart"):
            return "zwave_restart" if reason else "zwave_no_answer"
        return "zwave_no_answer_reason"
    if status == "failed":
        if reason in ZWAVE_FAILURE_REASONS:
            return f"zwave_{reason}"
        return "zwave_failed_reason" if reason else "zwave_failed"
    return None


def zwave_ping_error(status: str, reason: str) -> str | None:
    """Return the message key for a ping that ended badly, else None.

    `unknown` is no error: the panel just can't tell. A ping changes nothing,
    so unlike a command it never needs a warning that the device may have acted.
    """
    if status not in ("no_answer", "failed"):
        return None
    if reason == "restart":
        return "zwave_ping_restart"
    if status == "no_answer":
        return "zwave_ping_no_answer"
    if reason == "busy":
        return "zwave_ping_busy"
    if reason in _ZWAVE_SHARED_PING_REASONS:
        return f"zwave_{reason}"
    return "zwave_ping_failed_reason" if reason else "zwave_ping_failed"


@dataclass(frozen=True, slots=True)
class ZwaveEntityKey:
    """What one Z-Wave entity stands for, independent of any name."""

    node: int
    kind: str
    channel: int = 0
    battery: bool = False
    ping: bool = False
    last_ping: bool = False

    @property
    def role(self) -> str:
        """Return `battery`, `ping`, `last_ping`, or the kind for a main entity."""
        if self.battery:
            return "battery"
        if self.last_ping:
            return "last_ping"
        return "ping" if self.ping else self.kind

    def unique_id(self, bridge_id: str) -> str:
        """Return the entity's unique id, which a rename never changes."""
        base = zwave_device_identifier(bridge_id, self.node, self.kind)
        suffix = "" if self.role == self.kind else f"_{self.role}"
        return f"{base}_{self.channel}{suffix}"


def zwave_device_identifier(bridge_id: str, node: int, kind: str) -> str:
    """Identify a device; a node number reused for another kind is a new one."""
    return f"{bridge_id}_zwave_{node:03d}_{kind}"


def parse_zwave_unique_id(bridge_id: str, unique_id: str) -> ZwaveEntityKey | None:
    """Return the key behind a unique id of this bridge's Z-Wave entities."""
    match = re.fullmatch(
        rf"{re.escape(bridge_id)}_zwave_(\d{{3}})_([a-z]+)_(\d+)"
        r"(_battery|_ping|_last_ping)?",
        unique_id,
    )
    if match is None:
        return None
    return ZwaveEntityKey(
        int(match[1]),
        match[2],
        int(match[3]),
        battery=match[4] == "_battery",
        ping=match[4] == "_ping",
        last_ping=match[4] == "_last_ping",
    )


def parse_zwave_device_identifier(
    bridge_id: str, identifier: str
) -> tuple[int, str] | None:
    """Return node and kind of one of this bridge's Z-Wave devices."""
    match = re.fullmatch(
        rf"{re.escape(bridge_id)}_zwave_(\d{{3}})_([a-z]+)", identifier
    )
    return None if match is None else (int(match[1]), match[2])


@dataclass(slots=True)
class ZwaveSnapshot:
    """Z-Wave devices of the panel, in whatever order their topics arrive."""

    # Whether the bridge's manifest lists Z-Wave. Older bridge firmware leaves
    # the retained topics of a newer one behind, which nobody updates.
    supported: bool = False
    status: dict[str, Any] = field(default_factory=dict)
    configs: dict[int, dict[str, Any]] = field(default_factory=dict)
    # Values by node and channel; channel 0 is the whole device.
    states: dict[tuple[int, int], dict[str, Any]] = field(default_factory=dict)
    online: dict[int, bool] = field(default_factory=dict)
    # Result and reason of each device's last ping.
    pings: dict[int, tuple[str, str]] = field(default_factory=dict)

    @property
    def available(self) -> bool:
        """Whether the bridge has a complete list and can reach the panel."""
        return self.supported and self.status.get("available") is True

    @property
    def nodes(self) -> frozenset[int] | None:
        """Nodes the bridge knows, or None when it has not said."""
        nodes = self.status.get("nodes")
        if not isinstance(nodes, list):
            return None
        return frozenset(
            node for node in nodes if isinstance(node, int) and not isinstance(node, bool)
        )

    def has_node(self, node: int) -> bool:
        """Whether a node is real and not a retained leftover."""
        return node in (self.nodes or ()) and node in self.configs

    def kind(self, node: int) -> str | None:
        """Return the kind of a configured node; unknown kinds are `other`."""
        config = self.configs.get(node)
        if config is None:
            return None
        kind = config.get("kind")
        return kind if kind in ZWAVE_KINDS else "other"

    def name(self, node: int) -> str:
        """Return the name programmed in the panel."""
        name = self.configs.get(node, {}).get("name")
        return str(name) if name else f"Z-Wave device {node}"

    def channels(self, node: int) -> int:
        """Return the number of channels, at least 1."""
        channels = _number(self.configs.get(node, {}).get("channels"))
        return min(255, max(1, int(channels))) if channels is not None else 1

    def controllable(self, node: int) -> bool:
        """Both the panel and the device must say yes; silence means no."""
        return (
            self.status.get("control") is True
            and self.configs.get(node, {}).get("controllable") is True
        )

    def node_available(self, node: int) -> bool:
        """Whether the values of a node are current and it can be reached."""
        return self.available and self.has_node(node) and self.online.get(node) is True

    def value(self, node: int, channel: int, prop: str) -> Any:
        """Return one value, or None when it is unknown."""
        entry = self.states.get((node, channel), {}).get(prop)
        return entry.get("value") if isinstance(entry, dict) else None

    def source(self, node: int, channel: int, prop: str) -> str | None:
        """Return where a value came from: rep, poll or old."""
        entry = self.states.get((node, channel), {}).get(prop)
        return entry.get("source") if isinstance(entry, dict) else None

    def _main_keys(self, node: int) -> set[ZwaveEntityKey]:
        kind = self.kind(node)
        if kind is None or kind == "other":
            return set()
        if kind == "sensor" and self.configs[node].get("zone") not in (0, None):
            # The alarm zone already has an entity for this contact.
            return set()
        channels = self.channels(node)
        if kind in ZWAVE_RELAY_KINDS and channels >= 2:
            return {
                ZwaveEntityKey(node, kind, channel)
                for channel in range(1, channels + 1)
            }
        return {ZwaveEntityKey(node, kind)}

    def has_entity(self, key: ZwaveEntityKey) -> bool:
        """Whether the current config still describes this entity."""
        if not self.has_node(key.node) or self.kind(key.node) != key.kind:
            return False
        return key.role != key.kind or key in self._main_keys(key.node)

    def has_battery(self, node: int) -> bool:
        """Whether the device has reported a battery, known or not."""
        return "bat" in self.states.get((node, 0), {})

    def sleeps(self, node: int) -> bool:
        """Whether a device only listens when it wakes up by itself."""
        return self.kind(node) == "sensor" and self.has_battery(node)

    def undecided_keys(self) -> set[ZwaveEntityKey]:
        """Return contacts of which the panel does not know the zone yet.

        They are neither created nor removed; one that exists stays in use.
        """
        return {
            ZwaveEntityKey(node, "sensor")
            for node, config in self.configs.items()
            if self.supported
            and self.has_node(node)
            and self.kind(node) == "sensor"
            and config.get("zone") is None
        }

    def entity_keys(self) -> set[ZwaveEntityKey]:
        """Return every entity the devices need right now."""
        keys: set[ZwaveEntityKey] = set()
        if not self.supported:
            return keys
        for node in self.configs:
            if not self.has_node(node):
                continue
            keys |= self._main_keys(node)
            if self.has_battery(node):
                keys.add(ZwaveEntityKey(node, self.kind(node) or "other", 0, True))
        return keys - self.undecided_keys()

    def ping_keys(self) -> set[ZwaveEntityKey]:
        """Return the button and the result of each device that can be pinged.

        A sensor has to wait for its first values: until then nobody knows
        whether it runs on a battery.
        """
        return {
            ZwaveEntityKey(node, self.kind(node) or "other", **{role: True})
            for node in self.configs
            for role in ("ping", "last_ping")
            if self.supported
            and self.has_node(node)
            and not self.sleeps(node)
            and (self.kind(node) != "sensor" or (node, 0) in self.states)
        }

    def is_device_gone(self, node: int, kind: str) -> bool:
        """Whether a complete list shows that this device no longer exists.

        A node whose config has not arrived yet is not gone.
        """
        if not self.available or (nodes := self.nodes) is None:
            return False
        if node not in nodes:
            return True
        return node in self.configs and self.kind(node) != kind

    def is_entity_gone(self, key: ZwaveEntityKey) -> bool:
        """Whether an entity must be removed, rather than be unavailable.

        Apart from its device, that is the whole-device entity of what turned
        out to be a multi-relay device, a contact now linked to a zone, and the
        ping of a sensor that turned out to have a battery. A relay that is
        missing may come back: a device the panel has not fully
        read counts as one channel.
        """
        if self.is_device_gone(key.node, key.kind):
            return True
        if not self.available or key.node not in self.configs or key.battery:
            return False
        if key.ping or key.last_ping:
            return self.sleeps(key.node)
        return key.channel == 0 and key not in self._main_keys(key.node)

    def apply_message(self, suffix: str, payload: str) -> bool:
        """Apply one message below `zwave/`; return whether anything changed."""
        if suffix == "zwave/status":
            value = _json_object(payload) if payload else {}
            if value is None or value == self.status:
                return False
            self.status = value
            if self.available and (nodes := self.nodes) is not None:
                # A new device may get the number of a removed one.
                for node in set(self.pings) - set(nodes):
                    del self.pings[node]
            return True

        if suffix == "zwave/ping_status":
            return self._apply_ping(payload)

        if match := _ZWAVE_CHANNEL_TOPIC.fullmatch(suffix):
            return self._apply_state((int(match[1]), int(match[2])), payload)

        match = _ZWAVE_NODE_TOPIC.fullmatch(suffix)
        if match is None:
            return False
        node = int(match[1])
        if match[2] == "state":
            return self._apply_state((node, 0), payload)

        if match[2] == "availability":
            if not payload:
                return self.online.pop(node, None) is not None
            online = payload.strip().lower() == "online"
            if online == self.online.get(node):
                return False
            self.online[node] = online
            return True

        if not payload:
            return self.configs.pop(node, None) is not None
        config = _json_object(payload)
        if config is None or config == self.configs.get(node):
            return False
        old_kind = self.kind(node)
        self.configs[node] = config
        if old_kind not in (None, self.kind(node)):
            self.pings.pop(node, None)
        return True

    def _apply_ping(self, payload: str) -> bool:
        """Keep how the last ping of a device ended, whoever sent it.

        The topic is retained, so this also catches up after an absence. A
        ping refused with `busy` is skipped: another one is running or has
        just ended, and that one says something about the device.
        """
        message = _json_object(payload) if payload else None
        if message is None:
            return False
        node, status = message.get("node"), message.get("status")
        reason = message.get("reason")
        if not isinstance(reason, str):
            reason = ""
        if (
            _number(node) is None
            or node <= 0
            or not isinstance(status, str)
            or status not in ZWAVE_PING_RESULTS
            or (status == "failed" and reason == "busy")
        ):
            return False
        result = (ZWAVE_PING_RESULTS[status], reason)
        if result == self.pings.get(node):
            return False
        self.pings[node] = result
        return True

    def _apply_state(self, key: tuple[int, int], payload: str) -> bool:
        if not payload:
            return self.states.pop(key, None) is not None
        message = _json_object(payload)
        values = message.get("values") if message is not None else None
        if not isinstance(values, dict) or values == self.states.get(key):
            return False
        self.states[key] = values
        return True


@dataclass(slots=True)
class Gc2Snapshot:
    """Latest retained and live data received below one bridge topic."""

    available: bool = False
    manifest: dict[str, Any] = field(default_factory=dict)
    panel_state: str = "unknown"
    panel: dict[str, Any] = field(default_factory=dict)
    battery: dict[str, Any] = field(default_factory=dict)
    firmware: dict[str, Any] = field(default_factory=dict)
    diagnostics: dict[str, Any] = field(default_factory=dict)
    command_status: dict[str, Any] = field(default_factory=dict)
    security: dict[str, Any] = field(default_factory=dict)
    trouble_summary: dict[str, Any] = field(default_factory=dict)
    troubles: dict[int, dict[str, Any]] = field(default_factory=dict)
    alarm_memory: dict[str, Any] = field(default_factory=dict)
    baud: str | None = None
    sounder_volume: int | None = None
    zones: dict[int, dict[str, Any]] = field(default_factory=dict)
    users: dict[int, dict[str, Any]] = field(default_factory=dict)
    zwave: ZwaveSnapshot = field(default_factory=ZwaveSnapshot)

    def apply_message(self, root_topic: str, topic: str, payload: str) -> bool:
        """Apply one MQTT message; return whether modeled state changed."""
        prefix = root_topic.rstrip("/") + "/"
        if not topic.startswith(prefix):
            return False
        suffix = topic[len(prefix) :]

        if suffix.startswith("zwave/"):
            return self.zwave.apply_message(suffix, payload)

        if suffix == "availability":
            value = payload.strip().lower() == "online"
            if value == self.available:
                return False
            self.available = value
            return True

        if suffix == "panel/state":
            value = payload.strip().lower() or "unknown"
            if value == self.panel_state:
                return False
            self.panel_state = value
            return True

        if suffix == "uart/baud":
            value = payload.strip() or None
            if value == self.baud:
                return False
            self.baud = value
            return True

        if suffix == "panel/sounder_volume":
            if not payload.strip():
                if self.sounder_volume is None:
                    return False
                self.sounder_volume = None
                return True
            try:
                value = int(payload.strip())
            except (TypeError, ValueError):
                return False
            if not 0 <= value <= 100 or value == self.sounder_volume:
                return False
            self.sounder_volume = value
            return True

        object_targets = {
            "manifest": "manifest",
            "panel/status": "panel",
            "panel/battery": "battery",
            "panel/firmware": "firmware",
            "panel/command_status": "command_status",
            "panel/security": "security",
            "panel/trouble": "trouble_summary",
            "panel/alarm_memory": "alarm_memory",
            "diagnostic": "diagnostics",
        }
        if target := object_targets.get(suffix):
            value = _json_object(payload)
            if value is None or value == getattr(self, target):
                return False
            setattr(self, target, value)
            if target == "manifest":
                capabilities = value.get("capabilities")
                self.zwave.supported = (
                    isinstance(capabilities, dict)
                    and capabilities.get("zwave") is True
                )
            return True

        if match := _TROUBLE_TOPIC.fullmatch(suffix):
            slot = int(match.group(1))
            if not payload:
                return self.troubles.pop(slot, None) is not None
            value = _json_object(payload)
            if value is None:
                return False
            value["slot"] = slot
            if value == self.troubles.get(slot):
                return False
            self.troubles[slot] = value
            return True

        if match := _ZONE_TOPIC.fullmatch(suffix):
            number = int(match.group(1))
            if not payload:
                return self.zones.pop(number, None) is not None
            value = _json_object(payload)
            if value is None:
                return False
            value["number"] = number
            if value == self.zones.get(number):
                return False
            self.zones[number] = value
            return True

        if match := _USER_TOPIC.fullmatch(suffix):
            user_id = int(match.group(1))
            if not payload:
                return self.users.pop(user_id, None) is not None
            value = _json_object(payload)
            if value is None:
                return False
            # Firmware before 0.10.1 published a zone poll as a user action.
            if value.get("origin") == "panel" and "bypass_zone_" in str(
                value.get("last_action", "")
            ):
                return False
            value["id"] = user_id
            if value == self.users.get(user_id):
                return False
            self.users[user_id] = value
            return True

        return False
