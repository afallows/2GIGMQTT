#include "ZwaveDevices.h"

#include <string.h>

#include <new>

// One block, allocated when the panel first answers hello: most bridges are
// on panels without this interface and should not pay for it.
struct ZwaveDevices::Storage {
    ZwaveDevice devices[kMaxDevices];
    ZwaveValue values[kMaxValues];
    ZwaveCapability capabilities[kMaxCapabilities];
    Transition transitions[kMaxQueuedTransitions];
    uint8_t firstTransition;
    uint8_t transitionCount;
    // Per node, 0 or the highest channel + 1. Kept apart from the slots, which
    // can be taken again before the removal is published.
    uint8_t removed[kZwaveMaxNode + 1];
};

namespace {
// Lists the table may ask for by itself before the next regular one. Keeps a
// panel that never answers properly from being read without end.
constexpr uint8_t kMaxAutomaticLists = 2;
// The regular list refreshes the uptime every ten minutes.
constexpr uint32_t kUptimeMaxAgeMs = 30UL * 60UL * 1000UL;
// Sequence numbers run from 1 to this and start again at 1.
constexpr uint32_t kSequenceCount = 65535;

// Steps from one sequence number to a later one. More than half the range
// means that it is really an earlier one.
uint16_t sequenceDistance(uint16_t from, uint16_t to) {
    return static_cast<uint16_t>((to + kSequenceCount - from) %
                                 kSequenceCount);
}

bool isAhead(uint16_t distance) {
    return distance != 0 && distance <= kSequenceCount / 2;
}

// A multi-relay device has no switch for all relays together.
bool isWholeDeviceSwitch(const ZwaveDeviceRecord& info, uint8_t channel,
                         ZwaveProperty property) {
    return info.channels >= 2 && channel == 0 &&
           (property == ZwaveProperty::On || property == ZwaveProperty::Level);
}

bool sameConfig(const ZwaveDeviceRecord& left, const ZwaveDeviceRecord& right) {
    return left.security == right.security && left.zone == right.zone &&
           left.controllable == right.controllable &&
           strcmp(left.name, right.name) == 0;
}

bool sameCapability(const ZwaveCapabilityRecord& left,
                    const ZwaveCapabilityRecord& right) {
    return left.values == right.values && left.minimum == right.minimum &&
           left.maximum == right.maximum && left.step == right.step;
}
}  // namespace

size_t ZwaveDevices::storageSize() {
    return sizeof(Storage);
}

void ZwaveDevices::release() {
    delete storage_;
    storage_ = nullptr;
    request_ = ZwaveStepKind::None;
    page_ = 0;
    helloWanted_ = false;
    pushWanted_ = false;
    listWanted_ = false;
    listKnown_ = false;
}

uint32_t ZwaveDevices::newRevision() {
    if (++revision_ == 0) revision_ = 1;
    return revision_;
}

// ---- Commands to send ----

ZwaveStep ZwaveDevices::nextStep() const {
    if (storage_ == nullptr || waiting()) return {ZwaveStepKind::None, 0};
    if (helloWanted_) return {ZwaveStepKind::Hello, 0};
    if (pushWanted_) return {ZwaveStepKind::Push, 0};
    if (page_ != 0) return {ZwaveStepKind::List, page_};
    if (listWanted_) return {ZwaveStepKind::List, 1};
    for (const ZwaveDevice& device : storage_->devices) {
        if (device.used && device.needsGet) {
            return {ZwaveStepKind::Get, device.info.node};
        }
    }
    return {ZwaveStepKind::None, 0};
}

void ZwaveDevices::begin(const ZwaveStep& step, uint32_t nowMs) {
    if (storage_ == nullptr || step.kind == ZwaveStepKind::None) return;
    request_ = step.kind;
    requestNode_ = step.node;
    lastRecordMs_ = nowMs;
    received_ = 0;
    if (step.kind == ZwaveStepKind::Hello) helloWanted_ = false;
    if (step.kind == ZwaveStepKind::Push) pushWanted_ = false;
    const bool newList = step.kind == ZwaveStepKind::List && page_ == 0;
    if (newList) {
        page_ = step.node;
        listWanted_ = false;
        pageRetried_ = false;
        // A page left over from a list that was dropped is not a whole list.
        listExact_ = step.node == 1;
        listRead_ = listExact_;
        for (ZwaveValue& value : storage_->values) value.heard = false;
        for (ZwaveCapability& capability : storage_->capabilities) {
            capability.heard = false;
        }
    }
    for (ZwaveDevice& device : storage_->devices) {
        device.inRequest = false;
        device.received = 0;
        if (newList) device.heard = false;
        // The list reads every device anyway.
        if (newList || (step.kind == ZwaveStepKind::Get &&
                        device.info.node == step.node)) {
            device.needsGet = false;
        }
    }
}

