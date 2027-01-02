"""Tests for the Z-Wave entities inside a real Home Assistant core."""

import asyncio
from datetime import timedelta
import json
import re

import pytest

pytest.importorskip("pytest_homeassistant_custom_component")

from homeassistant.components import mqtt
from homeassistant.const import ATTR_ENTITY_ID
from homeassistant.core import State
from homeassistant.exceptions import HomeAssistantError
from homeassistant.helpers import device_registry as dr, entity_registry as er
from homeassistant.helpers.dispatcher import async_dispatcher_send
from homeassistant.util import dt as dt_util
from homeassistant.util.unit_system import METRIC_SYSTEM, US_CUSTOMARY_SYSTEM
from pytest_homeassistant_custom_component.common import (
    MockConfigEntry,
    async_fire_mqtt_message,
    async_fire_time_changed,
    mock_restore_cache_with_extra_data,
)

from custom_components.gc2_panel import (
    coordinator as coordinator_module,
    light as light_module,
)
from custom_components.gc2_panel.climate import Gc2ZwaveThermostat
from custom_components.gc2_panel.const import DOMAIN

BRIDGE = "gc2_bridge_aabbccddeeff"
ROOT = f"2gig/gc2/{BRIDGE}"
ZWAVE_ID = f"{BRIDGE}_zwave"


@pytest.fixture(autouse=True)
def _custom_integration(enable_custom_integrations) -> None:
    """Allow Home Assistant to load this repository's integration."""


class Bridge:
    """Plays the bridge's side of the MQTT contract."""

    def __init__(self, hass, mqtt_mock) -> None:
        self.hass = hass
        self.mqtt = mqtt_mock
        self.entry = MockConfigEntry(
            domain=DOMAIN,
            title="GC2",
            unique_id=BRIDGE,
            data={"root_topic": ROOT, "device_id": BRIDGE},
        )
        self.entry.add_to_hass(hass)

    async def setup(self) -> None:
        assert await self.hass.config_entries.async_setup(self.entry.entry_id)
        await self.hass.async_block_till_done()
        self.mqtt.async_publish.reset_mock()

    async def reload(self) -> None:
        """Restart the integration; the bridge is online right after."""
        assert await self.hass.config_entries.async_reload(self.entry.entry_id)
        await self.hass.async_block_till_done()
        await self.send("availability", "online")
        await self.send("manifest", MANIFEST)

    async def send(self, suffix: str, payload) -> None:
        if not isinstance(payload, str):
            payload = json.dumps(payload)
        async_fire_mqtt_message(self.hass, f"{ROOT}/{suffix}", payload)
        await self.hass.async_block_till_done()

    async def status(self, nodes, **changes) -> None:
        await self.send(
            "zwave/status",
            {"supported": True, "available": True, "control": True, "nodes": nodes}
            | changes,
        )

    async def config(self, node, kind, **changes) -> None:
        await self.send(
            f"zwave/{node:03d}/config",
            {
                "node": node, "kind": kind, "name": f"Device {node}", "channels": 1,
                "security": "s2a", "zone": 0, "controllable": True,
                "capabilities": {},
            }
            | changes,
        )

    async def values(self, node, channel=0, source="rep", **entries) -> None:
        topic = f"{node:03d}/{channel}" if channel else f"{node:03d}"
        await self.send(
            f"zwave/{topic}/state",
            {"values": {k: {"value": v, "source": source} for k, v in entries.items()}},
        )

    async def device(self, node, kind, config=None, **entries) -> None:
        await self.config(node, kind, **(config or {}))
        await self.values(node, **entries)
        await self.send(f"zwave/{node:03d}/availability", "online")

    def state(self, entity_id) -> str | None:
        state = self.hass.states.get(entity_id)
        return state.state if state else None

    def commands(self) -> list[dict]:
        return [
            json.loads(call.args[1])
            for call in self.mqtt.async_publish.call_args_list
            if call.args[0] == f"{ROOT}/zwave/set"
        ]

    async def call(self, domain, service, entity_id, *results, **data) -> list[dict]:
        """Call a service, ending each command in turn with a result."""
        before = len(self.commands())
        task = self.hass.async_create_task(
            self.hass.services.async_call(
                domain, service, {ATTR_ENTITY_ID: entity_id, **data}, blocking=True
            )
        )
        for number, (status, reason) in enumerate(results, before):
            for _ in range(20):
                if len(self.commands()) > number or task.done():
                    break
                await asyncio.sleep(0)
            assert len(self.commands()) == number + 1
            command = self.commands()[number]
            for step in ("sent", "accepted", status):
                async_fire_mqtt_message(
                    self.hass,
                    f"{ROOT}/zwave/command_status",
                    json.dumps(
                        {k: command[k] for k in ("request_id", "node", "channel", "property")}
                        | {"status": step, "reason": reason if step == status else ""}
                    ),
                )
        await task
        return self.commands()[before:]


DONE = ("done", "")
MANIFEST = {"bridge_firmware": "1.0", "capabilities": {"zwave": True}}


@pytest.fixture
async def bridge(hass, mqtt_mock) -> Bridge:
    """A running integration whose bridge is online."""
    hass.config.units = US_CUSTOMARY_SYSTEM
    instance = Bridge(hass, mqtt_mock)
    await instance.setup()
    await instance.send("availability", "online")
    await instance.send("manifest", MANIFEST)
    return instance


def zwave_entities(hass, *, pings: bool = False) -> set[str]:
    """Return the Z-Wave entities, or only their ping buttons."""
    return {
        entity.unique_id.removeprefix(f"{ZWAVE_ID}_")
        for entity in er.async_get(hass).entities.values()
        if entity.unique_id.startswith(ZWAVE_ID)
        and entity.unique_id.endswith("_ping") == pings
        and not entity.unique_id.endswith("_last_ping")
    }


