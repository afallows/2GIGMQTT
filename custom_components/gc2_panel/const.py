"""Constants for the GC2 Panel integration."""

from homeassistant.const import Platform

DOMAIN = "gc2_panel"
CONF_ROOT_TOPIC = "root_topic"
CONF_DEVICE_ID = "device_id"
TRANSPORT_SCHEMA = "gc2-mqtt-v1"

# Longest wait for the end of a Z-Wave command: 30 seconds in the bridge's
# queue, twice 3 for the panel's answer and 30 for the device, plus a margin.
ZWAVE_COMMAND_TIMEOUT = 75
# The same for a ping: 60 seconds in the queue and 40 for its result.
ZWAVE_PING_TIMEOUT = 110

PLATFORMS = (
    Platform.ALARM_CONTROL_PANEL,
    Platform.BINARY_SENSOR,
    Platform.BUTTON,
    Platform.CLIMATE,
    Platform.EVENT,
    Platform.LIGHT,
    Platform.LOCK,
    Platform.NUMBER,
    Platform.SELECT,
    Platform.SENSOR,
    Platform.SWITCH,
)