bool ZwaveDevices::checkTimeout(uint32_t nowMs) {
    if (!waiting() || nowMs - lastRecordMs_ < kAnswerTimeoutMs) return false;
    const ZwaveStepKind request = request_;
    request_ = ZwaveStepKind::None;
    switch (request) {
        case ZwaveStepKind::Hello:
            // Push and list work without it; tried again with the next
            // regular list.
            helloMissed_ = true;
            break;
        case ZwaveStepKind::List:
            if (pageRetried_) {
                abandonList();
            } else {
                pageRetried_ = true;
            }
            break;
        case ZwaveStepKind::Get:
            finishGet(false);
            break;
        default:
            // A lost answer to push shows in the next end record.
            break;
    }
    return true;
}

void ZwaveDevices::requestList() {
    if (storage_ == nullptr) return;
    automaticLists_ = 0;
    if (page_ == 0) listWanted_ = true;
    if (helloMissed_) helloWanted_ = true;
    helloMissed_ = false;
}

bool ZwaveDevices::repeatList() {
    if (automaticLists_ >= kMaxAutomaticLists) return false;
    ++automaticLists_;
    listWanted_ = true;
    return true;
}

ZwaveDevice* ZwaveDevices::usedDevice(uint8_t node) const {
    const int slot = slotOf(node);
    return slot < 0 ? nullptr : &storage_->devices[slot];
}

void ZwaveDevices::requestGet(uint8_t node) {
    ZwaveDevice* device = usedDevice(node);
    if (device != nullptr) device->needsGet = true;
}

void ZwaveDevices::pingSent(uint8_t node, uint32_t nowMs) {
    ZwaveDevice* device = usedDevice(node);
    if (device == nullptr) return;
    device->pinged = true;
    device->pingMs = nowMs;
}

void ZwaveDevices::pingLeftOpen(uint8_t node) {
    ZwaveDevice* device = usedDevice(node);
    if (device != nullptr) device->pinged = device->pingOpen = true;
}

void ZwaveDevices::pollSent(uint8_t node, uint32_t nowMs) {
    ZwaveDevice* device = usedDevice(node);
    if (device == nullptr) return;
    device->polled = true;
    device->pollMs = nowMs;
    device->pollWanted = false;
}

bool ZwaveDevices::pingedJustNow(uint8_t node) const {
    const ZwaveDevice* device = usedDevice(node);
    return device != nullptr && device->pinged;
}

void ZwaveDevices::pingAnswered(uint8_t node) {
    ZwaveDevice* device = usedDevice(node);
    if (device != nullptr && !device->polled) device->pollWanted = true;
}

uint8_t ZwaveDevices::nodeToPoll() const {
    if (storage_ == nullptr) return 0;
    for (const ZwaveDevice& device : storage_->devices) {
        if (device.pollWanted && !device.polled &&
            device.info.reachable != ZwaveReachable::No) {
            return device.info.node;
        }
    }
    return 0;
}

void ZwaveDevices::checkTimes(uint32_t nowMs, uint32_t openPingMs) {
    if (storage_ == nullptr) return;
    for (ZwaveDevice& device : storage_->devices) {
        if (nowMs - device.pingMs >= (device.pingOpen ? openPingMs : kPingMs)) {
            device.pinged = device.pingOpen = false;
        }
        if (nowMs - device.pollMs >= kPollIntervalMs) device.polled = false;
    }
}

void ZwaveDevices::refuseLock(uint8_t node) {
    ZwaveDevice* found = usedDevice(node);
    if (found == nullptr) return;
    ZwaveDevice& device = *found;
    if (device.info.kind != ZwaveKind::Lock || device.refused) return;
    device.refused = true;
    device.refusedSecurity = device.info.security;
    if (!device.info.controllable) return;
    device.info.controllable = false;
    device.configRevision = newRevision();
}

