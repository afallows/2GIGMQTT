#include "ZoneMemory.h"

#include <Preferences.h>

#include "AppConfig.h"
#include "Gc2ConsoleParser.h"

namespace {
constexpr char kNamespace[] = "gc2zones";

void zoneKey(char (&key)[5], uint8_t zone) {
    snprintf(key, sizeof(key), "z%02u", zone);
}
}  // namespace

void ZoneMemory::begin(bool showUnheard) {
    Preferences preferences;
    if (!preferences.begin(kNamespace, true)) return;
    uint8_t restored = 0;
    for (uint8_t zone = 1; zone < Gc2State::kMaxZones; ++zone) {
        char key[5];
        zoneKey(key, zone);
        if (!preferences.isKey(key)) continue;
        // "P|type|name" (read from the panel's table) or "L|type|name".
        const String saved = preferences.getString(key, "");
        const int split = saved.indexOf('|', 2);
        if (split < 0 || saved[1] != '|') continue;
        const String type = saved.substring(2, split);
        const String name = saved.substring(split + 1);
        state_.restoreZone(zone, type, name, saved[0] == 'P',
                           Gc2ConsoleParser::classifyZone(type, name),
                           showUnheard);
        ++restored;
    }
    preferences.end();
    Serial.print(F("[zones] Restored saved zones: "));
    Serial.println(restored);
}

void ZoneMemory::loop() {
    if (static_cast<int32_t>(millis() - nextCheckAt_) < 0) return;
    // One zone per pass spreads a full table of flash writes over a few
    // seconds so UART processing is never held up for long.
    for (uint8_t checked = 1; checked < Gc2State::kMaxZones; ++checked) {
        const uint8_t zone = nextZone_;
        nextZone_ = nextZone_ + 1 >= Gc2State::kMaxZones ? 1 : nextZone_ + 1;
        if (!state_.takeZoneMemoryChange(zone)) continue;
        save(zone);
        nextCheckAt_ = millis() + AppConfig::kZoneSaveSpacingMs;
        return;
    }
    nextCheckAt_ = millis() + AppConfig::kZoneSaveCheckMs;
}

void ZoneMemory::save(uint8_t number) {
    const Gc2ZoneSnapshot& zone = state_.zone(number);
    char key[5];
    zoneKey(key, number);
    Preferences preferences;
    if (!preferences.begin(kNamespace, false)) return;
    const bool deleted = zone.metadataKnown && !zone.discovered;
    if (deleted || (zone.name.isEmpty() && zone.zoneType.isEmpty())) {
        if (preferences.isKey(key)) preferences.remove(key);
    } else {
        const String value = String(zone.programmed ? 'P' : 'L') + '|' +
                             zone.zoneType + '|' + zone.name;
        // Unchanged values are not rewritten, to spare the flash.
        if (!preferences.isKey(key) ||
            preferences.getString(key, "") != value) {
            if (preferences.putString(key, value) != value.length()) {
                Serial.println(F("[zones] Could not save a zone."));
            }
        }
    }
    preferences.end();
}

void ZoneMemory::erase() {
    Preferences preferences;
    if (!preferences.begin(kNamespace, false)) return;
    preferences.clear();
    preferences.end();
}

void ZoneMemory::forget() {
    erase();
    state_.forgetZoneDescriptions();
}
