"""Z-Wave devices of the panel: shared entity behavior and registry upkeep."""

from __future__ import annotations

from collections.abc import Callable
from typing import Any

from homeassistant.config_entries import ConfigEntry
from homeassistant.const import Platform
from homeassistant.core import HomeAssistant, callback
from homeassistant.helpers import device_registry as dr, entity_registry as er
from homeassistant.helpers.device_registry import DeviceInfo
from homeassistant.helpers.entity import Entity
from homeassistant.helpers.entity_platform import AddConfigEntryEntitiesCallback

from .const import DOMAIN
from .coordinator import Gc2Coordinator, zwave_error
from .entity import Gc2Entity
from .models import (
    ZWAVE_RELAY_KINDS,
    ZwaveEntityKey,
    ZwaveSnapshot,
    parse_zwave_device_identifier,
    parse_zwave_unique_id,
    zwave_device_identifier,
)


@callback
def async_add_zwave_entities(
    entry: ConfigEntry[Gc2Coordinator],
    async_add_entities: AddConfigEntryEntitiesCallback,
    factories: dict[str, Callable[[Gc2Coordinator, ZwaveEntityKey], Entity]],
) -> None:
    """Add a platform's Z-Wave entities, now and whenever one appears.

    `factories` maps a device kind to its main entity, and `battery`, `ping`
    and `last_ping` to those entities of every kind.
    """
    coordinator = entry.runtime_data

    @callback
    def add_new() -> None:
        new: list[Entity] = []
        zwave = coordinator.data.zwave
        # After a restart, bring back a contact that was created earlier even
        # if the panel does not know its zone yet.
        registry = er.async_get(coordinator.hass)
        existing = {
            key
            for key in zwave.undecided_keys()
            if registry.async_get_entity_id(
                Platform.BINARY_SENSOR, DOMAIN, key.unique_id(coordinator.device_id)
            )
        }
        for key in sorted(
            zwave.entity_keys() | zwave.ping_keys() | existing,
            key=lambda item: (item.node, item.channel),
        ):
            factory = factories.get(key.role)
            unique_id = key.unique_id(coordinator.device_id)
            if (
                factory is None
                or unique_id in coordinator.zwave_entities
                or _is_shrunken_relay_device(registry, entry, key)
                or _has_lost_its_battery_value(registry, coordinator, key)
            ):
                continue
            coordinator.zwave_entities.add(unique_id)
            new.append(factory(coordinator, key))
        if new:
            # The nodes link to the bridge's device, so it has to exist.
            coordinator.bridge_device_id = (
                dr.async_get(coordinator.hass)
                .async_get_or_create(
                    config_entry_id=entry.entry_id,
                    identifiers={(DOMAIN, coordinator.device_id)},
                )
                .id
            )
            async_add_entities(new)

    add_new()
    entry.async_on_unload(coordinator.async_add_listener(add_new))


def _is_shrunken_relay_device(
    registry: er.EntityRegistry,
    entry: ConfigEntry[Gc2Coordinator],
    key: ZwaveEntityKey,
) -> bool:
    """Whether a one-channel device is known to have relays.

    The panel reports one channel until it has read the device completely, so
    a whole-device entity would only be there for a moment.
    """
    if key.role != key.kind or key.channel or key.kind not in ZWAVE_RELAY_KINDS:
        return False
    bridge_id = entry.runtime_data.device_id
    return any(
        (known := parse_zwave_unique_id(bridge_id, entity.unique_id)) is not None
        and (known.node, known.kind) == (key.node, key.kind)
        and known.channel > 0
        for entity in er.async_entries_for_config_entry(registry, entry.entry_id)
    )


def _has_lost_its_battery_value(
    registry: er.EntityRegistry, coordinator: Gc2Coordinator, key: ZwaveEntityKey
) -> bool:
    """Whether a sensor to ping is known to have a battery after all."""
    if not (key.ping or key.last_ping) or key.kind != "sensor":
        return False
    battery = ZwaveEntityKey(key.node, key.kind, battery=True)
    return (
        registry.async_get_entity_id(
            Platform.SENSOR, DOMAIN, battery.unique_id(coordinator.device_id)
        )
        is not None
    )


@callback
def async_track_zwave_registry(
    hass: HomeAssistant, entry: ConfigEntry[Gc2Coordinator]
) -> None:
    """Remove and rename Z-Wave devices as the panel's list changes.

    Call before the platforms are set up: its listener has to run first, so
    that a removed entity can be created again from the same message.
    """
    coordinator = entry.runtime_data
    seen: Any = None

    @callback
    def update() -> None:
        nonlocal seen
        zwave = coordinator.data.zwave
        # Zone and state messages are frequent; the device list is not.
        current = (
            coordinator.data.available,
            zwave.supported,
            zwave.status,
            dict(zwave.configs),
            {node for node in zwave.configs if zwave.sleeps(node)},
        )
        if current == seen:
            return
        seen = current
        _rename_devices(hass, entry, zwave)
        # An offline bridge's last words are no reason to remove anything.
        if coordinator.data.available and zwave.available:
            _remove_gone(hass, entry, zwave)

    update()
    entry.async_on_unload(coordinator.async_add_listener(update))


