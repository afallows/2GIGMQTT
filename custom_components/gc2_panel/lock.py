"""Z-Wave locks behind the physical GC2 panel."""

from __future__ import annotations

from typing import Any

from homeassistant.components.lock import LockEntity
from homeassistant.core import HomeAssistant
from homeassistant.helpers.entity_platform import AddConfigEntryEntitiesCallback

from . import Gc2ConfigEntry
from .zwave import Gc2ZwaveControlEntity, async_add_zwave_entities


async def async_setup_entry(
    hass: HomeAssistant,
    entry: Gc2ConfigEntry,
    async_add_entities: AddConfigEntryEntitiesCallback,
) -> None:
    """Create one lock per Z-Wave lock."""
    async_add_zwave_entities(entry, async_add_entities, {"lock": Gc2ZwaveLock})


class Gc2ZwaveLock(Gc2ZwaveControlEntity, LockEntity):
    """A Z-Wave lock; only its own report decides what is shown."""

    _main_property = "lock"

    @property
    def is_locked(self) -> bool | None:
        """Return None for a jammed or unknown lock, never a guess."""
        return {"locked": True, "unlocked": False}.get(str(self._value("lock")))

    @property
    def is_jammed(self) -> bool:
        return self._value("lock") == "jammed"

    async def async_lock(self, **kwargs: Any) -> None:
        await self._command("lock", "locked")

    async def async_unlock(self, **kwargs: Any) -> None:
        await self._command("lock", "unlocked")
