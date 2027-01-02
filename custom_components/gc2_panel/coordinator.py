"""MQTT transport coordinator for GC2 Panel."""

from __future__ import annotations

import asyncio
from collections.abc import Container
import json
import logging
from typing import Any
import uuid

from homeassistant.components import mqtt
from homeassistant.components.mqtt.models import ReceiveMessage
from homeassistant.config_entries import ConfigEntry
from homeassistant.core import HomeAssistant, callback
from homeassistant.exceptions import HomeAssistantError
from homeassistant.helpers.event import async_call_later
from homeassistant.helpers.update_coordinator import DataUpdateCoordinator

from .const import DOMAIN, ZWAVE_COMMAND_TIMEOUT, ZWAVE_PING_TIMEOUT
from .models import (
    ZWAVE_PING_RESULTS,
    Gc2Snapshot,
    zwave_command_error,
    zwave_ping_error,
)

_LOGGER = logging.getLogger(__name__)


def zwave_error(key: str, name: str = "", reason: str = "") -> HomeAssistantError:
    """Return an error whose text comes from the translations."""
    return HomeAssistantError(
        translation_domain=DOMAIN,
        translation_key=key,
        translation_placeholders={"name": name, "reason": reason},
    )


class Gc2Coordinator(DataUpdateCoordinator[Gc2Snapshot]):
    """Condition retained GC2 MQTT topics into one panel snapshot."""

    # Home Assistant retries a lost broker every 10 seconds.
    _MQTT_LOST_SECONDS = 30
    # Time for the retained states to arrive once the broker is back.
    _MQTT_BACK_SECONDS = 3

    def __init__(
        self,
        hass: HomeAssistant,
        entry: ConfigEntry,
        root_topic: str,
        device_id: str,
        device_name: str,
    ) -> None:
        super().__init__(
            hass, _LOGGER, config_entry=entry, name=f"GC2 {root_topic}"
        )
        self.root_topic = root_topic.rstrip("/")
        # Device registry identifiers must never depend on retained MQTT
        # delivery order. The manifest may arrive before or after individual
        # platforms are set up, so use config-entry data captured at discovery.
        self.device_id = device_id
        self.device_name = device_name
        # False once Home Assistant itself has been cut off from the broker
        # for a while, so that old states no longer pass for current ones.
        self.mqtt_available = True
        self._unsubscribe_connection = None
        self._cancel_mqtt_change = None
        self.data = Gc2Snapshot()
        self._unsubscribe = None
        # Unique ids of the Z-Wave entities that exist in this session.
        self.zwave_entities: set[str] = set()
        self.bridge_device_id: str | None = None
        # Commands and pings waiting for their end, by request id.
        self._zwave_requests: dict[str, asyncio.Future[dict[str, Any]]] = {}
        self._zwave_pings: dict[str, asyncio.Future[dict[str, Any]]] = {}

    async def async_start(self) -> None:
        """Wait for MQTT and subscribe to the complete bridge inventory."""
        await mqtt.async_wait_for_mqtt_client(self.hass)
        self._unsubscribe = await mqtt.async_subscribe(
            self.hass, f"{self.root_topic}/#", self._message_received, qos=1
        )
        self._unsubscribe_connection = mqtt.async_subscribe_connection_status(
            self.hass, self._mqtt_connection_changed
        )
        self.mqtt_available = mqtt.is_connected(self.hass)

    @callback
    def _mqtt_connection_changed(self, connected: bool) -> None:
        """Follow Home Assistant's own connection to the broker.

        Commands are refused from the first moment, but the entities wait a
        little. Each change from unavailable back to a state can trigger
        automations, which a restarting broker should not do. After a long
        absence the states are old until the retained ones have arrived.
        """
        if not connected:
            # Their results may be missed, and a ping can simply be repeated.
            for ping in self._zwave_pings.values():
                if not ping.done():
                    ping.set_result({"status": "connection_lost"})
        if self._cancel_mqtt_change is not None:
            self._cancel_mqtt_change()
            self._cancel_mqtt_change = None
        if connected == self.mqtt_available:
            return

        @callback
        def change(_now: Any) -> None:
            self._cancel_mqtt_change = None
            self.mqtt_available = connected
            self.async_update_listeners()

        self._cancel_mqtt_change = async_call_later(
            self.hass,
            self._MQTT_BACK_SECONDS if connected else self._MQTT_LOST_SECONDS,
            change,
        )

    @callback
    def _message_received(self, message: ReceiveMessage) -> None:
        payload = message.payload
        if isinstance(payload, bytes):
            payload = payload.decode("utf-8", errors="replace")
        if message.topic == f"{self.root_topic}/zwave/command_status":
            self._zwave_ended(
                self._zwave_requests,
                str(payload),
                ("done", "failed", "no_answer", "expired"),
            )
            return
        if message.topic == f"{self.root_topic}/zwave/ping_status":
            self._zwave_ended(self._zwave_pings, str(payload), ZWAVE_PING_RESULTS)
        if self.data.apply_message(self.root_topic, message.topic, str(payload)):
            self.async_set_updated_data(self.data)

    async def async_publish(
        self, suffix: str, payload: str, *, retain: bool = False
    ) -> None:
        """Publish an allowlisted panel request below the selected root.

        A command must never run late. The MQTT client keeps QoS 1 messages
        while the broker is away and sends them after it returns, even though
        the action has long failed. With QoS 0 it drops them.
        """
        if not mqtt.is_connected(self.hass):
            raise HomeAssistantError(
                translation_domain=mqtt.DOMAIN,
                translation_key="mqtt_broker_error",
                translation_placeholders={
                    "error_message": "Home Assistant is not connected to the "
                    "MQTT broker, so nothing was sent"
                },
            )
        await mqtt.async_publish(
            self.hass,
            f"{self.root_topic}/{suffix}",
            payload,
            qos=0,
            retain=retain,
        )

    @callback
    def _zwave_ended(
        self,
        requests: dict[str, asyncio.Future[dict[str, Any]]],
        payload: str,
        final: Container[str],
    ) -> None:
        """Hand the end of a command or ping to whoever waits for it."""
        try:
            status = json.loads(payload)
        except ValueError:
            return
        if not isinstance(status, dict):
            return
        request = requests.get(str(status.get("request_id")))
        if request is None or request.done():
            return
        if str(status.get("status")) in final:
            request.set_result(status)

    async def async_zwave_command(
        self, name: str, node: int, channel: int, prop: str, value: Any
    ) -> None:
        """Send one Z-Wave command and wait until the bridge reports its end.

        It is sent once and never repeated: after silence the device may still
        have acted. The new state only ever comes from the state topic.
        """
        try:
            status = await self._async_zwave_request(
                self._zwave_requests,
                "zwave/set",
                {"node": node, "channel": channel, "property": prop, "value": value},
                ZWAVE_COMMAND_TIMEOUT,
            )
        except TimeoutError as err:
            raise zwave_error("zwave_no_report", name) from err
        reason = str(status.get("reason") or "")
        error = zwave_command_error(str(status["status"]), reason)
        if error is not None:
            raise zwave_error(error, name, reason)

    async def async_zwave_ping(self, name: str, node: int) -> None:
        """Ping one Z-Wave device; raise an error unless it may have worked."""
        try:
            status = await self._async_zwave_request(
                self._zwave_pings, "zwave/ping", {"node": node}, ZWAVE_PING_TIMEOUT
            )
        except TimeoutError as err:
            raise zwave_error("zwave_ping_no_report", name) from err
        if status["status"] == "connection_lost":
            raise zwave_error("zwave_ping_connection_lost", name)
        reason = str(status.get("reason") or "")
        error = zwave_ping_error(str(status["status"]), reason)
        if error is not None:
            raise zwave_error(error, name, reason)

    async def _async_zwave_request(
        self,
        requests: dict[str, asyncio.Future[dict[str, Any]]],
        suffix: str,
        message: dict[str, Any],
        timeout: float,
    ) -> dict[str, Any]:
        """Publish a message and return the final status with its request id."""
        request_id = uuid.uuid4().hex
        request: asyncio.Future[dict[str, Any]] = self.hass.loop.create_future()
        requests[request_id] = request
        try:
            await self.async_publish(
                suffix,
                json.dumps(
                    message | {"request_id": request_id}, separators=(",", ":")
                ),
            )
            async with asyncio.timeout(timeout):
                return await request
        finally:
            requests.pop(request_id, None)

    async def async_stop(self) -> None:
        """Release the MQTT subscription."""
        for request in (*self._zwave_requests.values(), *self._zwave_pings.values()):
            if not request.done():
                request.set_exception(zwave_error("zwave_stopped"))
        if self._unsubscribe is not None:
            self._unsubscribe()
            self._unsubscribe = None
        if self._unsubscribe_connection is not None:
            self._unsubscribe_connection()
            self._unsubscribe_connection = None
        if self._cancel_mqtt_change is not None:
            self._cancel_mqtt_change()
            self._cancel_mqtt_change = None