bool ZwaveDevices::uptime(uint32_t nowMs, uint32_t& seconds) const {
    const uint32_t age = nowMs - uptimeAtMs_;
    if (storage_ == nullptr || age > kUptimeMaxAgeMs) return false;
    seconds = uptime_ + age / 1000;
    return true;
}

// ---- Records ----

ZwaveDevices::Outcome ZwaveDevices::apply(const ZwaveRecord& record,
                                          uint32_t nowMs) {
    if (record.type == ZwaveRecordType::Hello) {
        return applyHello(record.hello, nowMs);
    }
    if (storage_ == nullptr) return Outcome::Ignored;
    if (record.sequence != 0) {
        noteSequence(record.sequence);
    } else if (record.type == ZwaveRecordType::Device ||
               record.type == ZwaveRecordType::Capability ||
               record.type == ZwaveRecordType::State) {
        lastRecordMs_ = nowMs;
    }
    switch (record.type) {
        case ZwaveRecordType::Device:
            return applyDevice(record.device, record.sequence, nowMs);
        case ZwaveRecordType::Capability:
            return applyCapability(record.capability, record.sequence);
        case ZwaveRecordType::State:
            return applyState(record.state, record.sequence);
        case ZwaveRecordType::Removed: {
            const int slot = slotOf(record.removed.node);
            if (slot < 0) return Outcome::Ignored;
            removeDevice(static_cast<uint8_t>(slot));
            return Outcome::Applied;
        }
        case ZwaveRecordType::Push:
            if (request_ == ZwaveStepKind::Push) {
                request_ = ZwaveStepKind::None;
            }
            noteLastSequence(record.push.lastSequence);
            return Outcome::Applied;
        case ZwaveRecordType::End:
            return applyEnd(record.end, nowMs);
        default:
            return Outcome::Ignored;
    }
}

// A skipped number is a change that never arrived.
void ZwaveDevices::noteSequence(uint16_t sequence) {
    const uint16_t distance = sequenceDistance(lastSequence_, sequence);
    if (sequenceKnown_ && distance > 1) {
        lostPushes_ += isAhead(distance) ? distance - 1 : 1;
        listWanted_ = true;
    }
    lastSequence_ = sequence;
    sequenceKnown_ = true;
}

void ZwaveDevices::noteLastSequence(uint16_t sequence) {
    const uint16_t distance = sequenceDistance(lastSequence_, sequence);
    if (sequenceKnown_) {
        // Behind is normal: a change was pushed while this was being printed.
        if (!isAhead(distance)) return;
        lostPushes_ += distance;
        listWanted_ = true;
    }
    lastSequence_ = sequence;
    sequenceKnown_ = true;
}

ZwaveDevices::Outcome ZwaveDevices::applyHello(const ZwaveHelloRecord& hello,
                                               uint32_t nowMs) {
    const bool first = storage_ == nullptr;
    if (first) {
        storage_ = new (std::nothrow) Storage();
        if (storage_ == nullptr) return Outcome::NoMemory;
    }
    const bool restarted = !first && hello.boot != hello_.boot;
    hello_ = hello;
    uptime_ = hello.uptime;
    uptimeAtMs_ = nowMs;
    if (first || restarted) {
        restart();
        // Numbers start at 1 after a panel restart. After a bridge restart
        // the panel may be at any number.
        sequenceKnown_ = restarted;
        lastSequence_ = 0;
    } else if (request_ == ZwaveStepKind::Hello) {
        request_ = ZwaveStepKind::None;
    }
    helloWanted_ = false;
    helloMissed_ = false;
    return first || restarted ? Outcome::Resync : Outcome::Applied;
}

// The values stay until the new list corrects them. Lists from before the
// restart must not help to remove a device.
void ZwaveDevices::restart() {
    request_ = ZwaveStepKind::None;
    page_ = 0;
    pushWanted_ = true;
    listWanted_ = true;
    listKnown_ = false;
    listRead_ = false;
    automaticLists_ = 0;
    completeLists_ = 0;
    clearMissed();
    for (ZwaveDevice& device : storage_->devices) {
        device.refused = false;
        device.pollWanted = false;
        device.pinged = device.pingOpen = false;
    }
}

