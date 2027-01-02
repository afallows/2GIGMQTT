"""Tests for commands and states while the MQTT broker is away.

They need `pytest-homeassistant-custom-component` and are skipped without it.
"""

from datetime import timedelta
import json

import pytest

pytest.importorskip("pytest_homeassistant_custom_component")

from homeassistant.components import mqtt
from homeassistant.const import ATTR_ENTITY_ID
from homeassistant.exceptions import HomeAssistantError
from homeassistant.helpers import frame
from homeassistant.helpers.dispatcher import async_dispatcher_send
from homeassistant.util import dt as dt_util
from pytest_homeassistant_custom_component.common import (
    MockConfigEntry,
    async_fire_mqtt_message,
    async_fire_time_changed,
)

from custom_components.gc2_panel.const import DOMAIN

ROOT = "2gig/gc2/gc2_bridge_aabbccddeeff"
ALARM = "alarm_control_panel.gc2_security_system"
VOLUME = "number.gc2_chime_and_announcement_volume"

COMMANDS = (
    ("alarm_control_panel", "alarm_arm_home", ALARM, {}, "panel/set"),
    ("alarm_control_panel", "alarm_arm_away", ALARM, {}, "panel/set"),
    ("alarm_control_panel", "alarm_disarm", ALARM, {}, "panel/set"),
    ("switch", "turn_on", "switch.gc2_patio_door_bypass", {}, "panel/bypass/set"),
    ("switch", "turn_off", "switch.gc2_patio_door_bypass", {}, "panel/bypass/set"),
    ("number", "set_value", VOLUME, {"value": 40}, "panel/sounder_volume/set"),
    ("select", "select_option", "select.gc2_chime_and_announcement_volume_preset",
     {"option": "25%"}, "panel/sounder_volume/set"),
    ("select", "select_option", "select.gc2_patio_door_chime",
     {"option": "Voice"}, "panel/zone_chime/set"),
)


@pytest.fixture
async def panel(hass, mqtt_mock, enable_custom_integrations, monkeypatch):
    """A running integration with an armed panel and one zone."""
    # The test framework takes this repository for a part of Home Assistant
    # and would turn its hints to core developers into errors.
    monkeypatch.setattr(frame, "report_usage", lambda *args, **kwargs: None)
    entry = MockConfigEntry(
        domain=DOMAIN,
        title="GC2",
        data={"root_topic": ROOT, "device_id": "gc2_bridge_aabbccddeeff"},
    )
    entry.add_to_hass(hass)
    assert await hass.config_entries.async_setup(entry.entry_id)
    for suffix, payload in (
        ("availability", "online"),
        ("panel/state", "armed_away"),
        ("panel/sounder_volume", "50"),
        ("zone/02/state", json.dumps({"state": "OFF", "name": "Patio Door"})),
    ):
        async_fire_mqtt_message(hass, f"{ROOT}/{suffix}", payload)
    await hass.async_block_till_done()
    mqtt_mock.async_publish.reset_mock()
    return entry


async def connection(hass, mqtt_mock, connected: bool) -> None:
    """Lose or regain the broker, as Home Assistant's MQTT client reports it."""
    mqtt_mock.connected = connected
    async_dispatcher_send(hass, mqtt.MQTT_CONNECTION_STATE, connected)
    await hass.async_block_till_done()


async def wait(hass, seconds: float) -> None:
    async_fire_time_changed(hass, dt_util.utcnow() + timedelta(seconds=seconds))
    await hass.async_block_till_done()


@pytest.mark.parametrize(("domain", "service", "entity_id", "data", "topic"), COMMANDS)
async def test_commands_are_never_kept_for_later(
    hass, mqtt_mock, panel, domain, service, entity_id, data, topic
) -> None:
    async def call() -> None:
        await hass.services.async_call(
            domain, service, {ATTR_ENTITY_ID: entity_id, **data}, blocking=True
        )

    await call()
    [sent] = mqtt_mock.async_publish.call_args_list
    assert sent.args[0] == f"{ROOT}/{topic}"
    assert sent.args[2:4] == (0, False)

    mqtt_mock.async_publish.reset_mock()
    await connection(hass, mqtt_mock, False)
    with pytest.raises(HomeAssistantError, match="nothing was sent"):
        await call()
    assert mqtt_mock.async_publish.call_count == 0
    await connection(hass, mqtt_mock, True)
    assert mqtt_mock.async_publish.call_count == 0


async def test_old_states_do_not_look_current(hass, mqtt_mock, panel) -> None:
    await connection(hass, mqtt_mock, False)
    await wait(hass, 31)
    for entity_id in (ALARM, VOLUME, "binary_sensor.gc2_patio_door"):
        assert hass.states.get(entity_id).state == "unavailable"
    changes = []
    hass.bus.async_listen("state_changed", changes.append)
    await connection(hass, mqtt_mock, True)
    # Disarmed meanwhile: the old state must not flash up first.
    async_fire_mqtt_message(hass, f"{ROOT}/panel/state", "disarmed")
    await hass.async_block_till_done()
    await wait(hass, 4)
    assert [
        change.data["new_state"].state
        for change in changes
        if change.data["entity_id"] == ALARM
    ] == ["disarmed"]
    assert hass.states.get("binary_sensor.gc2_patio_door").state == "off"


async def test_short_interruptions_change_no_state(hass, mqtt_mock, panel) -> None:
    changes = []
    hass.bus.async_listen("state_changed", changes.append)
    await connection(hass, mqtt_mock, False)
    await wait(hass, 20)
    await connection(hass, mqtt_mock, True)
    await wait(hass, 60)
    assert changes == []
    assert hass.states.get(ALARM).state == "armed_away"


async def test_unload_while_the_broker_is_away(hass, mqtt_mock, panel) -> None:
    coordinator = panel.runtime_data
    await connection(hass, mqtt_mock, False)
    assert await hass.config_entries.async_unload(panel.entry_id)
    await wait(hass, 31)
    assert coordinator.mqtt_available is True
