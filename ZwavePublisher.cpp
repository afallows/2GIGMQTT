#include "ZwavePublisher.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

namespace {
// Counters alone are no reason to publish the status any more often.
constexpr uint32_t kCounterIntervalMs = 60000;

// The longest message, a state with every property, is well inside the
// payload size, so cutting off at the end is only a safeguard.
class Writer {
  public:
    explicit Writer(ZwavePublisher::Message& message)
        : out_(message.payload), size_(sizeof(message.payload)) {
        out_[0] = '\0';
    }
    void print(const char* format, ...) {
        va_list arguments;
        va_start(arguments, format);
        const int written =
            vsnprintf(out_ + length_, size_ - length_, format, arguments);
        va_end(arguments);
        if (written > 0) length_ += static_cast<size_t>(written);
        if (length_ >= size_) length_ = size_ - 1;
    }
    // Names hold no control characters; see ZwaveDeviceRecord.
    void printEscaped(const char* text) {
        for (; *text != '\0'; ++text) {
            if (*text == '"' || *text == '\\') print("\\");
            print("%c", *text);
        }
    }

  private:
    char* out_;
    size_t size_;
    size_t length_ = 0;
};

const char* boolean(bool value) { return value ? "true" : "false"; }

void printValue(Writer& out, ZwaveProperty property, int16_t value) {
    char text[12];
    if (!zwaveValueText(property, value, text, sizeof(text))) {
        out.print("null");
        return;
    }
    switch (property) {
        case ZwaveProperty::On:
        case ZwaveProperty::Open:
            out.print("%s", boolean(value != 0));
            break;
        case ZwaveProperty::Level:
        case ZwaveProperty::Temperature:
        case ZwaveProperty::Heat:
        case ZwaveProperty::Cool:
            out.print("%s", text);
            break;
        case ZwaveProperty::Battery:
            out.print(value == kZwaveBatteryLow ? "\"%s\"" : "%s", text);
            break;
        default:
            out.print("\"%s\"", text);
            break;
    }
}

// Relays have a topic each. Nothing else has more than the one for the device.
uint8_t relayCount(const ZwaveDevice& device) {
    const bool relays = device.info.kind == ZwaveKind::Switch ||
                        device.info.kind == ZwaveKind::Dimmer;
    return relays && device.info.channels >= 2 ? device.info.channels : 0;
}

bool isPublished(const ZwaveDevice& device, uint8_t channel,
                 ZwaveProperty property) {
    if (channel == 0) return true;
    return channel <= relayCount(device) && property != ZwaveProperty::Battery;
}

uint8_t storedKind(const ZwaveDevice& device) {
    return static_cast<uint8_t>(static_cast<uint8_t>(device.info.kind) + 1);
}
}  // namespace

// ---- Messages ----

void ZwavePublisher::makeClear(Message& message) {
    static const char* const kTopics[] = {"config", "state", "availability"};
    if (clearStep_ < 3) {
        snprintf(message.topic, sizeof(message.topic), "zwave/%03u/%s",
                 clearNode_, kTopics[clearStep_]);
    } else {
        snprintf(message.topic, sizeof(message.topic), "zwave/%03u/%u/state",
                 clearNode_, clearStep_ - 2);
    }
    message.payload[0] = '\0';
    kind_ = Kind::Clear;
}

void ZwavePublisher::makeConfig(const ZwaveDevices& devices, uint8_t slot,
                                Message& message) {
    const ZwaveDeviceRecord& info = devices.deviceAt(slot)->info;
    snprintf(message.topic, sizeof(message.topic), "zwave/%03u/config",
             info.node);
    Writer out(message);
    out.print("{\"node\":%u,\"kind\":\"%s\",\"name\":\"", info.node,
              zwaveWord(info.kind));
    out.printEscaped(info.name);
    out.print("\",\"channels\":%u,\"security\":\"%s\",\"zone\":",
              info.channels, zwaveWord(info.security));
    if (info.zone == kZwaveZoneUnknown) {
        out.print("null");
    } else {
        out.print("%u", info.zone);
    }
    out.print(",\"controllable\":%s,\"capabilities\":{",
              boolean(info.controllable));
    static constexpr ZwaveProperty kSettable[] = {
        ZwaveProperty::Mode, ZwaveProperty::Fan, ZwaveProperty::Heat,
        ZwaveProperty::Cool};
    const char* separator = "";
    for (const ZwaveProperty property : kSettable) {
        const ZwaveCapabilityRecord* capability =
            info.kind == ZwaveKind::Thermostat
                ? devices.findCapability(info.node, 0, property)
                : nullptr;
        if (capability == nullptr) continue;
        out.print("%s\"%s\":", separator, zwaveWord(property));
        separator = ",";
        if (property == ZwaveProperty::Heat ||
            property == ZwaveProperty::Cool) {
            out.print("{\"min\":");
            printValue(out, property, capability->minimum);
            out.print(",\"max\":");
            printValue(out, property, capability->maximum);
            out.print(",\"step\":");
            printValue(out, property, capability->step);
            out.print("}");
            continue;
        }
        const char* comma = "[";
        for (uint8_t value = 0; value < 8; ++value) {
            if ((capability->values >> value & 1) == 0) continue;
            out.print("%s", comma);
            printValue(out, property, value);
            comma = ",";
        }
        out.print(*comma == '[' ? "[]" : "]");
    }
    out.print("}}");
    slot_ = slot;
    kind_ = Kind::Config;
}

