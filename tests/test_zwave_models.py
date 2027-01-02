"""Tests for the Z-Wave model without requiring Home Assistant."""

import importlib.util
from itertools import permutations
import json
from pathlib import Path
import sys

import pytest

MODULE = (
    Path(__file__).parents[1]
    / "custom_components"
    / "gc2_panel"
    / "models.py"
)
SPEC = importlib.util.spec_from_file_location("gc2_zwave_models", MODULE)
assert SPEC is not None and SPEC.loader is not None
MODELS = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = MODELS
SPEC.loader.exec_module(MODELS)
Gc2Snapshot = MODELS.Gc2Snapshot
Key = MODELS.ZwaveEntityKey

ROOT = "2gig/gc2/bridge"


def status(nodes, **changes) -> str:
    return json.dumps(
        {"supported": True, "available": True, "control": True, "nodes": nodes}
        | changes
    )


def config(node, kind, **changes) -> str:
    return json.dumps(
        {
            "node": node, "kind": kind, "name": f"Device {node}", "channels": 1,
            "security": "s2a", "zone": 0, "controllable": True, "capabilities": {},
        }
        | changes
    )


def values(**entries) -> str:
    return json.dumps(
        {"values": {key: {"value": value, "source": "rep"} for key, value in entries.items()}}
    )


def build(*messages, manifest='{"capabilities":{"zwave":true}}') -> Gc2Snapshot:
    data = Gc2Snapshot()
    data.apply_message(ROOT, f"{ROOT}/manifest", manifest)
    for suffix, payload in messages:
        data.apply_message(ROOT, f"{ROOT}/{suffix}", payload)
    return data


def test_messages_build_the_same_model_in_any_order() -> None:
    messages = (
        ("zwave/status", status([9])),
        ("zwave/009/config", config(9, "lock")),
        ("zwave/009/state", values(lock="locked", bat=80)),
        ("zwave/009/availability", "online"),
    )
    for order in permutations(messages):
        zwave = build(*order).zwave
        assert zwave.entity_keys() == {Key(9, "lock"), Key(9, "lock", 0, True)}
        assert zwave.node_available(9)
        assert zwave.controllable(9)
        assert zwave.value(9, 0, "lock") == "locked"
        assert zwave.source(9, 0, "lock") == "rep"


def test_repeated_and_malformed_messages_change_nothing() -> None:
    data = build(("zwave/status", status([5])), ("zwave/005/config", config(5, "switch")))
    for suffix, payload in (
        ("zwave/status", status([5])),
        ("zwave/status", "oops"),
        ("zwave/005/config", config(5, "switch")),
        ("zwave/005/config", "[]"),
        ("zwave/005/state", '{"values":3}'),
        ("zwave/5/state", values(on=True)),
        ("zwave/005/unknown", "{}"),
        ("zwave/set", "{}"),
    ):
        assert not data.apply_message(ROOT, f"{ROOT}/{suffix}", payload), suffix
    assert data.zwave.entity_keys() == {Key(5, "switch")}


def test_leftovers_and_missing_status_create_nothing() -> None:
    leftovers = (
        ("zwave/005/config", config(5, "switch")),
        ("zwave/005/state", values(on=True, bat=50)),
        ("zwave/005/availability", "online"),
    )
    assert build(*leftovers).zwave.entity_keys() == set()
    assert build(*leftovers, ("zwave/status", status([6]))).zwave.entity_keys() == set()
    assert build(
        *leftovers, ("zwave/status", '{"supported":null,"available":false}')
    ).zwave.entity_keys() == set()


def test_bridge_firmware_has_to_offer_zwave() -> None:
    """An older firmware leaves the topics of a newer one behind."""
    messages = (
        ("zwave/status", status([5])),
        ("zwave/005/config", config(5, "switch")),
        ("zwave/005/availability", "online"),
    )
    for manifest in (
        "{}", '{"capabilities":{}}', '{"capabilities":{"zwave":false}}',
        '{"capabilities":{"zwave":1}}', '{"capabilities":[]}',
    ):
        zwave = build(*messages, manifest=manifest).zwave
        assert zwave.entity_keys() == set(), manifest
        assert not zwave.node_available(5)
        assert not zwave.is_device_gone(6, "switch")
        assert not zwave.is_entity_gone(Key(6, "switch"))
    data = build(*messages)
    assert data.zwave.node_available(5)
    data.apply_message(ROOT, f"{ROOT}/manifest", '{"bridge_firmware":"0.1"}')
    assert not data.zwave.node_available(5)


