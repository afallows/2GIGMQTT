"""Z-Wave thermostats behind the physical GC2 panel."""

from __future__ import annotations

from collections.abc import Callable
import math
from typing import Any

from homeassistant.components.climate import (
    ATTR_HVAC_MODE,
    ATTR_TARGET_TEMP_HIGH,
    ATTR_TARGET_TEMP_LOW,
    DEFAULT_MAX_TEMP,
    DEFAULT_MIN_TEMP,
    PRESET_NONE,
    ClimateEntity,
    ClimateEntityFeature,
    HVACMode,
)
from homeassistant.const import ATTR_TEMPERATURE, PRECISION_TENTHS, UnitOfTemperature
from homeassistant.core import HomeAssistant
from homeassistant.exceptions import ServiceValidationError
from homeassistant.helpers.entity_platform import AddConfigEntryEntitiesCallback
from homeassistant.util.unit_conversion import TemperatureConverter

from . import Gc2ConfigEntry
from .models import zwave_snap_to_step
from .zwave import Gc2ZwaveControlEntity, async_add_zwave_entities

PRESET_AUX = "aux"

# For a thermostat with another unit than Home Assistant: the steps used when
# it does not tell its own, and how far a limit can move when it is shown in
# tenths of the other unit.
_DEFAULT_STEP = {UnitOfTemperature.FAHRENHEIT: 1.0, UnitOfTemperature.CELSIUS: 0.5}
_ROUNDING = {UnitOfTemperature.FAHRENHEIT: 0.19, UnitOfTemperature.CELSIUS: 0.06}

# The panel's `auto` changes over between two setpoints. Home Assistant calls
# that heat_cool; its own `auto` is for schedules. Auxiliary heat is heating
# with the backup source, so it is a preset of the heat mode.
_HVAC_MODES = {
    "off": HVACMode.OFF,
    "heat": HVACMode.HEAT,
    "cool": HVACMode.COOL,
    "auto": HVACMode.HEAT_COOL,
}
_PANEL_MODES = {value: key for key, value in _HVAC_MODES.items()}
_SETPOINTS = {
    "heat": ("heat",),
    "aux": ("heat",),
    "cool": ("cool",),
    "auto": ("heat", "cool"),
}


async def async_setup_entry(
    hass: HomeAssistant,
    entry: Gc2ConfigEntry,
    async_add_entities: AddConfigEntryEntitiesCallback,
) -> None:
    """Create one climate entity per Z-Wave thermostat."""
    async_add_zwave_entities(
        entry, async_add_entities, {"thermostat": Gc2ZwaveThermostat}
    )


