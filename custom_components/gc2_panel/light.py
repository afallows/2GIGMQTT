"""Z-Wave dimmers behind the physical GC2 panel."""

from __future__ import annotations

import math
from time import monotonic
from typing import Any

from homeassistant.components.light import ATTR_BRIGHTNESS, ColorMode, LightEntity
from homeassistant.core import HomeAssistant, callback
from homeassistant.helpers.entity_platform import AddConfigEntryEntitiesCallback
from homeassistant.helpers.restore_state import ExtraStoredData, RestoreEntity

from . import Gc2ConfigEntry
from .models import zwave_brightness_to_level, zwave_level_to_brightness
from .zwave import Gc2ZwaveControlEntity, async_add_zwave_entities

_FULL_LEVEL = 99
# A dimmer may report the steps of its fade after it is switched off.
_FADE_SECONDS = 10


async def async_setup_entry(
    hass: HomeAssistant,
    entry: Gc2ConfigEntry,
    async_add_entities: AddConfigEntryEntitiesCallback,
) -> None:
    """Create one light per Z-Wave dimmer."""
    async_add_zwave_entities(entry, async_add_entities, {"dimmer": Gc2ZwaveLight})


class _LastLevel(ExtraStoredData):
    """The level a light returns to, kept over restarts."""

    def __init__(self, level: int | None) -> None:
        self.level = level

    def as_dict(self) -> dict[str, Any]:
        return {"last_level": self.level}


class Gc2ZwaveLight(Gc2ZwaveControlEntity, LightEntity, RestoreEntity):
    """A Z-Wave dimmer, or one channel of a multi-channel one."""

    _main_property = "level"
    _attr_color_mode = ColorMode.BRIGHTNESS
    _attr_supported_color_modes = {ColorMode.BRIGHTNESS}

    def __init__(self, coordinator, key) -> None:
        super().__init__(coordinator, key)
        self._last_level: int | None = None
        # Reports before this moment belong to a fade-down; 0 when there is none.
        self._fading_until = 0.0
        self._remember_level()

    async def async_added_to_hass(self) -> None:
        """Recall the last level the light was on at."""
        await super().async_added_to_hass()
        stored = await self.async_get_last_extra_data()
        if self._last_level is None and stored is not None:
            level = stored.as_dict().get("last_level")
            if isinstance(level, int) and 1 <= level <= _FULL_LEVEL:
                self._last_level = level

    @property
    def extra_restore_state_data(self) -> ExtraStoredData:
        return _LastLevel(self._last_level)

    @callback
    def _handle_coordinator_update(self) -> None:
        self._remember_level()
        super()._handle_coordinator_update()

    def _remember_level(self) -> None:
        if self.brightness and monotonic() >= self._fading_until:
            self._last_level = zwave_brightness_to_level(self.brightness)

    @property
    def brightness(self) -> int | None:
        return zwave_level_to_brightness(self._value("level"))

    @property
    def is_on(self) -> bool | None:
        brightness = self.brightness
        return None if brightness is None else brightness > 0

    async def async_turn_on(self, **kwargs: Any) -> None:
        """Set the brightness; without one, return to the last level."""
        if ATTR_BRIGHTNESS in kwargs:
            level = zwave_brightness_to_level(kwargs[ATTR_BRIGHTNESS])
        else:
            level = self._last_level or _FULL_LEVEL
        await self._set_level(level)

    async def async_turn_off(self, **kwargs: Any) -> None:
        await self._set_level(0)

    async def _set_level(self, level: int) -> None:
        """Send a level; the steps of a fade to 0 are not worth remembering.

        The command can wait in the bridge first, so the fade is over some
        time after the command ended, not after it was sent.
        """
        self._fading_until = 0.0 if level else math.inf
        try:
            await self._command("level", level)
        finally:
            # Switching on meanwhile ends the fade.
            if not level and self._fading_until:
                self._fading_until = monotonic() + _FADE_SECONDS