// A transition is published with the value it recorded; the other values are
// the current ones.
void ZwavePublisher::makeState(const ZwaveDevices& devices, uint8_t slot,
                               uint8_t channel,
                               const ZwaveDevices::Transition* transition,
                               Message& message) {
    const ZwaveDevice& device = *devices.deviceAt(slot);
    if (channel == 0) {
        snprintf(message.topic, sizeof(message.topic), "zwave/%03u/state",
                 device.info.node);
    } else {
        snprintf(message.topic, sizeof(message.topic), "zwave/%03u/%u/state",
                 device.info.node, channel);
    }
    Writer out(message);
    out.print("{\"values\":{");
    const char* separator = "";
    for (uint8_t index = 0; index < ZwaveDevices::kMaxValues; ++index) {
        const ZwaveValue* value = devices.valueAt(index);
        if (value == nullptr || value->slot != slot ||
            value->channel != channel ||
            !isPublished(device, channel, value->property)) {
            continue;
        }
        const bool recorded =
            transition != nullptr && transition->property == value->property;
        out.print("%s\"%s\":{\"value\":", separator,
                  zwaveWord(value->property));
        printValue(out, value->property,
                   recorded ? transition->value : value->value);
        out.print(",\"source\":\"%s\"}",
                  zwaveWord(recorded ? transition->source : value->source));
        separator = ",";
    }
    out.print("}}");
    slot_ = slot;
    channel_ = channel;
    kind_ = Kind::State;
}

void ZwavePublisher::makeStatus(const ZwaveService& service,
                                Message& message) {
    static const char* const kSupport[] = {"null", "false", "true"};
    const Status now = currentStatus(service);
    snprintf(message.topic, sizeof(message.topic), "zwave/status");
    Writer out(message);
    out.print("{\"supported\":%s,\"available\":%s,\"control\":%s,"
              "\"interface\":%u,\"panel_build\":%lu,\"nodes\":[",
              kSupport[static_cast<uint8_t>(now.support)],
              boolean(now.available), boolean(now.control), now.version,
              static_cast<unsigned long>(now.build));
    uint8_t count = 0;
    for (uint8_t node = 1; node <= kZwaveMaxNode; ++node) {
        if (!isListed(service.devices(), node)) continue;
        out.print(count++ == 0 ? "%u" : ",%u", node);
    }
    out.print("],\"device_count\":%u,\"lists\":%lu,\"damaged_records\":%lu,"
              "\"lost_pushes\":%lu}",
              count, static_cast<unsigned long>(now.lists),
              static_cast<unsigned long>(now.damaged),
              static_cast<unsigned long>(now.lostPushes));
    kind_ = Kind::Status;
}

// ---- Order ----

void ZwavePublisher::reset() {
    memset(configRevision_, 0, sizeof(configRevision_));
    memset(reachableRevision_, 0, sizeof(reachableRevision_));
    memset(valueRevision_, 0, sizeof(valueRevision_));
    for (Node& node : nodes_) {
        node.listed = false;
        node.offline = false;
    }
    // Changes from before the break would look like new ones. The current
    // state is published anyway.
    dropTransitions_ = true;
    statusPublished_ = false;
    nodesChanged_ = false;
    nodeCleared_ = false;
    complete_ = false;
    clearStep_ = 0;
    statesDue_ = false;
    kind_ = Kind::None;
}