def zwave_device(hass, node, kind):
    return dr.async_get(hass).async_get_device(
        identifiers={(DOMAIN, f"{ZWAVE_ID}_{node:03d}_{kind}")}
    )


async def test_panel_without_support_is_unchanged(hass, bridge) -> None:
    before = {state.entity_id for state in hass.states.async_all()}
    await bridge.send("zwave/status", {"supported": False, "available": False, "nodes": []})
    assert {state.entity_id for state in hass.states.async_all()} == before
    assert zwave_entities(hass) == set()
    assert len(dr.async_get(hass).devices) == 1
    assert bridge.mqtt.async_publish.call_count == 0


async def test_state_before_config_and_linked_device(hass, bridge) -> None:
    await bridge.values(5, on=True)
    await bridge.send("zwave/005/availability", "online")
    await bridge.config(5, "switch", name="Porch Light")
    assert zwave_entities(hass) == set()
    await bridge.status([5])
    state = hass.states.get("switch.porch_light")
    assert state.state == "on"
    assert state.attributes["friendly_name"] == "Porch Light"
    device = zwave_device(hass, 5, "switch")
    panel = dr.async_get(hass).async_get_device(identifiers={(DOMAIN, BRIDGE)})
    assert device.via_device_id == panel.id
    assert panel.name == "GC2"


async def test_availability_needs_bridge_panel_and_node(hass, bridge) -> None:
    await bridge.status([5])
    await bridge.device(5, "switch", on=False)
    assert bridge.state("switch.device_5") == "off"
    await bridge.send("zwave/005/availability", "offline")
    assert bridge.state("switch.device_5") == "unavailable"
    await bridge.send("zwave/005/availability", "online")
    await bridge.status([5], available=False)
    assert bridge.state("switch.device_5") == "unavailable"
    await bridge.status([5])
    assert bridge.state("switch.device_5") == "off"
    await bridge.send("availability", "offline")
    assert bridge.state("switch.device_5") == "unavailable"


async def test_unknown_values_stay_unknown(hass, bridge) -> None:
    await bridge.status([5, 6, 9, 14, 30])
    await bridge.device(5, "switch", on=None, bat=None)
    await bridge.device(6, "dimmer", level=None)
    await bridge.device(9, "lock", lock=None)
    await bridge.device(14, "sensor", open=None)
    await bridge.device(30, "thermostat", mode=None, temp=None, unit=None)
    for entity_id in (
        "switch.device_5", "sensor.device_5_battery", "light.device_6",
        "lock.device_9", "binary_sensor.device_14", "climate.device_30",
    ):
        assert bridge.state(entity_id) == "unknown", entity_id


async def test_switch_waits_for_the_report(hass, bridge) -> None:
    await bridge.status([5])
    await bridge.device(5, "switch", on=False)
    [command] = await bridge.call("switch", "turn_on", "switch.device_5", DONE)
    assert len(command.pop("request_id")) == 32
    assert command == {"node": 5, "channel": 0, "property": "on", "value": True}
    call = bridge.mqtt.async_publish.call_args
    assert call.args[2:4] == (0, False)
    assert bridge.state("switch.device_5") == "off"
    await bridge.values(5, on=True)
    assert bridge.state("switch.device_5") == "on"


@pytest.mark.parametrize(
    ("status", "reason", "text"),
    [
        ("failed", "busy", "Device 9: too many commands.* Nothing was done"),
        ("failed", "restart", "restarted.*may still have acted"),
        ("failed", "brand_new", r"failed \(brand_new\)"),
        ("no_answer", "", "may still have acted"),
        ("expired", "", "Nothing was sent"),
    ],
)
async def test_bad_endings_are_errors_and_never_resent(
    hass, bridge, status, reason, text
) -> None:
    await bridge.status([9])
    await bridge.device(9, "lock", lock="locked")
    with pytest.raises(HomeAssistantError, match=text):
        await bridge.call("lock", "unlock", "lock.device_9", (status, reason))
    assert len(bridge.commands()) == 1
    assert bridge.state("lock.device_9") == "locked"


async def test_silence_and_foreign_results(hass, bridge, monkeypatch) -> None:
    monkeypatch.setattr(coordinator_module, "ZWAVE_COMMAND_TIMEOUT", 0.05)
    await bridge.status([5])
    await bridge.device(5, "switch", on=False)
    task = hass.async_create_task(bridge.call("switch", "turn_on", "switch.device_5"))
    await asyncio.sleep(0)
    for payload in ('{"request_id":"other","status":"done"}', "oops", "[]", ""):
        async_fire_mqtt_message(hass, f"{ROOT}/zwave/command_status", payload)
    with pytest.raises(HomeAssistantError, match="may still have acted"):
        await task
    assert len(bridge.commands()) == 1


async def test_unload_ends_waiting_commands(hass, bridge) -> None:
    await bridge.status([5])
    await bridge.device(5, "switch", on=False)
    task = hass.async_create_task(bridge.call("switch", "turn_on", "switch.device_5"))
    await asyncio.sleep(0.01)
    assert await hass.config_entries.async_unload(bridge.entry.entry_id)
    with pytest.raises(HomeAssistantError, match="may still have acted"):
        await task