ZwaveDevices::Outcome ZwaveDevices::applyEnd(const ZwaveEndRecord& end,
                                             uint32_t nowMs) {
    uptime_ = end.uptime;
    uptimeAtMs_ = nowMs;
    if (end.boot != hello_.boot) {
        // The build may have changed too, so nothing is controlled before a
        // new hello.
        hello_.boot = end.boot;
        hello_.control = false;
        restart();
        helloWanted_ = true;
        sequenceKnown_ = true;
        lastSequence_ = end.lastSequence;
        return Outcome::Resync;
    }
    noteLastSequence(end.lastSequence);

    // Otherwise it answers a command typed on the console, or one given up.
    const bool page = request_ == ZwaveStepKind::List && end.node == 0;
    const bool get =
        request_ == ZwaveStepKind::Get && end.node == requestNode_;
    if (page || get) request_ = ZwaveStepKind::None;
    if (!end.push && !pushWanted_ && automaticLists_ < kMaxAutomaticLists) {
        // Changes were missed for an unknown time: start over with push on.
        pushWanted_ = true;
        if (page) page_ = 0;
        repeatList();
        if (page) return Outcome::Applied;
    }
    if (page) finishPage(end);
    if (get) finishGet(received_ == end.count);
    // A panel that keeps push off must not restart the list for ever.
    if (page && page_ == 0 && listExact_ && end.push) automaticLists_ = 0;
    return Outcome::Applied;
}

int ZwaveDevices::slotOf(uint8_t node) const {
    if (storage_ == nullptr) return -1;
    for (uint8_t slot = 0; slot < kMaxDevices; ++slot) {
        const ZwaveDevice& device = storage_->devices[slot];
        if (device.used && device.info.node == node) return slot;
    }
    return -1;
}

int ZwaveDevices::addDevice(uint8_t node) {
    for (uint8_t slot = 0; slot < kMaxDevices; ++slot) {
        ZwaveDevice& device = storage_->devices[slot];
        if (device.used) continue;
        device = ZwaveDevice{};
        device.used = true;
        device.info.node = node;
        device.needsGet = true;
        return slot;
    }
    return -1;
}

ZwaveDevice* ZwaveDevices::deviceFor(uint8_t node, bool create) {
    int slot = slotOf(node);
    if (slot < 0 && create) slot = addDevice(node);
    if (slot < 0) return nullptr;
    ZwaveDevice& device = storage_->devices[slot];
    device.heard = true;
    device.missedLists = 0;
    return &device;
}

// Node 0 finds a free entry, when channel is 0 and property is On.
ZwaveValue* ZwaveDevices::valueOf(uint8_t node, uint8_t channel,
                                  ZwaveProperty property) {
    for (ZwaveValue& value : storage_->values) {
        if (value.node == node && value.channel == channel &&
            value.property == property) {
            return &value;
        }
    }
    return nullptr;
}

ZwaveCapability* ZwaveDevices::capabilityOf(uint8_t node, uint8_t channel,
                                            ZwaveProperty property) {
    for (ZwaveCapability& capability : storage_->capabilities) {
        if (capability.info.node == node &&
            capability.info.channel == channel &&
            capability.info.property == property) {
            return &capability;
        }
    }
    return nullptr;
}

// Pushed records can arrive in the middle of a page but are not part of it.
bool ZwaveDevices::belongsToRequest(uint8_t node, uint16_t sequence) const {
    return sequence == 0 &&
           (request_ == ZwaveStepKind::List ||
            (request_ == ZwaveStepKind::Get && node == requestNode_));
}

// Also called for records that are not stored: those did arrive, and reading
// them again would not help.
void ZwaveDevices::countRecord(ZwaveDevice* device, uint8_t node,
                               uint16_t sequence) {
    if (!belongsToRequest(node, sequence)) return;
    ++received_;
    if (device != nullptr) ++device->received;
}

ZwaveDevices::Outcome ZwaveDevices::reject() {
    ++rejected_;
    return Outcome::Full;
}