ZwavePublisher::Status ZwavePublisher::currentStatus(
    const ZwaveService& service) {
    const ZwaveDevices& devices = service.devices();
    return Status{service.support(),        service.available(),
                  service.controllable(),   devices.hello().version,
                  devices.hello().build,    devices.listCount(),
                  service.damagedCount(),   devices.lostPushCount()};
}

bool ZwavePublisher::statusUrgent(const Status& now) const {
    return !statusPublished_ || now.support != status_.support ||
           now.available != status_.available ||
           now.control != status_.control || now.version != status_.version ||
           now.build != status_.build;
}

bool ZwavePublisher::next(ZwaveService& service, uint32_t nowMs,
                          Message& message) {
    kind_ = Kind::None;
    if (clearNode_ != 0) {
        makeClear(message);
        return true;
    }
    ZwaveDevices& devices = service.devices();
    if (dropTransitions_) {
        ZwaveDevices::Transition transition;
        while (devices.peekTransition(transition)) devices.popTransition();
        dropTransitions_ = false;
    }
    if (nextRemoval(devices, message)) return true;

    // Bad news at once. Good news only after all nodes, below: a reader
    // removes the devices that an available bridge does not list.
    const Status now = currentStatus(service);
    if (!now.available) complete_ = false;
    if ((!now.available && statusUrgent(now)) ||
        (now.available && nodeCleared_ && complete_)) {
        makeStatus(service, message);
        return true;
    }
    if (nextTransition(devices, message) ||
        nextReport(service.control(), message)) {
        return true;
    }
    // Every record of a page that is being read can change the config.
    if (devices.waiting()) return false;
    if (now.available && nextMissing(service, nowMs, message)) return true;
    if (nextDevice(devices, message)) return true;
    complete_ = now.available;
    const bool counted = now.lists != status_.lists ||
                         now.damaged != status_.damaged ||
                         now.lostPushes != status_.lostPushes;
    if (!statusUrgent(now) && !nodesChanged_ &&
        !(counted && nowMs - statusMs_ >= kCounterIntervalMs)) {
        return false;
    }
    makeStatus(service, message);
    return true;
}

bool ZwavePublisher::nextFarewell(const ZwaveService& service,
                                  Message& message) {
    kind_ = Kind::None;
    if (nextReport(service.control(), message)) return true;
    const Status now = currentStatus(service);
    if (now.available || !statusUrgent(now)) return false;
    makeStatus(service, message);
    return true;
}

// The node is gone, or its number belongs to another kind of device. A relay
// device that reports one channel for a while keeps its topics.
bool ZwavePublisher::mustClear(const ZwaveDevices& devices,
                               uint8_t node) const {
    if (nodes_[node].kind == 0) return false;
    const ZwaveDevice* device = devices.findDevice(node);
    return device == nullptr || storedKind(*device) != nodes_[node].kind;
}

// A node that the panel has not listed yet keeps its place, until it is sure
// that it is gone: a reader would delete the device, with its settings.
bool ZwavePublisher::isListed(const ZwaveDevices& devices,
                              uint8_t node) const {
    return nodes_[node].listed ||
           (nodes_[node].remembered && node != clearNode_ &&
            (devices.findDevice(node) == nullptr || !mustClear(devices, node)));
}

// Devices that went away while the bridge was off. One list can lack a device,
// as when the panel is still starting, so it takes two in a row. Until then
// their old values must not pass for current ones.
bool ZwavePublisher::nextMissing(ZwaveService& service, uint32_t nowMs,
                                 Message& message) {
    const ZwaveDevices& devices = service.devices();
    for (uint8_t node = 1; node <= kZwaveMaxNode; ++node) {
        if (!mustClear(devices, node)) continue;
        const bool replaced = devices.findDevice(node) != nullptr;
        if (replaced || devices.completeListsInRow() >= 2) {
            startClear(devices, node);
            makeClear(message);
            return true;
        }
        if (devices.completeListsInRow() == 1 &&
            askedList_ != devices.listCount()) {
            askedList_ = devices.listCount();
            service.listSoon(nowMs);
        }
        if (nodes_[node].offline) continue;
        snprintf(message.topic, sizeof(message.topic),
                 "zwave/%03u/availability", node);
        snprintf(message.payload, sizeof(message.payload), "offline");
        missingNode_ = node;
        kind_ = Kind::Missing;
        return true;
    }
    return false;
}