@pytest.mark.parametrize("blocked", ["panel", "device", "missing"])
async def test_no_control_is_a_clear_error(hass, bridge, blocked) -> None:
    await bridge.status([9], **({"control": False} if blocked == "panel" else {}))
    await bridge.device(
        9, "lock",
        {"controllable": {"device": False, "missing": None}.get(blocked, True)},
        lock="locked",
    )
    state = hass.states.get("lock.device_9")
    assert state.state == "locked"
    assert state.attributes["controllable"] is False
    with pytest.raises(HomeAssistantError, match="not control it"):
        await bridge.call("lock", "unlock", "lock.device_9")
    assert bridge.commands() == []


async def test_lock_states_and_commands(hass, bridge) -> None:
    await bridge.status([9])
    await bridge.device(9, "lock", lock="jammed")
    assert bridge.state("lock.device_9") == "jammed"
    await bridge.values(9, lock="unlocked")
    assert bridge.state("lock.device_9") == "unlocked"
    [lock] = await bridge.call("lock", "lock", "lock.device_9", DONE)
    [unlock] = await bridge.call("lock", "unlock", "lock.device_9", DONE)
    assert (lock["value"], unlock["value"]) == ("locked", "unlocked")
    assert lock["request_id"] != unlock["request_id"]
    assert bridge.state("lock.device_9") == "unlocked"


async def test_light_levels(hass, bridge) -> None:
    await bridge.status([6])
    await bridge.device(6, "dimmer", level=0)

    async def level(service, **data):
        [command] = await bridge.call("light", service, "light.device_6", DONE, **data)
        assert command["property"] == "level"
        return command["value"]

    assert bridge.state("light.device_6") == "off"
    assert await level("turn_on") == 99
    assert await level("turn_on", brightness=1) == 1
    assert await level("turn_on", brightness=255) == 99
    await bridge.values(6, level=45)
    assert hass.states.get("light.device_6").attributes["brightness"] == 116
    await bridge.values(6, level=0)
    assert await level("turn_on") == 45
    assert await level("turn_on", brightness=0) == 0
    assert await level("turn_off") == 0


async def test_light_forgets_the_steps_of_a_fade(hass, bridge, monkeypatch) -> None:
    now = 1000.0
    monkeypatch.setattr(light_module, "monotonic", lambda: now)
    await bridge.status([6])
    await bridge.device(6, "dimmer", level=45)

    async def turn_on_level() -> int:
        [command] = await bridge.call("light", "turn_on", "light.device_6", DONE)
        return command["value"]

    # A step while the command still waits, and one after it ended.
    # Not tracked by Home Assistant: its helpers would wait for the command.
    task = asyncio.create_task(
        hass.services.async_call(
            "light", "turn_off", {ATTR_ENTITY_ID: "light.device_6"}, blocking=True
        )
    )
    await asyncio.sleep(0.01)
    now += 25
    async_fire_mqtt_message(
        hass,
        f"{ROOT}/zwave/006/state",
        '{"values":{"level":{"value":30,"source":"rep"}}}',
    )
    assert hass.states.get("light.device_6").attributes["brightness"] == 77
    async_fire_mqtt_message(
        hass,
        f"{ROOT}/zwave/command_status",
        json.dumps(
            {"request_id": bridge.commands()[-1]["request_id"], "status": "done"}
        ),
    )
    await task
    now += 9
    await bridge.values(6, level=12)
    assert hass.states.get("light.device_6").attributes["brightness"] == 31
    await bridge.values(6, level=0)
    assert await turn_on_level() == 45

    # Switching on ends the fade at once.
    await bridge.values(6, level=60)
    assert await turn_on_level() == 60

    # Later changes, such as at the dimmer itself, count again.
    await bridge.call("light", "turn_off", "light.device_6", DONE)
    now += 10
    await bridge.values(6, level=20)
    assert await turn_on_level() == 20


async def test_light_recalls_its_level_after_a_restart(hass, mqtt_mock) -> None:
    mock_restore_cache_with_extra_data(
        hass, [(State("light.device_6", "off"), {"last_level": 30})]
    )
    bridge = Bridge(hass, mqtt_mock)
    await bridge.setup()
    await bridge.send("availability", "online")
    await bridge.send("manifest", MANIFEST)
    await bridge.status([6])
    await bridge.device(6, "dimmer", level=0)
    [command] = await bridge.call("light", "turn_on", "light.device_6", DONE)
    assert command["value"] == 30


async def test_relays(hass, bridge) -> None:
    await bridge.status([20])
    await bridge.config(20, "switch", name="Relay Box", channels=2)
    await bridge.values(20, 1, on=False)
    await bridge.values(20, 2, on=None)
    await bridge.send("zwave/020/availability", "online")
    assert zwave_entities(hass) == {"020_switch_1", "020_switch_2"}
    assert bridge.state("switch.relay_box_1") == "off"
    assert bridge.state("switch.relay_box_2") == "unknown"
    assert (
        hass.states.get("switch.relay_box_2").attributes["friendly_name"]
        == "Relay Box 2"
    )
    [command] = await bridge.call("switch", "turn_on", "switch.relay_box_2", DONE)
    assert command["channel"] == 2


async def test_relays_replace_a_half_read_device(hass, bridge) -> None:
    await bridge.status([20])
    await bridge.device(20, "switch", {"controllable": False}, on=None)
    assert zwave_entities(hass) == {"020_switch_0"}
    await bridge.config(20, "switch", channels=2)
    assert zwave_entities(hass) == {"020_switch_1", "020_switch_2"}
    # Half read again: no extra entity, also after a restart.
    await bridge.config(20, "switch", controllable=False)
    assert zwave_entities(hass) == {"020_switch_1", "020_switch_2"}
    assert bridge.state("switch.device_20_1") == "unavailable"
    await bridge.reload()
    await bridge.device(20, "switch", {"controllable": False}, on=None)
    await bridge.status([20])
    assert zwave_entities(hass) == {"020_switch_1", "020_switch_2"}
    await bridge.config(20, "switch", channels=2)
    await bridge.values(20, 1, on=True)
    assert bridge.state("switch.device_20_1") == "on"