def _zwave_devices(
    hass: HomeAssistant, entry: ConfigEntry[Gc2Coordinator]
) -> list[tuple[dr.DeviceEntry, int, str]]:
    """Return this bridge's Z-Wave devices with their node and kind."""
    bridge_id = entry.runtime_data.device_id
    return [
        (device, *parsed)
        for device in dr.async_entries_for_config_entry(
            dr.async_get(hass), entry.entry_id
        )
        for identifier in device.identifiers
        if identifier[0] == DOMAIN
        and (parsed := parse_zwave_device_identifier(bridge_id, identifier[1]))
    ]


def _rename_devices(
    hass: HomeAssistant, entry: ConfigEntry[Gc2Coordinator], zwave: ZwaveSnapshot
) -> None:
    """Follow names changed on the panel; a name set by the user still wins."""
    for device, node, kind in _zwave_devices(hass, entry):
        if (
            zwave.has_node(node)
            and zwave.kind(node) == kind
            and device.name != zwave.name(node)
        ):
            dr.async_get(hass).async_update_device(device.id, name=zwave.name(node))


def _remove_gone(
    hass: HomeAssistant, entry: ConfigEntry[Gc2Coordinator], zwave: ZwaveSnapshot
) -> None:
    """Remove what a complete device list shows to be gone."""
    coordinator = entry.runtime_data
    entities = er.async_get(hass)
    emptied: set[str | None] = set()
    for entity in er.async_entries_for_config_entry(entities, entry.entry_id):
        key = parse_zwave_unique_id(coordinator.device_id, entity.unique_id)
        if key is None or not zwave.is_entity_gone(key):
            continue
        entities.async_remove(entity.entity_id)
        coordinator.zwave_entities.discard(entity.unique_id)
        emptied.add(entity.device_id)

    for device, node, kind in _zwave_devices(hass, entry):
        if zwave.is_device_gone(node, kind) or (
            device.id in emptied
            and not er.async_entries_for_device(
                entities, device.id, include_disabled_entities=True
            )
        ):
            dr.async_get(hass).async_remove_device(device.id)


class Gc2ZwaveEntity(Gc2Entity):
    """One function of a Z-Wave device behind the panel."""

    def __init__(self, coordinator: Gc2Coordinator, key: ZwaveEntityKey) -> None:
        super().__init__(coordinator)
        self.key = key
        self._attr_unique_id = key.unique_id(coordinator.device_id)
        # The main entity carries the device's own name; relays are numbered.
        # The names of the ping entities come from the translations.
        if not (key.ping or key.last_ping):
            self._attr_name = str(key.channel) if key.channel else None

    async def async_added_to_hass(self) -> None:
        """Show the device as reached through the bridge.

        `via_device` in the device info ends with Home Assistant 2027.8, and
        its replacement is unknown to older versions. This works in both.
        """
        await super().async_added_to_hass()
        device = self.device_entry
        bridge_id = self.coordinator.bridge_device_id
        if device is not None and bridge_id not in (None, device.via_device_id):
            dr.async_get(self.hass).async_update_device(
                device.id, via_device_id=bridge_id
            )

    @property
    def zwave(self) -> ZwaveSnapshot:
        return self.coordinator.data.zwave

    @property
    def available(self) -> bool:
        return (
            super().available
            and self.zwave.node_available(self.key.node)
            and self.zwave.has_entity(self.key)
        )

    @property
    def device_info(self) -> DeviceInfo:
        """Give each node its own device."""
        return DeviceInfo(
            identifiers={
                (
                    DOMAIN,
                    zwave_device_identifier(
                        self.coordinator.device_id, self.key.node, self.key.kind
                    ),
                )
            },
            name=self.zwave.name(self.key.node),
            model=f"Z-Wave {self.key.kind}",
        )

    def _value(self, prop: str) -> Any:
        """Return a reported value, or None when it is unknown."""
        return self.zwave.value(self.key.node, self.key.channel, prop)

    def _flag(self, prop: str) -> bool | None:
        """Return an on/off value; anything but true or false is unknown."""
        value = self._value(prop)
        return value if isinstance(value, bool) else None

    def _number(self, prop: str) -> float | None:
        """Return a number, or None when it is unknown."""
        value = self._value(prop)
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            return None
        return value


class Gc2ZwavePingEntity(Gc2ZwaveEntity):
    """Part of pinging a device; usable while it is offline, which is the point."""

    @property
    def available(self) -> bool:
        return (
            self.coordinator.mqtt_available
            and self.coordinator.data.available
            and self.zwave.available
            and self.zwave.status.get("control") is True
            and self.zwave.has_entity(self.key)
        )


class Gc2ZwaveControlEntity(Gc2ZwaveEntity):
    """A Z-Wave function that can be operated when the panel allows it."""

    _main_property: str

    @property
    def extra_state_attributes(self) -> dict[str, Any]:
        """Show whether control works and how fresh the value is."""
        return {
            "node": self.key.node,
            "controllable": self.zwave.controllable(self.key.node),
            "source": self.zwave.source(
                self.key.node, self.key.channel, self._main_property
            ),
        }

    @property
    def _label(self) -> str:
        name = self.zwave.name(self.key.node)
        return f"{name} {self.key.channel}" if self.key.channel else name

    def _require_control(self) -> None:
        """Refuse clearly instead of sending what the panel cannot do."""
        if not self.zwave.controllable(self.key.node):
            raise zwave_error("zwave_not_controllable", self._label)
        if not self.available:
            raise zwave_error("zwave_unavailable", self._label)

    async def _command(self, prop: str, value: Any) -> None:
        """Send one command and wait for its end; the state is never assumed."""
        self._require_control()
        await self.coordinator.async_zwave_command(
            self._label, self.key.node, self.key.channel, prop, value
        )