void ZwavePublisher::startClear(const ZwaveDevices& devices, uint8_t node) {
    clearNode_ = node;
    clearStep_ = 0;
    nodesChanged_ = true;
    nodeCleared_ = true;
    nodes_[node].listed = false;
    for (uint8_t slot = 0; slot < ZwaveDevices::kMaxDevices; ++slot) {
        const ZwaveDevice* device = devices.deviceAt(slot);
        if (device == nullptr || device->info.node != node) continue;
        configRevision_[slot] = 0;
        reachableRevision_[slot] = 0;
    }
}

bool ZwavePublisher::nextRemoval(ZwaveDevices& devices, Message& message) {
    uint8_t node;
    uint8_t highestChannel;
    while (devices.peekRemoved(node, highestChannel)) {
        devices.popRemoved();
        if (!mustClear(devices, node)) continue;
        startClear(devices, node);
        makeClear(message);
        return true;
    }
    return false;
}

bool ZwavePublisher::nextTransition(ZwaveDevices& devices, Message& message) {
    ZwaveDevices::Transition transition;
    while (devices.peekTransition(transition)) {
        const ZwaveDevice* device = devices.deviceAt(transition.slot);
        // A device that is not announced yet gets its current state then.
        const bool known =
            device != nullptr &&
            nodes_[transition.node].kind == storedKind(*device);
        for (uint8_t index = 0; known && index < ZwaveDevices::kMaxValues;
             ++index) {
            const ZwaveValue* value = devices.valueAt(index);
            if (value == nullptr || value->node != transition.node ||
                value->channel != transition.channel ||
                value->property != transition.property ||
                !isPublished(*device, value->channel, value->property)) {
                continue;
            }
            makeState(devices, transition.slot, transition.channel,
                      &transition, message);
            value_ = index;
            kind_ = Kind::Transition;
            return true;
        }
        devices.popTransition();
    }
    return false;
}

bool ZwavePublisher::nextReport(const ZwaveControl& control,
                                Message& message) {
    ZwaveControl::Report report;
    if (!control.peekReport(report)) return false;
    const bool ping = report.property == ZwaveProperty::Ping;
    snprintf(message.topic, sizeof(message.topic), "zwave/%s_status",
             ping ? "ping" : "command");
    Writer out(message);
    out.print("{\"request_id\":\"%s\",\"node\":%u,", report.requestId,
              report.node);
    if (!ping) {
        out.print("\"channel\":%u,\"property\":\"%s\",", report.channel,
                  report.property == ZwaveProperty::Unknown
                      ? ""
                      : zwaveWord(report.property));
    }
    out.print("\"status\":\"%s\",\"reason\":\"%s\"}",
              ping && report.status == ZwaveStatus::Done
                  ? "answered"
                  : zwaveWord(report.status),
              zwaveWord(report.failure));
    kind_ = Kind::Report;
    return true;
}

bool ZwavePublisher::nextDevice(const ZwaveDevices& devices,
                                Message& message) {
    if (statesDue_ && devices.deviceAt(statesSlot_) == nullptr) {
        statesDue_ = false;
    }
    if (statesDue_) {
        makeState(devices, statesSlot_, statesChannel_, nullptr, message);
        return true;
    }
    for (uint8_t slot = 0; slot < ZwaveDevices::kMaxDevices; ++slot) {
        const ZwaveDevice* device = devices.deviceAt(slot);
        if (device == nullptr) continue;
        const uint8_t node = device->info.node;
        if (configRevision_[slot] != device->configRevision) {
            if (mustClear(devices, node)) {
                startClear(devices, node);
                makeClear(message);
            } else {
                makeConfig(devices, slot, message);
            }
            return true;
        }
        if (reachableRevision_[slot] != device->reachableRevision) {
            snprintf(message.topic, sizeof(message.topic),
                     "zwave/%03u/availability", node);
            snprintf(message.payload, sizeof(message.payload), "%s",
                     device->info.reachable == ZwaveReachable::No ? "offline"
                                                                  : "online");
            slot_ = slot;
            kind_ = Kind::Availability;
            return true;
        }
    }
    for (uint8_t index = 0; index < ZwaveDevices::kMaxValues; ++index) {
        const ZwaveValue* value = devices.valueAt(index);
        if (value == nullptr || valueRevision_[index] == value->revision) {
            continue;
        }
        if (isPublished(*devices.deviceAt(value->slot), value->channel,
                        value->property)) {
            makeState(devices, value->slot, value->channel, nullptr, message);
            return true;
        }
        valueRevision_[index] = value->revision;
    }
    return false;
}