def test_relays_replace_the_whole_device() -> None:
    zwave = build(
        ("zwave/status", status([20])),
        ("zwave/020/config", config(20, "switch", channels=2)),
        ("zwave/020/1/state", values(on=False)),
        ("zwave/020/2/state", values(on=None)),
    ).zwave
    assert zwave.entity_keys() == {Key(20, "switch", 1), Key(20, "switch", 2)}
    assert zwave.value(20, 1, "on") is False
    assert zwave.value(20, 2, "on") is None
    assert zwave.is_entity_gone(Key(20, "switch"))


def test_relays_survive_a_device_the_panel_has_not_fully_read() -> None:
    zwave = build(
        ("zwave/status", status([20])),
        ("zwave/020/config", config(20, "switch", controllable=False)),
    ).zwave
    relay = Key(20, "switch", 2)
    assert not zwave.is_entity_gone(relay)
    assert not zwave.has_entity(relay)


def test_sensor_linked_to_a_zone_keeps_only_its_battery() -> None:
    messages = (
        ("zwave/status", status([14])),
        ("zwave/014/state", values(open=None, bat="low")),
    )
    free = build(*messages, ("zwave/014/config", config(14, "sensor"))).zwave
    linked = build(*messages, ("zwave/014/config", config(14, "sensor", zone=20))).zwave
    battery = Key(14, "sensor", 0, True)
    assert free.entity_keys() == {Key(14, "sensor"), battery}
    assert linked.entity_keys() == {battery}
    assert linked.is_entity_gone(Key(14, "sensor"))
    assert not linked.is_entity_gone(battery)


def test_contact_waits_while_its_zone_is_unknown() -> None:
    contact = Key(14, "sensor")
    for zone in ({"zone": None}, {}):
        zwave = build(
            ("zwave/status", status([14])),
            ("zwave/014/config", json.dumps({"kind": "sensor", **zone})),
            ("zwave/014/state", values(open=True, bat=70)),
        ).zwave
        assert zwave.entity_keys() == {Key(14, "sensor", 0, True)}
        assert zwave.undecided_keys() == {contact}
        assert zwave.has_entity(contact)
        assert not zwave.is_entity_gone(contact)


def test_one_ping_for_each_device_that_listens() -> None:
    nodes = [5, 7, 9, 14, 15, 16, 20]
    zwave = build(
        ("zwave/status", status(nodes)),
        ("zwave/005/config", config(5, "switch")),
        ("zwave/007/config", config(7, "other")),
        ("zwave/009/config", config(9, "lock")),
        ("zwave/009/state", values(lock="locked", bat=80)),
        ("zwave/014/config", config(14, "sensor")),
        ("zwave/014/state", values(open=True, bat=None)),
        ("zwave/015/config", config(15, "sensor")),
        ("zwave/015/state", values(open=True)),
        # Nothing known about its battery yet.
        ("zwave/016/config", config(16, "sensor")),
        ("zwave/020/config", config(20, "switch", channels=2)),
        ("zwave/021/config", config(21, "switch")),
    ).zwave
    pings = zwave.ping_keys()
    assert {key.node for key in pings} == {5, 7, 9, 15, 20}
    assert len(pings) == 10
    assert sum(key.last_ping for key in pings) == 5
    assert not zwave.is_entity_gone(Key(20, "switch", ping=True))
    assert not zwave.is_entity_gone(Key(16, "sensor", ping=True))
    assert zwave.is_entity_gone(Key(14, "sensor", ping=True))
    assert zwave.is_entity_gone(Key(14, "sensor", last_ping=True))
    assert not zwave.is_entity_gone(Key(9, "lock", ping=True))