ZwaveDevices::Outcome ZwaveDevices::applyDevice(
    const ZwaveDeviceRecord& record, uint16_t sequence, uint32_t nowMs) {
    ZwaveDeviceRecord info = record;
    const bool requested = belongsToRequest(info.node, sequence);
    if (requested) ++received_;
    ZwaveDevice* found = deviceFor(info.node, true);
    if (found == nullptr) return reject();
    ZwaveDevice& device = *found;
    if (requested) device.inRequest = true;

    // The node number now belongs to something else. Old values and topics
    // would describe the wrong device.
    const bool replaced =
        device.described && (device.info.kind != info.kind ||
                             device.info.channels != info.channels);
    if (replaced) clearNode(static_cast<uint8_t>(found - storage_->devices));
    const bool fresh = replaced || !device.described;
    // A record without a readable security doesn't say that it changed.
    if (fresh || (info.security != ZwaveSecurity::Unknown &&
                  info.security != device.refusedSecurity)) {
        device.refused = false;
    }
    if (device.refused) info.controllable = false;
    const bool reachableChanged =
        fresh || device.info.reachable != info.reachable;
    const bool configChanged = fresh || !sameConfig(device.info, info);
    // The first list after a start says nothing about what happened before.
    // A poll that was sent moments ago is the one that brought it back.
    if (!fresh && listKnown_ &&
        device.info.reachable == ZwaveReachable::No &&
        info.reachable == ZwaveReachable::Yes &&
        !(device.polled && nowMs - device.pollMs < kPingMs)) {
        device.pollWanted = true;
    }
    device.info = info;
    device.described = true;
    // The values follow in a list or get, but not after a pushed dev record.
    if (fresh) device.needsGet = !requested;
    if (configChanged) device.configRevision = newRevision();
    if (reachableChanged) device.reachableRevision = newRevision();
    for (ZwaveValue& value : storage_->values) {
        if (value.node == info.node &&
            isWholeDeviceSwitch(info, value.channel, value.property)) {
            value = ZwaveValue{};
        }
    }
    return Outcome::Applied;
}

ZwaveDevices::Outcome ZwaveDevices::applyCapability(
    const ZwaveCapabilityRecord& info, uint16_t sequence) {
    const bool usable = info.property != ZwaveProperty::Unknown;
    ZwaveDevice* device = deviceFor(info.node, usable);
    countRecord(device, info.node, sequence);
    if (!usable) return Outcome::Ignored;
    if (device == nullptr) return reject();
    ZwaveCapability* capability =
        capabilityOf(info.node, info.channel, info.property);
    const bool first = capability == nullptr;
    if (first) capability = capabilityOf(0, 0, ZwaveProperty::On);
    if (capability == nullptr) return reject();
    if (first || !sameCapability(capability->info, info)) {
        device->configRevision = newRevision();
    }
    capability->info = info;
    capability->heard = true;
    capability->missedLists = 0;
    return Outcome::Applied;
}

ZwaveDevices::Outcome ZwaveDevices::applyState(const ZwaveStateRecord& state,
                                               uint16_t sequence) {
    const bool known = state.property != ZwaveProperty::Unknown;
    ZwaveDevice* device = deviceFor(state.node, known);
    countRecord(device, state.node, sequence);
    if (!known || (device != nullptr &&
                   isWholeDeviceSwitch(device->info, state.channel,
                                       state.property))) {
        return Outcome::Ignored;
    }
    if (device == nullptr) return reject();
    ZwaveValue* value = valueOf(state.node, state.channel, state.property);
    const bool first = value == nullptr;
    if (first) value = valueOf(0, 0, ZwaveProperty::On);
    if (value == nullptr) return reject();
    if (first) {
        value->node = state.node;
        value->slot = static_cast<uint8_t>(device - storage_->devices);
        value->channel = state.channel;
        value->property = state.property;
        device->configRevision = newRevision();
    }
    value->heard = true;
    value->missedLists = 0;
    const bool changed = first || value->value != state.value;
    if (!changed && value->source == state.source) return Outcome::Applied;
    value->value = state.value;
    value->source = state.source;
    value->revision = newRevision();
    if (changed && !first && device->described) queueTransition(*value);
    return Outcome::Applied;
}

// ---- Lists ----

// True when the devices with missing records account for everything that is
// missing. With request, those devices are then read one by one.
bool ZwaveDevices::findGaps(uint16_t expected, bool request) {
    uint32_t total = received_;
    bool explained = true;
    for (ZwaveDevice& device : storage_->devices) {
        if (!device.used || (!device.inRequest && device.received == 0)) {
            continue;
        }
        if (device.inRequest &&
            (device.received == device.info.recordCount ||
             device.info.recordCount == kZwaveCountUnknown)) {
            continue;
        }
        if (request) device.needsGet = true;
        // Without its dev record there is no telling what else is missing.
        if (!device.inRequest || device.received > device.info.recordCount) {
            explained = false;
        } else {
            total += device.info.recordCount - device.received;
        }
    }
    return explained && total == expected;
}

