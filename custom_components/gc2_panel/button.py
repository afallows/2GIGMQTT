"""Buttons that ask one Z-Wave device of the GC2 panel for its state."""

from __future__ import annotations

import json

from homeassistant.components.button import ButtonEntity
from homeassistant.const import EntityCategory
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity_platform import AddConfigEntryEntitiesCallback

from . import Gc2ConfigEntry
from .coordinator import zwave_error
from .zwave import Gc2ZwaveEntity, async_add_zwave_entities


async def async_setup_entry(
    hass: HomeAssistant,
    entry: Gc2ConfigEntry,
    async_add_entities: AddConfigEntryEntitiesCallback,
) -> None:
    """Create one ping button per Z-Wave device that is always listening."""
    async_add_zwave_entities(entry, async_add_entities, {"ping": Gc2ZwavePing})


class Gc2ZwavePing(Gc2ZwaveEntity, ButtonEntity):
    """Ask a device for its state, to bring back one marked as failed.

    There is no answer of its own: a device that reacts shows up in its other
    entities. It is only sent when pressed, because it uses up lock batteries.
    """

    _attr_entity_category = EntityCategory.DIAGNOSTIC
    _attr_icon = "mdi:radar"
    _attr_translation_key = "zwave_ping"

    @property
    def available(self) -> bool:
        """Stay usable while the device is offline: that is what it is for."""
        return (
            self.coordinator.mqtt_available
            and self.coordinator.data.available
            and self.zwave.available
            and self.zwave.status.get("control") is True
            and self.zwave.has_entity(self.key)
        )

    async def async_press(self) -> None:
        """Send one ping and leave it at that."""
        if not self.available:
            raise zwave_error("zwave_unavailable", self.zwave.name(self.key.node))
        await self.coordinator.async_publish(
            "zwave/ping", json.dumps({"node": self.key.node}, separators=(",", ":"))
        )
