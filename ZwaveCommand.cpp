#include "ZwaveCommand.h"

#include <stdio.h>

namespace {
ZwaveCheck checkPanel(const ZwaveDevices& devices) {
    if (!devices.ready() || !devices.listKnown()) return ZwaveCheck::NotReady;
    return devices.hello().control ? ZwaveCheck::Ok : ZwaveCheck::Control;
}

bool canSet(ZwaveKind kind, ZwaveProperty property) {
    switch (kind) {
        case ZwaveKind::Switch: return property == ZwaveProperty::On;
        case ZwaveKind::Dimmer: return property == ZwaveProperty::Level;
        case ZwaveKind::Lock: return property == ZwaveProperty::Lock;
        case ZwaveKind::Thermostat:
            return property == ZwaveProperty::Mode ||
                   property == ZwaveProperty::Fan ||
                   property == ZwaveProperty::Heat ||
                   property == ZwaveProperty::Cool;
        default: return false;
    }
}

// A limit the panel does not know is left for the panel to check.
bool isSetpoint(const ZwaveCapabilityRecord& limits, int16_t value) {
    if (value == kZwaveUnknown) return false;
    const bool minimumKnown = limits.minimum != kZwaveUnknown;
    if (minimumKnown && value < limits.minimum) return false;
    if (limits.maximum != kZwaveUnknown && value > limits.maximum) return false;
    const int base = minimumKnown ? limits.minimum : 0;
    return limits.step <= 0 || (value - base) % limits.step == 0;
}

ZwaveCheck checkValue(const ZwaveDevices& devices, uint8_t node,
                      uint8_t channel, ZwaveProperty property, int16_t value) {
    bool good = false;
    switch (property) {
        case ZwaveProperty::On:
            good = value == 0 || value == 1;
            break;
        case ZwaveProperty::Level:
            good = value >= 0 && value <= 99;
            break;
        case ZwaveProperty::Lock:
            // Jammed is a state, not something to ask for.
            good = value == kZwaveLocked || value == kZwaveUnlocked;
            break;
        default: {
            const ZwaveCapabilityRecord* capability =
                devices.findCapability(node, channel, property);
            if (capability == nullptr) return ZwaveCheck::Property;
            if (property == ZwaveProperty::Heat ||
                property == ZwaveProperty::Cool) {
                good = isSetpoint(*capability, value);
            } else {
                good = value >= 0 && value < 8 &&
                       (capability->values >> value & 1) != 0;
            }
            break;
        }
    }
    return good ? ZwaveCheck::Ok : ZwaveCheck::Value;
}

ZwaveCheck checkDevice(const ZwaveDevices& devices, const ZwaveDevice& device,
                       uint8_t channel, ZwaveProperty property,
                       int16_t value) {
    const uint8_t node = device.info.node;
    if (!device.info.controllable) return ZwaveCheck::Control;
    if (!canSet(device.info.kind, property)) return ZwaveCheck::Property;
    const bool relay =
        property == ZwaveProperty::On || property == ZwaveProperty::Level;
    if (channel != 0) {
        if (device.info.channels < 2 ||
            devices.findValue(node, channel, property) == nullptr) {
            return ZwaveCheck::Node;
        }
    } else if (relay && device.info.channels >= 2) {
        // Channel 0 would leave it to the device which relays move.
        return ZwaveCheck::Property;
    }
    return checkValue(devices, node, channel, property, value);
}
}  // namespace

const char* zwaveWord(ZwaveCheck check) {
    switch (check) {
        case ZwaveCheck::Ok: return "ok";
        case ZwaveCheck::NotReady: return "not_ready";
        case ZwaveCheck::Control: return "no_control";
        case ZwaveCheck::Node: return "node";
        case ZwaveCheck::Property: return "prop";
        case ZwaveCheck::Value: return "value";
        case ZwaveCheck::Clock: return "no_clock";
        case ZwaveCheck::Id: break;
    }
    return "args";
}

bool buildZwaveStep(const ZwaveStep& step, char (&line)[kZwaveCommandSize]) {
    line[0] = '\0';
    const bool nodeGood = step.node >= 1 && step.node <= kZwaveMaxNode;
    switch (step.kind) {
        case ZwaveStepKind::None:
            return false;
        case ZwaveStepKind::Hello:
            snprintf(line, sizeof(line), "zwb_hello");
            return true;
        case ZwaveStepKind::Push:
            snprintf(line, sizeof(line), "zwb_push 1");
            return true;
        case ZwaveStepKind::List:
        case ZwaveStepKind::Get:
            if (!nodeGood) return false;
            snprintf(line, sizeof(line), "%s %u",
                     step.kind == ZwaveStepKind::List ? "zwb_list" : "zwb_get",
                     step.node);
            return true;
    }
    return false;
}

ZwaveCheck buildZwavePoll(const ZwaveDevices& devices, uint8_t node,
                          char (&line)[kZwaveCommandSize]) {
    line[0] = '\0';
    const ZwaveCheck panel = checkPanel(devices);
    if (panel != ZwaveCheck::Ok) return panel;
    if (devices.findDevice(node) == nullptr) return ZwaveCheck::Node;
    snprintf(line, sizeof(line), "zwb_poll %u", node);
    return ZwaveCheck::Ok;
}

ZwaveCheck buildZwaveSet(const ZwaveDevices& devices, uint32_t nowMs,
                         uint16_t id, uint8_t node, uint8_t channel,
                         ZwaveProperty property, int16_t value,
                         char (&line)[kZwaveCommandSize]) {
    line[0] = '\0';
    if (id == 0 || id > kZwaveMaxCommandId) return ZwaveCheck::Id;
    const ZwaveCheck panel = checkPanel(devices);
    if (panel != ZwaveCheck::Ok) return panel;
    const ZwaveDevice* device = devices.findDevice(node);
    if (device == nullptr) return ZwaveCheck::Node;
    const ZwaveCheck check =
        property == ZwaveProperty::Ping
            ? (devices.hello().ping ? ZwaveCheck::Ok : ZwaveCheck::Control)
            : checkDevice(devices, *device, channel, property, value);
    if (check != ZwaveCheck::Ok) return check;

    uint32_t uptime;
    if (!devices.uptime(nowMs, uptime)) return ZwaveCheck::Clock;
    char text[12];
    if (!zwaveValueText(property, value, text, sizeof(text))) {
        return ZwaveCheck::Value;
    }
    const int length = snprintf(
        line, sizeof(line), "zwb_set %u %u %u %s %s %lu", id, node, channel,
        zwaveWord(property), text,
        static_cast<unsigned long>(uptime + kZwaveCommandLifeSeconds));
    snprintf(line + length, sizeof(line) - length, " *%04X",
             zwaveCrc16(line, static_cast<size_t>(length)));
    return ZwaveCheck::Ok;
}
