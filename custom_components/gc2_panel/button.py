"""Buttons that check whether a Z-Wave device of the GC2 panel answers."""

from __future__ import annotations

from homeassistant.components.button import ButtonEntity
from homeassistant.const import EntityCategory
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity_platform import AddConfigEntryEntitiesCallback

from . import Gc2ConfigEntry
from .coordinator import zwave_error
from .zwave import Gc2ZwavePingEntity, async_add_zwave_entities


async def async_setup_entry(
    hass: HomeAssistant,
    entry: Gc2ConfigEntry,
    async_add_entities: AddConfigEntryEntitiesCallback,
) -> None:
    """Create one ping button per Z-Wave device that is always listening."""
    async_add_zwave_entities(entry, async_add_entities, {"ping": Gc2ZwavePing})


class Gc2ZwavePing(Gc2ZwavePingEntity, ButtonEntity):
    """Check whether a device answers, also to bring back one marked as failed.

    It is only sent when pressed, because it uses up lock batteries.
    """

    _attr_entity_category = EntityCategory.DIAGNOSTIC
    _attr_icon = "mdi:radar"
    _attr_translation_key = "zwave_ping"

    async def async_press(self) -> None:
        """Send one ping and wait for its result."""
        name = self.zwave.name(self.key.node)
        if not self.available:
            raise zwave_error("zwave_unavailable", name)
        await self.coordinator.async_zwave_ping(name, self.key.node)
