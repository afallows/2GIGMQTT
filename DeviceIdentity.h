#pragma once

#include <Arduino.h>

namespace DeviceIdentity {

void begin();
const String& macHex();
const String& shortSuffix();
const String& hostname();
const String& setupSsid();
const String& mqttDeviceId();
const String& displayName();
const String& legacyMqttDeviceId();
const char* firmwareBuild();  // "<date> <time>" this image was compiled
String firmwareString();      // "GC2_BRIDGE v0.9.3 (built <date> <time>)"

}  // namespace DeviceIdentity