class Gc2ZwaveThermostat(Gc2ZwaveControlEntity, ClimateEntity):
    """A thermostat offering exactly what the panel says it supports."""

    _main_property = "mode"
    _attr_translation_key = "zwave_thermostat"
    _attr_precision = PRECISION_TENTHS

    @property
    def _capabilities(self) -> dict[str, Any]:
        value = self.zwave.configs.get(self.key.node, {}).get("capabilities")
        return value if isinstance(value, dict) else {}

    def _choices(self, prop: str) -> list[str]:
        """Return the supported values of a mode, in the panel's order."""
        values = self._capabilities.get(prop)
        if not isinstance(values, list):
            return []
        return [value for value in values if isinstance(value, str)]

    def _limit(self, setpoint: str, limit: str) -> float | None:
        """Return min, max or step; None when the panel does not know it."""
        limits = self._capabilities.get(setpoint)
        value = limits.get(limit) if isinstance(limits, dict) else None
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            return None
        return value

    def _has_setpoint(self, setpoint: str) -> bool:
        return setpoint in self._capabilities or self._number(setpoint) is not None

    def _active_setpoints(self, mode: Any) -> tuple[str, ...]:
        """Return the setpoints a panel mode works with."""
        return tuple(
            setpoint
            for setpoint in _SETPOINTS.get(str(mode), ())
            if self._has_setpoint(setpoint)
        )

    @property
    def _unit(self) -> UnitOfTemperature | None:
        return {
            "F": UnitOfTemperature.FAHRENHEIT,
            "C": UnitOfTemperature.CELSIUS,
        }.get(str(self._value("unit")))

    def _temperature(self, prop: str) -> float | None:
        """Return a temperature, unknown as long as its unit is."""
        return None if self._unit is None else self._number(prop)

    @property
    def native_temperature_unit(self) -> str:
        return self._unit or self.hass.config.units.temperature_unit

    @property
    def supported_features(self) -> ClimateEntityFeature:
        features = ClimateEntityFeature(0)
        modes = self._choices("mode")
        setpoints = [name for name in ("heat", "cool") if self._has_setpoint(name)]
        if setpoints:
            features |= ClimateEntityFeature.TARGET_TEMPERATURE
        if len(setpoints) == 2 and "auto" in modes:
            features |= ClimateEntityFeature.TARGET_TEMPERATURE_RANGE
        if self._choices("fan"):
            features |= ClimateEntityFeature.FAN_MODE
        if "aux" in modes and "heat" in modes:
            features |= ClimateEntityFeature.PRESET_MODE
        if "off" in modes:
            features |= ClimateEntityFeature.TURN_OFF
            if len(modes) > 1:
                features |= ClimateEntityFeature.TURN_ON
        return features

    @property
    def native_current_temperature(self) -> float | None:
        return self._temperature("temp")

    @property
    def hvac_mode(self) -> HVACMode | None:
        mode = self._value("mode")
        return HVACMode.HEAT if mode == "aux" else _HVAC_MODES.get(str(mode))

    @property
    def hvac_modes(self) -> list[HVACMode]:
        modes: list[HVACMode] = []
        for choice in self._choices("mode"):
            mode = HVACMode.HEAT if choice == "aux" else _HVAC_MODES.get(choice)
            if mode is not None and mode not in modes:
                modes.append(mode)
        if not modes and self.hvac_mode is not None:
            modes.append(self.hvac_mode)
        return modes

    @property
    def preset_modes(self) -> list[str] | None:
        modes = self._choices("mode")
        return [PRESET_NONE, PRESET_AUX] if "aux" in modes and "heat" in modes else None

    @property
    def preset_mode(self) -> str | None:
        mode = self._value("mode")
        if mode is None:
            return None
        return PRESET_AUX if mode == "aux" else PRESET_NONE

    @property
    def fan_modes(self) -> list[str] | None:
        return self._choices("fan") or None

    @property
    def fan_mode(self) -> str | None:
        value = self._value("fan")
        return value if isinstance(value, str) else None

    @property
    def native_target_temperature(self) -> float | None:
        """Return the setpoint of the current mode when there is just one."""
        active = self._active_setpoints(self._value("mode"))
        return self._temperature(active[0]) if len(active) == 1 else None

    @property
    def native_target_temperature_low(self) -> float | None:
        active = self._active_setpoints(self._value("mode"))
        return self._temperature("heat") if len(active) == 2 else None

    @property
    def native_target_temperature_high(self) -> float | None:
        active = self._active_setpoints(self._value("mode"))
        return self._temperature("cool") if len(active) == 2 else None

    # Home Assistant before 2026.11 reads these names. Later versions give no
    # deprecation warning when a class has the native ones as well.
    temperature_unit = native_temperature_unit
    current_temperature = native_current_temperature
    target_temperature = native_target_temperature
    target_temperature_low = native_target_temperature_low
    target_temperature_high = native_target_temperature_high

    def _shown_setpoints(self) -> tuple[str, ...]:
        return self._active_setpoints(self._value("mode")) or tuple(
            name for name in ("heat", "cool") if self._has_setpoint(name)
        )

    def _shown_limit(self, limit: str, default: float) -> list[float]:
        """Return the limits of the setpoints in use, with a default for gaps."""
        fallback = TemperatureConverter.convert(
            default, UnitOfTemperature.CELSIUS, self.native_temperature_unit
        )
        if self._unit is None:
            return [fallback]
        limits = [self._limit(name, limit) for name in self._shown_setpoints()]
        return [fallback if value is None else value for value in limits] or [fallback]

    @property
    def _units_differ(self) -> bool:
        return self.native_temperature_unit != self.hass.config.units.temperature_unit

    def _widened(self, limit: float, rounder: Callable[[float], int]) -> float:
        """Move a limit outwards to the next tenth of Home Assistant's unit.

        Home Assistant shows the limit in tenths and then checks the chosen
        value against the exact one, which would refuse the limit itself.
        """
        if not self._units_differ:
            return limit
        shown = self.hass.config.units.temperature_unit
        tenths = TemperatureConverter.convert(limit, self.native_temperature_unit, shown) * 10
        # Without the first rounding, 410.00000001 tenths would become 411.
        widened = rounder(round(tenths, 6)) / 10
        margin = 0.001 if rounder is math.ceil else -0.001
        return (
            TemperatureConverter.convert(widened, shown, self.native_temperature_unit) + margin
        )

    @property
    def min_temp(self) -> float:
        limit = min(self._shown_limit("min", DEFAULT_MIN_TEMP))
        return self._widened(limit, math.floor)

    @property
    def max_temp(self) -> float:
        limit = max(self._shown_limit("max", DEFAULT_MAX_TEMP))
        return self._widened(limit, math.ceil)

    @property
    def target_temperature_step(self) -> float | None:
        steps = [self._limit(name, "step") for name in self._shown_setpoints()]
        known = [step for step in steps if step is not None and step > 0]
        return min(known) if known else None

    async def async_set_hvac_mode(self, hvac_mode: HVACMode) -> None:
        mode = _PANEL_MODES.get(hvac_mode)
        if mode == "heat" and "heat" not in self._choices("mode"):
            mode = "aux"
        await self._set_mode(mode)

    async def async_set_preset_mode(self, preset_mode: str) -> None:
        """Switch between normal and auxiliary heat."""
        if preset_mode == PRESET_AUX:
            await self._set_mode("aux")
        elif self._value("mode") == "aux":
            await self._set_mode("heat")

    async def _set_mode(self, mode: str | None) -> None:
        self._require_control()
        if mode is None or mode not in self._choices("mode"):
            raise ServiceValidationError(
                f"{self._label} does not support this mode."
            )
        await self._command("mode", mode)

    async def async_set_fan_mode(self, fan_mode: str) -> None:
        await self._command("fan", fan_mode)

    async def async_set_temperature(self, **kwargs: Any) -> None:
        """Change the mode if asked, then the setpoint or setpoints."""
        self._require_control()
        mode = self._value("mode")
        new_mode = kwargs.get(ATTR_HVAC_MODE)
        if new_mode is not None and new_mode != self.hvac_mode:
            mode = _PANEL_MODES.get(new_mode)
            if mode == "heat" and "heat" not in self._choices("mode"):
                mode = "aux"
        # Check everything before the first command, so that a bad value does
        # not leave the thermostat half changed.
        setpoints = self._requested_setpoints(mode, kwargs)
        if mode != self._value("mode"):
            await self._set_mode(mode)
        for prop, value in setpoints:
            await self._command(prop, value)

    def _requested_setpoints(
        self, mode: Any, kwargs: dict[str, Any]
    ) -> list[tuple[str, float]]:
        """Return the checked setpoints to send, in a safe order."""
        active = self._active_setpoints(mode)
        if self._unit is None:
            raise ServiceValidationError(
                f"{self._label}: the thermostat's temperature unit is not known yet."
            )
        if kwargs.get(ATTR_TEMPERATURE) is not None:
            if len(active) != 1:
                raise ServiceValidationError(
                    f"{self._label}: this mode has "
                    + ("two setpoints; give a low and a high temperature."
                       if active else
                       "no setpoint; choose heating or cooling first.")
                )
            return [(active[0], self._checked(active[0], kwargs[ATTR_TEMPERATURE]))]

        if len(active) != 2:
            raise ServiceValidationError(
                f"{self._label}: a low and a high temperature need the automatic mode."
            )
        low = self._checked("heat", kwargs[ATTR_TARGET_TEMP_LOW])
        high = self._checked("cool", kwargs[ATTR_TARGET_TEMP_HIGH])
        # Move the setpoint that makes room first: a thermostat refuses to
        # heat above the temperature it cools to.
        cool = self._number("cool")
        if cool is not None and high > cool:
            return [("cool", high), ("heat", low)]
        return [("heat", low), ("cool", high)]

    def _checked(self, setpoint: str, value: float) -> float:
        low = self._limit(setpoint, "min")
        high = self._limit(setpoint, "max")
        step = self._limit(setpoint, "step")
        if self._units_differ:
            unit = self.native_temperature_unit
            # A limit that was chosen comes back slightly beside itself.
            for limit in (low, high):
                if limit is not None and abs(value - limit) <= _ROUNDING[unit]:
                    return limit
            step = step or _DEFAULT_STEP[unit]
        fitted = zwave_snap_to_step(value, low, high, step)
        if fitted is None:
            raise ServiceValidationError(
                f"{self._label}: {value:.1f} is outside the {setpoint} range of "
                f"{'?' if low is None else low} to {'?' if high is None else high}."
            )
        return fitted