async def test_older_bridge_firmware_ends_zwave_but_removes_nothing(
    hass, bridge
) -> None:
    await bridge.status([5, 9])
    await bridge.device(5, "switch", on=True)
    await bridge.device(9, "lock", lock="locked")
    everything = zwave_entities(hass)
    await bridge.send("manifest", {"capabilities": {"alarm_control": True}})
    assert bridge.state("lock.device_9") == "unavailable"
    await bridge.status([5])
    assert zwave_entities(hass) == everything
    await bridge.send("manifest", MANIFEST)
    assert bridge.state("switch.device_5") == "on"
    assert zwave_entities(hass) == {"005_switch_0"}


async def test_lost_broker_stops_commands_and_states(hass, bridge) -> None:
    await bridge.status([9])
    await bridge.device(9, "lock", lock="locked")
    bridge.mqtt.connected = False
    async_dispatcher_send(hass, mqtt.MQTT_CONNECTION_STATE, False)
    with pytest.raises(HomeAssistantError, match="nothing was sent"):
        await bridge.call("lock", "unlock", "lock.device_9")
    assert bridge.commands() == []
    async_fire_time_changed(hass, dt_util.utcnow() + timedelta(seconds=31))
    await hass.async_block_till_done()
    assert bridge.state("lock.device_9") == "unavailable"


async def press(hass, entity_id) -> None:
    await hass.services.async_call(
        "button", "press", {ATTR_ENTITY_ID: entity_id}, blocking=True
    )


async def test_ping_an_offline_device(hass, bridge) -> None:
    await bridge.status([5])
    await bridge.device(5, "switch", {"name": "Porch Light"}, on=False)
    await bridge.send("zwave/005/availability", "offline")
    assert bridge.state("switch.porch_light") == "unavailable"
    state = hass.states.get("button.porch_light_ping")
    assert state.state == "unknown"
    assert state.attributes["friendly_name"] == "Porch Light Ping"
    entity = er.async_get(hass).async_get("button.porch_light_ping")
    assert entity.entity_category == "diagnostic"
    assert entity.device_id == zwave_device(hass, 5, "switch").id

    await ping(bridge, "button.porch_light_ping", "answered")
    [call] = bridge.mqtt.async_publish.call_args_list
    assert call.args[0] == f"{ROOT}/zwave/ping"
    assert call.args[2:4] == (0, False)
    message = json.loads(call.args[1])
    assert message.pop("request_id")
    assert message == {"node": 5}
    assert bridge.state("switch.porch_light") == "unavailable"
    state = hass.states.get("sensor.porch_light_last_ping")
    assert state.state == "answered"
    assert state.attributes["friendly_name"] == "Porch Light Last ping"
    assert state.attributes["options"] == [
        "answered", "no_answer", "failed", "not_reported",
    ]
    entity = er.async_get(hass).async_get("sensor.porch_light_last_ping")
    assert entity.entity_category == "diagnostic"
    assert entity.device_id == zwave_device(hass, 5, "switch").id

    # A device the panel can only show can still be asked.
    await bridge.config(5, "switch", name="Porch Light", controllable=False)
    assert bridge.state("button.porch_light_ping") != "unavailable"


async def test_ping_needs_the_bridge_and_control(hass, bridge) -> None:
    await bridge.status([5])
    await bridge.device(5, "switch", on=False)

    def usable() -> bool:
        return bridge.state("button.device_5_ping") != "unavailable"

    assert usable()
    await bridge.status([5], control=False)
    assert not usable()
    await bridge.status([5], available=False)
    assert not usable()
    await bridge.status([5])
    assert usable()
    await bridge.send("manifest", {"capabilities": {}})
    assert not usable()
    await bridge.send("manifest", MANIFEST)
    await bridge.send("availability", "offline")
    assert not usable()
    await bridge.send("availability", "online")
    assert usable()

    bridge.mqtt.connected = False
    async_dispatcher_send(hass, mqtt.MQTT_CONNECTION_STATE, False)
    with pytest.raises(HomeAssistantError, match="nothing was sent"):
        await press(hass, "button.device_5_ping")
    assert bridge.mqtt.async_publish.call_count == 0
    async_fire_time_changed(hass, dt_util.utcnow() + timedelta(seconds=31))
    await hass.async_block_till_done()
    assert not usable()


async def start_ping(bridge, entity_id="button.device_5_ping"):
    """Press a ping button; return the waiting task and its request id."""
    calls = bridge.mqtt.async_publish.call_args_list
    before = len(calls)
    task = asyncio.create_task(press(bridge.hass, entity_id))
    for _ in range(20):
        if len(calls) > before or task.done():
            break
        await asyncio.sleep(0)
    assert len(calls) == before + 1
    return task, json.loads(calls[-1].args[1])["request_id"]


def ping_status(bridge, request_id, status, reason="", *, node=5, retain=False) -> None:
    async_fire_mqtt_message(
        bridge.hass,
        f"{ROOT}/zwave/ping_status",
        json.dumps(
            {"request_id": request_id, "node": node, "status": status, "reason": reason}
        ),
        retain=retain,
    )


async def ping(bridge, entity_id, status, reason="") -> None:
    """Press a ping button and let the bridge report this result."""
    task, request_id = await start_ping(bridge, entity_id)
    ping_status(bridge, request_id, "sent")
    await asyncio.sleep(0)
    assert not task.done()
    ping_status(bridge, request_id, status, reason)
    async with asyncio.timeout(1):
        await task