def test_unknown_kind_is_treated_as_other() -> None:
    zwave = build(
        ("zwave/status", status([7])), ("zwave/007/config", config(7, "siren"))
    ).zwave
    assert zwave.kind(7) == "other"
    assert zwave.entity_keys() == set()


@pytest.mark.parametrize(
    ("panel", "device", "expected"),
    [
        (True, True, True),
        (True, False, False),
        (False, True, False),
        (True, None, False),
        (None, True, False),
        (1, True, False),
        ("true", True, False),
    ],
)
def test_control_needs_both_to_say_yes(panel, device, expected) -> None:
    zwave = build(
        ("zwave/status", status([5], control=panel)),
        ("zwave/005/config", config(5, "switch", controllable=device)),
    ).zwave
    assert zwave.controllable(5) is expected


def test_missing_control_fields_mean_no_control() -> None:
    zwave = build(
        ("zwave/status", '{"available":true,"nodes":[5]}'),
        ("zwave/005/config", '{"kind":"switch"}'),
    ).zwave
    assert zwave.entity_keys() == {Key(5, "switch")}
    assert zwave.controllable(5) is False


def test_only_a_complete_list_shows_a_device_is_gone() -> None:
    data = build(
        ("zwave/status", status([5])), ("zwave/005/config", config(5, "switch"))
    )
    zwave = data.zwave

    def set_status(payload: str) -> None:
        data.apply_message(ROOT, f"{ROOT}/zwave/status", payload)

    assert not zwave.is_device_gone(5, "switch")
    set_status(status([], available=False))
    assert not zwave.is_device_gone(5, "switch")
    set_status('{"available":true}')
    assert not zwave.is_device_gone(5, "switch")
    set_status("")
    assert not zwave.is_device_gone(5, "switch")
    set_status(status([]))
    assert zwave.is_device_gone(5, "switch")
    # Listed, but its config is still on the way.
    set_status(status([5, 6]))
    assert not zwave.is_device_gone(6, "lock")
    data.apply_message(ROOT, f"{ROOT}/zwave/006/config", config(6, "dimmer"))
    assert zwave.is_device_gone(6, "lock")
    assert not zwave.is_device_gone(6, "dimmer")


def test_empty_messages_clear_a_node() -> None:
    data = build(
        ("zwave/status", status([5])),
        ("zwave/005/config", config(5, "switch")),
        ("zwave/005/state", values(on=True)),
        ("zwave/005/availability", "online"),
    )
    for suffix in ("state", "availability", "config"):
        assert data.apply_message(ROOT, f"{ROOT}/zwave/005/{suffix}", "")
        assert not data.apply_message(ROOT, f"{ROOT}/zwave/005/{suffix}", "")
    assert data.zwave.value(5, 0, "on") is None
    assert not data.zwave.node_available(5)


def ping_status(node, state, reason="") -> tuple[str, str]:
    return (
        "zwave/ping_status",
        json.dumps(
            {"request_id": "p", "node": node, "status": state, "reason": reason}
        ),
    )


def test_last_ping_of_each_device() -> None:
    data = build(
        ("zwave/status", status([5, 9])),
        ("zwave/005/config", config(5, "switch")),
        ("zwave/009/config", config(9, "lock")),
        ping_status(5, "answered"),
        ping_status(9, "unknown"),
        # Neither of these says how the device's last ping ended.
        ping_status(5, "sent"),
        ping_status(5, "failed", "busy"),
        ping_status(0, "failed", "invalid"),
        ping_status(None, "answered"),
        ping_status(5, ["failed"]),
        ping_status(5, "brand_new"),
    )
    assert data.zwave.pings == {5: ("answered", ""), 9: ("not_reported", "")}
    topic = f"{ROOT}/zwave/ping_status"
    for payload in ("", "no json", "[]"):
        assert not data.apply_message(ROOT, topic, payload)

    # Another device under the same number starts without a result.
    data.apply_message(ROOT, f"{ROOT}/zwave/005/config", config(5, "lock"))
    data.apply_message(ROOT, f"{ROOT}/zwave/status", status([5]))
    assert data.zwave.pings == {}


