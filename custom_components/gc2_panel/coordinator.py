"""MQTT transport coordinator for GC2 Panel."""

from __future__ import annotations

import logging
from typing import Any

from homeassistant.components import mqtt
from homeassistant.components.mqtt.models import ReceiveMessage
from homeassistant.core import HomeAssistant, callback
from homeassistant.exceptions import HomeAssistantError
from homeassistant.helpers.event import async_call_later
from homeassistant.helpers.update_coordinator import DataUpdateCoordinator

from .models import Gc2Snapshot

_LOGGER = logging.getLogger(__name__)


class Gc2Coordinator(DataUpdateCoordinator[Gc2Snapshot]):
    """Condition retained GC2 MQTT topics into one panel snapshot."""

    # Home Assistant retries a lost broker every 10 seconds.
    _MQTT_LOST_SECONDS = 30
    # Time for the retained states to arrive once the broker is back.
    _MQTT_BACK_SECONDS = 3

    def __init__(
        self,
        hass: HomeAssistant,
        root_topic: str,
        device_id: str,
        device_name: str,
    ) -> None:
        super().__init__(hass, _LOGGER, name=f"GC2 {root_topic}")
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

    async def async_stop(self) -> None:
        """Release the MQTT subscription."""
        if self._unsubscribe is not None:
            self._unsubscribe()
            self._unsubscribe = None
        if self._unsubscribe_connection is not None:
            self._unsubscribe_connection()
            self._unsubscribe_connection = None
        if self._cancel_mqtt_change is not None:
            self._cancel_mqtt_change()
            self._cancel_mqtt_change = None