@pytest.mark.parametrize(
    ("status", "reason", "text", "state"),
    [
        ("no_answer", "", "^Device 5 did not answer$", "no_answer"),
        ("no_answer", "restart", "panel restarted", "no_answer"),
        ("failed", "unavailable", "can't be reached", "failed"),
        ("failed", "brand_new", r"not sent to the device \(brand_new\)", "failed"),
        ("failed", "", "not sent to the device", "failed"),
        ("failed", "busy", "already running.*Try again", "unknown"),
        ("unknown", "", None, "not_reported"),
    ],
)
async def test_ping_results(hass, bridge, status, reason, text, state) -> None:
    await bridge.status([5])
    await bridge.device(5, "switch", on=False)
    assert bridge.state("sensor.device_5_last_ping") == "unknown"
    if text is None:
        await ping(bridge, "button.device_5_ping", status, reason)
    else:
        with pytest.raises(HomeAssistantError) as error:
            await ping(bridge, "button.device_5_ping", status, reason)
        assert re.search(text, str(error.value))
    await hass.async_block_till_done()
    sensor = hass.states.get("sensor.device_5_last_ping")
    assert sensor.state == state
    expected = reason if state == "failed" or reason == "restart" else ""
    assert sensor.attributes["reason"] == (expected or None)


async def test_two_pings_at_once(hass, bridge) -> None:
    await bridge.status([5])
    await bridge.device(5, "switch", on=False)
    first, first_id = await start_ping(bridge)
    second, second_id = await start_ping(bridge)
    assert first_id != second_id
    ping_status(bridge, first_id, "answered")
    ping_status(bridge, second_id, "failed", "busy")
    async with asyncio.timeout(1):
        await first
        with pytest.raises(HomeAssistantError, match="already running"):
            await second
    await hass.async_block_till_done()
    # The refused one doesn't hide the result of the other.
    assert bridge.state("sensor.device_5_last_ping") == "answered"


async def test_ping_without_a_report(hass, bridge, monkeypatch) -> None:
    await bridge.status([5])
    await bridge.device(5, "switch", on=False)
    monkeypatch.setattr(coordinator_module, "ZWAVE_COMMAND_TIMEOUT", 0.05)
    task, _ = await start_ping(bridge)
    # Neither an old retained result nor someone else's ends this ping.
    ping_status(bridge, "old", "answered", retain=True)
    ping_status(bridge, "other", "no_answer")
    with pytest.raises(HomeAssistantError, match="didn't report a result"):
        await task
    assert not bridge.entry.runtime_data._zwave_pings


async def test_broker_loss_ends_a_ping(hass, bridge) -> None:
    await bridge.status([5])
    await bridge.device(5, "switch", on=False)
    task, request_id = await start_ping(bridge)
    bridge.mqtt.connected = False
    async_dispatcher_send(hass, mqtt.MQTT_CONNECTION_STATE, False)
    async with asyncio.timeout(1):
        with pytest.raises(HomeAssistantError, match="lost its connection"):
            await task

    # The result is retained, so the sensor still gets it.
    bridge.mqtt.connected = True
    async_dispatcher_send(hass, mqtt.MQTT_CONNECTION_STATE, True)
    ping_status(bridge, request_id, "no_answer", retain=True)
    await hass.async_block_till_done()
    assert bridge.state("sensor.device_5_last_ping") == "no_answer"


async def test_unloading_ends_a_ping(hass, bridge) -> None:
    await bridge.status([5])
    await bridge.device(5, "switch", on=False)
    task, _ = await start_ping(bridge)
    await bridge.entry.runtime_data.async_stop()
    async with asyncio.timeout(1):
        with pytest.raises(HomeAssistantError, match="stopped"):
            await task


async def test_last_ping_follows_others_and_restarts(hass, bridge) -> None:
    sensor = "sensor.device_5_last_ping"
    await bridge.status([5, 9])
    await bridge.device(5, "switch", on=False)
    await bridge.device(9, "lock", lock="locked")
    ping_status(bridge, "someone", "no_answer")
    await bridge.send("zwave/ping_status", {"node": 9, "status": "answered"})
    assert bridge.state(sensor) == "no_answer"
    assert bridge.state("sensor.device_9_last_ping") == "answered"
    await bridge.send("zwave/005/availability", "offline")
    assert bridge.state(sensor) == "no_answer"
    await bridge.status([5, 9], control=False)
    assert bridge.state(sensor) == "unavailable"

    # It was unavailable at the restart, and is restored all the same.
    await bridge.reload()
    await bridge.device(5, "switch", on=False)
    await bridge.status([5, 9])
    assert bridge.state(sensor) == "no_answer"

    # A retained result that arrives before the devices is newer.
    await bridge.reload()
    ping_status(bridge, "missed", "answered", retain=True)
    await bridge.device(5, "switch", on=False)
    await bridge.status([5, 9])
    assert bridge.state(sensor) == "answered"


async def test_last_ping_is_not_inherited(hass, mqtt_mock) -> None:
    """Another device that gets the same entity id starts without a result."""
    mock_restore_cache_with_extra_data(
        hass,
        [
            (
                State("sensor.device_5_last_ping", "answered"),
                {
                    "device": f"{ZWAVE_ID}_008_switch_0_last_ping",
                    "result": "answered",
                    "reason": "",
                },
            )
        ],
    )
    bridge = Bridge(hass, mqtt_mock)
    await bridge.setup()
    await bridge.send("availability", "online")
    await bridge.send("manifest", MANIFEST)
    await bridge.status([5])
    await bridge.device(5, "switch", on=False)
    assert bridge.state("sensor.device_5_last_ping") == "unknown"
    ping_status(bridge, "p", "answered")
    await hass.async_block_till_done()
    assert bridge.state("sensor.device_5_last_ping") == "answered"

    # The same goes for a node number that is used for another kind.
    await bridge.config(5, "lock")
    assert bridge.state("sensor.device_5_last_ping") == "unknown"
    await bridge.status([])
    assert bridge.state("sensor.device_5_last_ping") is None


