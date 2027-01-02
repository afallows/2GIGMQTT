"""MQTT transport coordinator for GC2 Panel."""

from __future__ import annotations

import asyncio
import json
import logging
from typing import Any
import uuid

from homeassistant.components import mqtt
from homeassistant.components.mqtt.models import ReceiveMessage
from homeassistant.config_entries import ConfigEntry
from homeassistant.core import HomeAssistant, callback
from homeassistant.exceptions import HomeAssistantError
from homeassistant.helpers.update_coordinator import DataUpdateCoordinator

from .const import DOMAIN, ZWAVE_COMMAND_TIMEOUT
from .models import Gc2Snapshot, zwave_command_error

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
        self.data = Gc2Snapshot()
        self._unsubscribe = None
        # Unique ids of the Z-Wave entities that exist in this session.
        self.zwave_entities: set[str] = set()
        self._zwave_requests: dict[str, asyncio.Future[dict[str, Any]]] = {}

    async def async_start(self) -> None:
        """Wait for MQTT and subscribe to the complete bridge inventory."""
        await mqtt.async_wait_for_mqtt_client(self.hass)
        self._unsubscribe = await mqtt.async_subscribe(
            self.hass, f"{self.root_topic}/#", self._message_received, qos=1
        )

    @callback
    def _message_received(self, message: ReceiveMessage) -> None:
        payload = message.payload
        if isinstance(payload, bytes):
            payload = payload.decode("utf-8", errors="replace")
        if message.topic == f"{self.root_topic}/zwave/command_status":
            self._zwave_command_status(str(payload))
            return
        if self.data.apply_message(self.root_topic, message.topic, str(payload)):
            self.async_set_updated_data(self.data)

    async def async_publish(
        self, suffix: str, payload: str, *, retain: bool = False
    ) -> None:
        """Publish an allowlisted panel request below the selected root."""
        await mqtt.async_publish(
            self.hass,
            f"{self.root_topic}/{suffix}",
            payload,
            qos=1,
            retain=retain,
        )

    @callback
    def _zwave_command_status(self, payload: str) -> None:
        """Hand the end of a command to whoever waits for it."""
        try:
            status = json.loads(payload)
        except ValueError:
            return
        if not isinstance(status, dict):
            return
        request = self._zwave_requests.get(str(status.get("request_id")))
        if request is None or request.done():
            return
        if status.get("status") in ("done", "failed", "no_answer", "expired"):
            request.set_result(status)

    async def async_zwave_command(
        self, name: str, node: int, channel: int, prop: str, value: Any
    ) -> None:
        """Send one Z-Wave command and wait until the bridge reports its end.

        It is sent once and never repeated: after silence the device may still
        have acted. The new state only ever comes from the state topic.
        """
        request_id = uuid.uuid4().hex
        request: asyncio.Future[dict[str, Any]] = self.hass.loop.create_future()
        self._zwave_requests[request_id] = request
        try:
            await self.async_publish(
                "zwave/set",
                json.dumps(
                    {
                        "node": node,
                        "channel": channel,
                        "property": prop,
                        "value": value,
                        "request_id": request_id,
                    },
                    separators=(",", ":"),
                ),
            )
            async with asyncio.timeout(ZWAVE_COMMAND_TIMEOUT):
                status = await request
        except TimeoutError as err:
            raise zwave_error("zwave_no_report", name) from err
        finally:
            self._zwave_requests.pop(request_id, None)
        reason = str(status.get("reason") or "")
        error = zwave_command_error(str(status["status"]), reason)
        if error is not None:
            raise zwave_error(error, name, reason)

    async def async_stop(self) -> None:
        """Release the MQTT subscription."""
        for request in self._zwave_requests.values():
            if not request.done():
                request.set_exception(zwave_error("zwave_stopped"))
        if self._unsubscribe is not None:
            self._unsubscribe()
            self._unsubscribe = None