def test_every_bad_ping_has_a_message() -> None:
    error = MODELS.zwave_ping_error
    texts = json.loads(
        (Path(MODELS.__file__).parent / "strings.json").read_text(encoding="utf-8")
    )["exceptions"]
    assert error("answered", "") is None
    assert error("unknown", "") is None
    assert error("no_answer", "") == "zwave_ping_no_answer"
    assert error("no_answer", "restart") == "zwave_ping_restart"
    assert error("failed", "busy") == "zwave_ping_busy"
    for reason in (*MODELS.ZWAVE_FAILURE_REASONS, "", "brand_new"):
        message = texts[error("failed", reason)]["message"]
        assert "acted" not in message


def test_unique_ids_ignore_names_and_read_back() -> None:
    bridge = "gc2_bridge_aabbccddeeff"
    for key in (
        Key(5, "switch"), Key(20, "switch", 2), Key(9, "lock", 0, True),
        Key(9, "lock", ping=True), Key(9, "lock", last_ping=True),
    ):
        assert MODELS.parse_zwave_unique_id(bridge, key.unique_id(bridge)) == key
        assert MODELS.parse_zwave_unique_id("other", key.unique_id(bridge)) is None
    assert Key(20, "switch", 2).unique_id(bridge) == f"{bridge}_zwave_020_switch_2"
    device = MODELS.zwave_device_identifier(bridge, 9, "lock")
    assert MODELS.parse_zwave_device_identifier(bridge, device) == (9, "lock")
    assert MODELS.parse_zwave_device_identifier(bridge, bridge) is None


def test_brightness_conversion() -> None:
    to_level = MODELS.zwave_brightness_to_level
    to_brightness = MODELS.zwave_level_to_brightness
    assert [to_level(value) for value in (0, 1, 2, 128, 255)] == [0, 1, 1, 50, 99]
    assert [to_brightness(value) for value in (0, 1, 99)] == [0, 3, 255]
    for level in range(100):
        assert to_level(to_brightness(level)) == level
    for invalid in (None, True, "50", -1, 100, 255):
        assert to_brightness(invalid) is None


def test_setpoints_fit_the_device() -> None:
    snap = MODELS.zwave_snap_to_step
    assert snap(68.4, 45.0, 85.0, 1.0) == 68.0
    # 45 F is 7.2 C, which comes back as 44.96 F.
    assert snap(44.96, 45.0, 85.0, 1.0) == 45.0
    assert snap(21.3, 5.0, 30.0, 0.5) == 21.5
    assert snap(21.26, None, None, None) == 21.3
    assert snap(90, 45.0, 85.0, 1.0) is None
    assert snap(40, 45.0, None, None) is None


def test_command_errors() -> None:
    error = MODELS.zwave_command_error
    for status in ("sent", "accepted", "done"):
        assert error(status, "") is None
    assert error("failed", "busy") == "zwave_busy"
    assert error("failed", "") == "zwave_failed"
    assert error("failed", "brand_new") == "zwave_failed_reason"
    assert error("no_answer", "") == "zwave_no_answer"
    assert error("no_answer", "restart") == "zwave_restart"
    # A harmless reason must not take the warning away.
    assert error("no_answer", "busy") == "zwave_no_answer_reason"
    assert error("expired", "late") == "zwave_expired"


def test_every_failure_has_a_message_that_warns_only_when_needed() -> None:
    folder = MODULE.parent
    strings = json.loads((folder / "strings.json").read_text(encoding="utf-8"))
    english = json.loads(
        (folder / "translations" / "en.json").read_text(encoding="utf-8")
    )
    assert strings == english
    warned = set()
    for reason in ("", "brand_new", *MODELS.ZWAVE_FAILURE_REASONS):
        for status in ("failed", "no_answer", "expired"):
            key = MODELS.zwave_command_error(status, reason)
            if "may still have acted" in strings["exceptions"][key]["message"]:
                warned.add((status, reason))
    assert {reason for status, reason in warned if status == "failed"} == {"restart"}
    assert not any(status == "expired" for status, _ in warned)
    assert sum(status == "no_answer" for status, _ in warned) == (
        len(MODELS.ZWAVE_FAILURE_REASONS) + 2
    )