async def test_no_ping_for_battery_sensors(hass, bridge) -> None:
    def pings() -> set[str]:
        return zwave_entities(hass, pings=True)

    await bridge.status([9, 14, 15])
    await bridge.device(9, "lock", lock="locked", bat=80)
    # The config alone does not tell whether there is a battery.
    await bridge.config(14, "sensor")
    assert pings() == {"009_lock_0_ping"}
    await bridge.values(14, open=True, bat=None)
    await bridge.device(15, "sensor", open=True)
    assert pings() == {"009_lock_0_ping", "015_sensor_0_ping"}

    # The battery value of the other one comes later, and then goes missing.
    await bridge.values(15, open=True, bat=70)
    assert pings() == {"009_lock_0_ping"}
    assert hass.states.get("button.device_15_ping") is None
    assert hass.states.get("sensor.device_15_last_ping") is None
    assert bridge.state("binary_sensor.device_15") == "on"
    await bridge.values(15, open=False)
    assert pings() == {"009_lock_0_ping"}
    await bridge.reload()
    await bridge.device(15, "sensor", open=False)
    await bridge.status([9, 14, 15])
    assert pings() == {"009_lock_0_ping"}


async def test_one_ping_per_node_that_follows_it(hass, bridge) -> None:
    def pings() -> set[str]:
        return zwave_entities(hass, pings=True)

    await bridge.status([7, 20])
    await bridge.device(20, "switch", {"channels": 2})
    await bridge.device(7, "other")
    assert pings() == {"007_other_0_ping", "020_switch_0_ping"}
    await bridge.config(20, "switch", controllable=False)
    assert pings() == {"007_other_0_ping", "020_switch_0_ping"}

    await bridge.status([7], available=False)
    assert pings() == {"007_other_0_ping", "020_switch_0_ping"}
    await bridge.status([7])
    assert pings() == {"007_other_0_ping"}
    assert zwave_device(hass, 20, "switch") is None
    await bridge.status([7, 20])
    assert bridge.state("button.device_20_ping") == "unknown"
    await bridge.config(20, "dimmer")
    assert pings() == {"007_other_0_ping", "020_dimmer_0_ping"}


async def test_battery_and_contact(hass, bridge) -> None:
    await bridge.status([14, 15])
    await bridge.device(14, "sensor", open=True, bat="low")
    await bridge.device(15, "sensor", {"zone": 20}, open=True, bat=80)
    assert bridge.state("binary_sensor.device_14") == "on"
    low = hass.states.get("sensor.device_14_battery")
    assert (low.state, low.attributes["low_battery_warning"]) == ("0", True)
    full = hass.states.get("sensor.device_15_battery")
    assert (full.state, full.attributes["low_battery_warning"]) == ("80", False)
    assert hass.states.get("binary_sensor.device_15") is None
    # Linking the other contact to a zone later removes its duplicate.
    await bridge.config(14, "sensor", zone=21)
    assert zwave_entities(hass) == {"014_sensor_0_battery", "015_sensor_0_battery"}


async def test_contact_with_an_unknown_zone(hass, bridge) -> None:
    await bridge.status([14])
    await bridge.device(14, "sensor", {"zone": None, "security": "unknown"}, open=True)
    assert zwave_entities(hass) == set()
    await bridge.config(14, "sensor", zone=0)
    assert bridge.state("binary_sensor.device_14") == "on"

    # Once there, it stays and works, also over a restart.
    await bridge.config(14, "sensor", zone=None)
    await bridge.values(14, open=False)
    assert bridge.state("binary_sensor.device_14") == "off"
    await bridge.reload()
    await bridge.device(14, "sensor", {"zone": None}, open=True)
    await bridge.status([14])
    assert bridge.state("binary_sensor.device_14") == "on"

    await bridge.config(14, "sensor", zone=20)
    assert zwave_entities(hass) == set()
    await bridge.config(14, "sensor", zone=None)
    assert zwave_entities(hass) == set()


CAPABILITIES = {
    "mode": ["off", "heat", "cool", "auto", "aux"],
    "fan": ["auto", "on", "circ"],
    "heat": {"min": 45.0, "max": 85.0, "step": 1.0},
    "cool": {"min": 60.0, "max": 95.0, "step": 1.0},
}


async def thermostat(bridge, capabilities=CAPABILITIES, **entries) -> None:
    await bridge.status([30])
    await bridge.device(
        30, "thermostat", {"capabilities": capabilities},
        **(
            {"temp": 70.5, "unit": "F", "mode": "heat", "fan": "auto",
             "heat": 68.0, "cool": 76.0}
            | entries
        ),
    )


def test_thermostat_serves_old_and_new_home_assistant() -> None:
    """Home Assistant 2026.11 renamed these; each version reads its own names."""
    members = vars(Gc2ZwaveThermostat)
    for name in (
        "temperature_unit", "current_temperature", "target_temperature",
        "target_temperature_low", "target_temperature_high",
    ):
        assert members[name] is members[f"native_{name}"], name