void ZwaveDevices::finishPage(const ZwaveEndRecord& end) {
    // A next page that does not move on would be read for ever.
    const bool canContinue = end.next == 0 || end.next > page_;
    if (received_ != end.count || !canContinue) {
        const bool explained = canContinue && findGaps(end.count, false);
        if (!explained && !pageRetried_) {
            pageRetried_ = true;
            return;
        }
        if (!canContinue) {
            abandonList();
            return;
        }
        findGaps(end.count, true);
        listExact_ = false;
        if (!explained) listRead_ = false;
    }
    pageRetried_ = false;
    page_ = end.next;
    if (page_ == 0) finishList();
}

void ZwaveDevices::finishList() {
    if (listExact_) {
        if (completeLists_ < UINT8_MAX) ++completeLists_;
        removeUnheard();
    } else {
        ++incompleteLists_;
        completeLists_ = 0;
        clearMissed();
    }
    if (listRead_) {
        ++lists_;
        checkListKnown();
    } else if (!repeatList()) {
        // Some record never gets through. All pages did arrive, so the other
        // devices can be used; nothing is removed on the word of this list.
        ++lists_;
        listKnown_ = true;
    }
}

void ZwaveDevices::abandonList() {
    page_ = 0;
    pageRetried_ = false;
    listRead_ = false;
    completeLists_ = 0;
    ++incompleteLists_;
    clearMissed();
    repeatList();
}

// A failed get is not repeated; the next list shows what is still missing. One
// device that always fails must not keep the others waiting.
void ZwaveDevices::finishGet(bool complete) {
    if (!complete && !listKnown_ && repeatList()) {
        listRead_ = false;
        return;
    }
    checkListKnown();
}

void ZwaveDevices::checkListKnown() {
    if (!listRead_ || page_ != 0) return;
    for (const ZwaveDevice& device : storage_->devices) {
        if (device.used && device.needsGet) return;
    }
    listKnown_ = true;
}

void ZwaveDevices::clearMissed() {
    for (ZwaveDevice& device : storage_->devices) device.missedLists = 0;
    for (ZwaveValue& value : storage_->values) value.missedLists = 0;
    for (ZwaveCapability& capability : storage_->capabilities) {
        capability.missedLists = 0;
    }
}

// Devices, and values of a device, go after two complete lists without them.
void ZwaveDevices::removeUnheard() {
    for (uint8_t slot = 0; slot < kMaxDevices; ++slot) {
        ZwaveDevice& device = storage_->devices[slot];
        if (device.used && !device.heard && ++device.missedLists >= 2) {
            removeDevice(slot);
        }
    }
    for (ZwaveValue& value : storage_->values) {
        if (value.node == 0 || value.heard || ++value.missedLists < 2) {
            continue;
        }
        storage_->devices[value.slot].configRevision = newRevision();
        value = ZwaveValue{};
    }
    for (ZwaveCapability& capability : storage_->capabilities) {
        if (capability.info.node == 0 || capability.heard ||
            ++capability.missedLists < 2) {
            continue;
        }
        const int slot = slotOf(capability.info.node);
        if (slot >= 0) {
            storage_->devices[slot].configRevision = newRevision();
        }
        capability = ZwaveCapability{};
    }
}

void ZwaveDevices::removeDevice(uint8_t slot) {
    clearNode(slot);
    storage_->devices[slot] = ZwaveDevice{};
}

// Drops all values, notes which topics to clear, and drops changes that still
// wait: published after the clearing, they would bring a topic back.
void ZwaveDevices::clearNode(uint8_t slot) {
    const ZwaveDevice& device = storage_->devices[slot];
    const uint8_t node = device.info.node;
    uint8_t highest = device.info.channels >= 2 ? device.info.channels : 0;
    for (ZwaveValue& value : storage_->values) {
        if (value.node != node) continue;
        if (value.channel > highest) highest = value.channel;
        value = ZwaveValue{};
    }
    for (ZwaveCapability& capability : storage_->capabilities) {
        if (capability.info.node == node) capability = ZwaveCapability{};
    }
    if (!device.described) return;
    uint8_t& removed = storage_->removed[node];
    if (removed < highest + 1) removed = static_cast<uint8_t>(highest + 1);
    newRevision();

    uint8_t kept = 0;
    for (uint8_t index = 0; index < storage_->transitionCount; ++index) {
        const uint8_t from =
            (storage_->firstTransition + index) % kMaxQueuedTransitions;
        if (storage_->transitions[from].node == node) continue;
        const uint8_t to =
            (storage_->firstTransition + kept) % kMaxQueuedTransitions;
        storage_->transitions[to] = storage_->transitions[from];
        ++kept;
    }
    storage_->transitionCount = kept;
}