// ---- Published ----

void ZwavePublisher::listIfComplete(const ZwaveDevices& devices) {
    const ZwaveDevice* device = devices.deviceAt(slot_);
    if (device == nullptr || (statesDue_ && statesSlot_ == slot_) ||
        configRevision_[slot_] != device->configRevision ||
        reachableRevision_[slot_] != device->reachableRevision ||
        nodes_[device->info.node].listed) {
        return;
    }
    nodes_[device->info.node].listed = true;
    nodes_[device->info.node].remembered = false;
    nodesChanged_ = true;
}

void ZwavePublisher::published(ZwaveService& service, uint32_t nowMs) {
    ZwaveDevices& devices = service.devices();
    const ZwaveDevice* device = devices.deviceAt(slot_);
    switch (kind_) {
        case Kind::None: break;
        case Kind::Clear: {
            Node& node = nodes_[clearNode_];
            if (++clearStep_ < 3 + node.channels) break;
            node = Node{};
            clearNode_ = 0;
            memoryChanged_ = true;
            break;
        }
        case Kind::Transition: {
            // Also when the value has changed again since: that change is
            // still to come, or is found by its revision.
            ZwaveDevices::Transition transition;
            if (!devices.peekTransition(transition)) break;
            valueRevision_[value_] = transition.revision;
            devices.popTransition();
            break;
        }
        case Kind::Report: service.control().popReport(); break;
        case Kind::Config: {
            if (device == nullptr) break;
            configRevision_[slot_] = device->configRevision;
            statesDue_ = true;
            statesSlot_ = slot_;
            statesChannel_ = 0;
            Node& node = nodes_[device->info.node];
            const uint8_t relays = relayCount(*device);
            if (node.kind != storedKind(*device) || node.channels < relays) {
                node.kind = storedKind(*device) & 0x0F;
                if (node.channels < relays) node.channels = relays;
                memoryChanged_ = true;
            }
            break;
        }
        case Kind::State:
            if (device == nullptr) break;
            for (uint8_t index = 0; index < ZwaveDevices::kMaxValues;
                 ++index) {
                const ZwaveValue* value = devices.valueAt(index);
                if (value != nullptr && value->slot == slot_ &&
                    value->channel == channel_) {
                    valueRevision_[index] = value->revision;
                }
            }
            if (statesDue_ && statesSlot_ == slot_ &&
                statesChannel_ == channel_ &&
                ++statesChannel_ > relayCount(*device)) {
                statesDue_ = false;
            }
            listIfComplete(devices);
            break;
        case Kind::Availability:
            if (device == nullptr) break;
            reachableRevision_[slot_] = device->reachableRevision;
            listIfComplete(devices);
            break;
        case Kind::Missing: nodes_[missingNode_].offline = true; break;
        case Kind::Status:
            status_ = currentStatus(service);
            statusPublished_ = true;
            statusMs_ = nowMs;
            nodesChanged_ = false;
            nodeCleared_ = false;
            break;
    }
    kind_ = Kind::None;
}

// ---- Memory ----

void ZwavePublisher::restoreMemory(const uint8_t* data, size_t length) {
    for (size_t index = 0; index + 3 <= length; index += 3) {
        const uint8_t node = data[index];
        const uint8_t kind = data[index + 1];
        const uint8_t channels = data[index + 2];
        if (node == 0 || node > kZwaveMaxNode || kind == 0 ||
            kind > static_cast<uint8_t>(ZwaveKind::Other) + 1 ||
            channels > kZwaveMaxChannel) {
            continue;
        }
        nodes_[node].kind = kind & 0x0F;
        nodes_[node].channels = channels;
        nodes_[node].remembered = true;
    }
}

size_t ZwavePublisher::saveMemory(uint8_t (&data)[kMemorySize]) const {
    size_t length = 0;
    for (uint8_t node = 1; node <= kZwaveMaxNode; ++node) {
        if (nodes_[node].kind == 0 || length + 3 > kMemorySize) continue;
        data[length++] = node;
        data[length++] = nodes_[node].kind;
        data[length++] = nodes_[node].channels;
    }
    return length;
}

bool ZwavePublisher::takeMemoryChange() {
    const bool changed = memoryChanged_;
    memoryChanged_ = false;
    return changed;
}