@pytest.mark.parametrize("units", [METRIC_SYSTEM, US_CUSTOMARY_SYSTEM])
@pytest.mark.parametrize("panel", ["F", "C"])
async def test_thermostat_units(hass, bridge, units, panel) -> None:
    """The same temperatures, whatever unit either side uses."""
    hass.config.units = units
    values = {
        "F": {"temp": 68.0, "heat": 59.0, "cool": 77.0},
        "C": {"temp": 20.0, "heat": 15.0, "cool": 25.0},
    }
    expected = values["C" if units is METRIC_SYSTEM else "F"]
    limits = {"min": None, "max": None, "step": None}
    await thermostat(
        bridge,
        {"mode": ["heat", "auto"], "heat": limits, "cool": limits},
        unit=panel, mode="auto", **values[panel],
    )
    shown = hass.states.get("climate.device_30").attributes
    assert shown["current_temperature"] == expected["temp"]
    assert shown["target_temp_low"] == expected["heat"]
    assert shown["target_temp_high"] == expected["cool"]
    commands = await bridge.call(
        "climate", "set_temperature", "climate.device_30", DONE, DONE,
        target_temp_low=expected["heat"], target_temp_high=expected["cool"],
    )
    assert {item["property"]: item["value"] for item in commands} == {
        "heat": values[panel]["heat"], "cool": values[panel]["cool"],
    }
    await bridge.values(30, unit=panel, mode="heat", heat=values[panel]["heat"])
    shown = hass.states.get("climate.device_30").attributes
    assert shown["temperature"] == expected["heat"]


async def test_thermostat_state(hass, bridge) -> None:
    await thermostat(bridge)
    state = hass.states.get("climate.device_30")
    assert state.state == "heat"
    assert state.attributes["hvac_modes"] == ["off", "heat", "cool", "heat_cool"]
    assert state.attributes["fan_modes"] == ["auto", "on", "circ"]
    assert state.attributes["preset_modes"] == ["none", "aux"]
    assert state.attributes["current_temperature"] == 70.5
    assert state.attributes["temperature"] == 68.0
    assert (state.attributes["min_temp"], state.attributes["max_temp"]) == (45, 85)
    await thermostat(bridge, mode="auto")
    state = hass.states.get("climate.device_30")
    assert state.state == "heat_cool"
    assert state.attributes["temperature"] is None
    assert state.attributes["target_temp_low"] == 68.0
    assert state.attributes["target_temp_high"] == 76.0
    assert (state.attributes["min_temp"], state.attributes["max_temp"]) == (45, 95)
    await thermostat(bridge, mode="aux")
    state = hass.states.get("climate.device_30")
    assert (state.state, state.attributes["preset_mode"]) == ("heat", "aux")
    await thermostat(bridge, mode="off")
    state = hass.states.get("climate.device_30")
    assert (state.state, state.attributes["temperature"]) == ("off", None)


async def test_thermostat_commands(hass, bridge) -> None:
    await thermostat(bridge)

    async def sent(service, *results, **data):
        commands = await bridge.call(
            "climate", service, "climate.device_30", *results, **data
        )
        return [(item["property"], item["value"]) for item in commands]

    assert await sent("set_hvac_mode", DONE, hvac_mode="heat_cool") == [("mode", "auto")]
    assert await sent("set_fan_mode", DONE, fan_mode="circ") == [("fan", "circ")]
    assert await sent("set_preset_mode", DONE, preset_mode="aux") == [("mode", "aux")]
    assert await sent("turn_off", DONE) == [("mode", "off")]
    assert await sent("set_temperature", DONE, temperature=70.3) == [("heat", 70.0)]
    assert await sent(
        "set_temperature", DONE, DONE, temperature=75, hvac_mode="cool"
    ) == [("mode", "cool"), ("cool", 75.0)]
    with pytest.raises(HomeAssistantError, match="low and a high"):
        await sent("set_temperature", target_temp_low=60, target_temp_high=70)

    await thermostat(bridge, mode="auto")
    # Upwards the cooling setpoint moves first, downwards the heating one.
    assert await sent(
        "set_temperature", DONE, DONE, target_temp_low=78, target_temp_high=82
    ) == [("cool", 82.0), ("heat", 78.0)]
    assert await sent(
        "set_temperature", DONE, DONE, target_temp_low=60, target_temp_high=66
    ) == [("heat", 60.0), ("cool", 66.0)]
    with pytest.raises(HomeAssistantError, match="two setpoints"):
        await sent("set_temperature", temperature=70)
    # Inside the shared range, but not inside the cooling one.
    with pytest.raises(HomeAssistantError, match="outside the cool range"):
        await sent("set_temperature", target_temp_low=50, target_temp_high=55)

    await thermostat(bridge, mode="off")
    with pytest.raises(HomeAssistantError, match="no setpoint"):
        await sent("set_temperature", temperature=70)


async def test_a_failed_mode_change_stops_the_setpoint(hass, bridge) -> None:
    await thermostat(bridge)
    with pytest.raises(HomeAssistantError, match="no answer"):
        await bridge.call(
            "climate", "set_temperature", "climate.device_30",
            ("no_answer", ""), temperature=75, hvac_mode="cool",
        )
    assert len(bridge.commands()) == 1


async def test_thermostat_in_celsius_with_unknown_limits(hass, bridge) -> None:
    unknown = {"min": None, "max": None, "step": None}
    await thermostat(
        bridge, {"mode": ["off", "heat"], "heat": unknown},
        unit="C", temp=20.5, heat=20.0, cool=None, fan=None,
    )
    state = hass.states.get("climate.device_30")
    assert state.attributes["current_temperature"] == 68.9
    assert state.attributes["temperature"] == 68.0
    assert state.attributes["min_temp"] == pytest.approx(44.6, abs=0.5)
    assert state.attributes["max_temp"] == pytest.approx(95, abs=0.5)
    assert "fan_modes" not in state.attributes
    [command] = await bridge.call(
        "climate", "set_temperature", "climate.device_30", DONE, temperature=70
    )
    # 21.1 C; without a known step it is rounded to half a degree.
    assert command["value"] == 21.0