// ---- For the publisher ----

void ZwaveDevices::queueTransition(const ZwaveValue& value) {
    if (storage_->transitionCount == kMaxQueuedTransitions) {
        popTransition();
        ++droppedTransitions_;
    }
    const uint8_t index =
        (storage_->firstTransition + storage_->transitionCount) %
        kMaxQueuedTransitions;
    storage_->transitions[index] =
        Transition{value.node,   value.slot,  value.channel, value.property,
                   value.source, value.value, value.revision};
    ++storage_->transitionCount;
}

bool ZwaveDevices::peekTransition(Transition& transition) const {
    if (storage_ == nullptr || storage_->transitionCount == 0) return false;
    transition = storage_->transitions[storage_->firstTransition];
    return true;
}

void ZwaveDevices::popTransition() {
    if (storage_ == nullptr || storage_->transitionCount == 0) return;
    storage_->firstTransition =
        (storage_->firstTransition + 1) % kMaxQueuedTransitions;
    --storage_->transitionCount;
}

bool ZwaveDevices::peekRemoved(uint8_t& node, uint8_t& highestChannel) const {
    if (storage_ == nullptr) return false;
    for (uint8_t number = 1; number <= kZwaveMaxNode; ++number) {
        if (storage_->removed[number] == 0) continue;
        node = number;
        highestChannel = storage_->removed[number] - 1;
        return true;
    }
    return false;
}

void ZwaveDevices::popRemoved() {
    uint8_t node;
    uint8_t channel;
    if (peekRemoved(node, channel)) storage_->removed[node] = 0;
}

const ZwaveDevice* ZwaveDevices::deviceAt(uint8_t slot) const {
    if (storage_ == nullptr || slot >= kMaxDevices) return nullptr;
    const ZwaveDevice& device = storage_->devices[slot];
    return device.used && device.described ? &device : nullptr;
}

const ZwaveDevice* ZwaveDevices::findDevice(uint8_t node) const {
    const int slot = slotOf(node);
    return slot < 0 ? nullptr : deviceAt(static_cast<uint8_t>(slot));
}

const ZwaveValue* ZwaveDevices::valueAt(uint8_t index) const {
    if (storage_ == nullptr || index >= kMaxValues) return nullptr;
    const ZwaveValue& value = storage_->values[index];
    return value.node != 0 && deviceAt(value.slot) != nullptr ? &value
                                                              : nullptr;
}

const ZwaveValue* ZwaveDevices::findValue(uint8_t node, uint8_t channel,
                                          ZwaveProperty property) const {
    for (uint8_t index = 0; index < kMaxValues; ++index) {
        const ZwaveValue* value = valueAt(index);
        if (value != nullptr && value->node == node &&
            value->channel == channel && value->property == property) {
            return value;
        }
    }
    return nullptr;
}

const ZwaveCapabilityRecord* ZwaveDevices::findCapability(
    uint8_t node, uint8_t channel, ZwaveProperty property) const {
    if (findDevice(node) == nullptr) return nullptr;
    for (const ZwaveCapability& capability : storage_->capabilities) {
        if (capability.info.node == node &&
            capability.info.channel == channel &&
            capability.info.property == property) {
            return &capability.info;
        }
    }
    return nullptr;
}

uint8_t ZwaveDevices::deviceCount() const {
    uint8_t total = 0;
    for (uint8_t slot = 0; slot < kMaxDevices; ++slot) {
        if (deviceAt(slot) != nullptr) ++total;
    }
    return total;
}

void ZwaveDevices::markAllForRepublish() {
    if (storage_ == nullptr) return;
    for (ZwaveDevice& device : storage_->devices) {
        if (!device.used) continue;
        device.configRevision = newRevision();
        device.reachableRevision = newRevision();
    }
    for (ZwaveValue& value : storage_->values) {
        if (value.node != 0) value.revision = newRevision();
    }
}