@pytest.mark.parametrize(
    ("units", "panel", "limits"),
    [
        (METRIC_SYSTEM, "F", (45.0, 87.0)),
        (METRIC_SYSTEM, "F", (44.5, 86.5)),
        (US_CUSTOMARY_SYSTEM, "C", (5.0, 30.0)),
        (US_CUSTOMARY_SYSTEM, "C", (4.7, 31.3)),
        (US_CUSTOMARY_SYSTEM, "F", (45.0, 87.0)),
    ],
)
@pytest.mark.parametrize("step", [1.0, 0.5, None])
async def test_both_ends_of_the_range_can_be_chosen(
    hass, bridge, units, panel, limits, step
) -> None:
    hass.config.units = units
    low, high = limits
    await thermostat(
        bridge,
        {"mode": ["off", "heat"], "heat": {"min": low, "max": high, "step": step}},
        unit=panel, heat=low, cool=None,
    )
    shown = hass.states.get("climate.device_30").attributes
    for attribute, limit in (("min_temp", low), ("max_temp", high)):
        [command] = await bridge.call(
            "climate", "set_temperature", "climate.device_30", DONE,
            temperature=shown[attribute],
        )
        assert command["value"] == limit
    for outside in (shown["min_temp"] - 0.5, shown["max_temp"] + 0.5):
        with pytest.raises(HomeAssistantError):
            await bridge.call(
                "climate", "set_temperature", "climate.device_30", temperature=outside
            )


async def test_thermostat_without_a_unit_or_capabilities(hass, bridge) -> None:
    await thermostat(bridge, {}, unit=None)
    state = hass.states.get("climate.device_30")
    assert state.state == "heat"
    assert state.attributes["current_temperature"] is None
    assert state.attributes["hvac_modes"] == ["heat"]
    with pytest.raises(HomeAssistantError, match="unit is not known"):
        await bridge.call(
            "climate", "set_temperature", "climate.device_30", temperature=70
        )
    assert bridge.commands() == []


async def test_rename_keeps_the_entity_and_the_users_name(hass, bridge) -> None:
    await bridge.status([5])
    await bridge.device(5, "switch", {"name": "Porch Light"}, on=True)
    await bridge.config(5, "switch", name="Garden Light")
    state = hass.states.get("switch.porch_light")
    assert state.attributes["friendly_name"] == "Garden Light"
    dr.async_get(hass).async_update_device(
        zwave_device(hass, 5, "switch").id, name_by_user="Mine"
    )
    await bridge.config(5, "switch", name="Yard Light")
    await hass.async_block_till_done()
    assert (
        hass.states.get("switch.porch_light").attributes["friendly_name"] == "Mine"
    )
    assert zwave_entities(hass) == {"005_switch_0"}


async def test_removed_only_when_the_list_is_complete(hass, bridge) -> None:
    await bridge.status([5, 6])
    await bridge.device(5, "switch", on=True, bat=50)
    await bridge.device(6, "dimmer", level=5)
    everything = zwave_entities(hass)
    await bridge.status([], available=False)
    assert zwave_entities(hass) == everything
    await bridge.send("availability", "offline")
    await bridge.status([])
    assert zwave_entities(hass) == everything
    await bridge.status([6])
    assert zwave_entities(hass) == everything
    await bridge.send("availability", "online")
    assert zwave_entities(hass) == {"006_dimmer_0"}
    assert hass.states.get("switch.device_5") is None
    assert zwave_device(hass, 5, "switch") is None
    assert zwave_device(hass, 6, "dimmer") is not None
    # The node may come back.
    await bridge.status([5, 6])
    assert bridge.state("switch.device_5") == "on"


async def test_another_kind_is_another_device(hass, bridge) -> None:
    await bridge.status([5])
    await bridge.device(5, "switch", on=True)
    await bridge.config(5, "lock")
    await bridge.values(5, lock="locked")
    assert zwave_entities(hass) == {"005_lock_0"}
    assert zwave_device(hass, 5, "switch") is None
    assert bridge.state("lock.device_5") == "locked"


async def test_customisations_survive_restarts(hass, bridge) -> None:
    await bridge.status([5, 9])
    await bridge.device(5, "switch", on=True)
    await bridge.device(9, "lock", lock="locked")
    er.async_get(hass).async_update_entity(
        "switch.device_5", new_entity_id="switch.mine", name="Mine"
    )
    device_id = zwave_device(hass, 5, "switch").id

    # Restart while the bridge is away: nothing arrives, nothing is lost.
    assert await hass.config_entries.async_reload(bridge.entry.entry_id)
    await hass.async_block_till_done()
    assert zwave_entities(hass) == {"005_switch_0", "009_lock_0"}
    assert bridge.state("switch.mine") == "unavailable"

    # It returns without node 9, which was removed in the meantime.
    await bridge.send("availability", "online")
    await bridge.send("manifest", MANIFEST)
    await bridge.device(5, "switch", on=False)
    await bridge.device(9, "lock", lock="locked")
    assert zwave_entities(hass) == {"005_switch_0", "009_lock_0"}
    await bridge.status([5])
    assert zwave_entities(hass) == {"005_switch_0"}
    assert bridge.state("switch.mine") == "off"
    assert hass.states.get("switch.mine").attributes["friendly_name"] == "Mine"
    assert zwave_device(hass, 5, "switch").id == device_id
