#include "ZwaveService.h"

namespace {
bool isDue(uint32_t deadline, uint32_t nowMs) {
    return static_cast<int32_t>(nowMs - deadline) >= 0;
}
}  // namespace

// ---- Panel to bridge ----

bool ZwaveService::handleLine(const char* line, size_t length,
                              uint32_t nowMs) {
    size_t offset = 0;
    bool found = false;
    while (true) {
        ZwaveRecord record;
        const ZwaveParse result =
            parseZwaveRecord(line, length, offset, record);
        if (result == ZwaveParse::NoMarker) return found;
        found = true;
        if (result == ZwaveParse::Damaged || result == ZwaveParse::Malformed) {
            ++damaged_;
        }
        if (result != ZwaveParse::Valid) continue;
        if (record.type == ZwaveRecordType::Ack ||
            record.type == ZwaveRecordType::Result) {
            control_.applyReply(record, nowMs);
            continue;
        }
        const ZwaveDevices::Outcome outcome = devices_.apply(record, nowMs);
        // Commands sent before a panel restart get no answer any more.
        if (outcome == ZwaveDevices::Outcome::Resync) loseSync();
        if (record.type == ZwaveRecordType::Hello) applyHello(outcome, nowMs);
    }
}

void ZwaveService::loseSync() {
    control_.panelLost();
    synced_ = false;
    listsBefore_ = devices_.listCount();
}

void ZwaveService::applyHello(ZwaveDevices::Outcome outcome, uint32_t nowMs) {
    // Same panel start: after a break the values may still be old. After a
    // restart the table asks for a list by itself.
    if (outcome == ZwaveDevices::Outcome::Applied && !helloHeard_) {
        devices_.requestList();
    }
    support_ = ZwaveSupport::Yes;
    helloWanted_ = false;
    helloSent_ = false;
    helloHeard_ = link_ == ZwaveLink::Open && devices_.ready();
    nextListMs_ = nowMs + kListIntervalMs;
}

void ZwaveService::setLink(ZwaveLink link, uint32_t nowMs) {
    if (link == link_) return;
    link_ = link;
    helloWanted_ = false;
    helloSent_ = false;
    helloHeard_ = false;
    loseSync();
    if (link == ZwaveLink::Off) control_.cancelWaiting();
    if (link == ZwaveLink::Open) startHello(nowMs);
}

void ZwaveService::startHello(uint32_t nowMs) {
    helloWanted_ = true;
    helloSent_ = false;
    helloTries_ = 0;
    nextHelloMs_ = nowMs;
}

// ---- Time ----

void ZwaveService::loop(uint32_t nowMs) {
    devices_.checkTimeout(nowMs);
    control_.loop(nowMs);
    if (link_ != ZwaveLink::Open) return;

    if (helloSent_ && nowMs - helloSentMs_ >= kHelloTimeoutMs) {
        helloSent_ = false;
        nextHelloMs_ = helloSentMs_ + kHelloRetryMs;
        if (helloTries_ >= kHelloTries) {
            helloWanted_ = false;
            helloHeard_ = false;
            support_ = ZwaveSupport::No;
            nextListMs_ = nowMs + kListIntervalMs;
        }
    }
    // Only a panel that has answered before is asked again without a new
    // unlock: it may just have been busy, or memory was short.
    const bool knownPanel = devices_.ready() || support_ == ZwaveSupport::Yes;
    if (knownPanel && !helloWanted_ && isDue(nextListMs_, nowMs)) {
        nextListMs_ = nowMs + kListIntervalMs;
        if (helloHeard_) {
            devices_.requestList();
        } else {
            startHello(nowMs);
        }
    }
    if (!synced_ && helloHeard_ && devices_.listKnown() &&
        devices_.listCount() != listsBefore_) {
        synced_ = true;
    }
}

// ---- Bridge to panel ----

void ZwaveService::request(const char* json, size_t length, uint32_t nowMs) {
    ZwaveFailure reason = ZwaveFailure::None;
    if (support_ == ZwaveSupport::No || (available() && !controllable())) {
        reason = ZwaveFailure::Unsupported;
    } else if (!available()) {
        reason = ZwaveFailure::Unavailable;
    }
    control_.request(json, length, devices_, reason, nowMs);
}

const char* ZwaveService::nextCommand(uint32_t nowMs) {
    if (!available()) return nullptr;
    line_ = Line::Command;
    return control_.nextLine(devices_, nowMs);
}

const char* ZwaveService::nextRead(uint32_t nowMs) {
    // An answer in between could be taken for the awaited one.
    if (link_ != ZwaveLink::Open || helloSent_ || devices_.waiting() ||
        control_.awaitingAck()) {
        return nullptr;
    }
    if (!helloWanted_) {
        if (!helloHeard_) return nullptr;
        step_ = devices_.nextStep();
        // The panel restarted, which an end record gave away.
        if (step_.kind == ZwaveStepKind::Hello) startHello(nowMs);
    }
    if (helloWanted_) {
        if (!isDue(nextHelloMs_, nowMs)) return nullptr;
        line_ = Line::Hello;
        step_ = kZwaveHelloStep;
        return buildZwaveStep(step_, text_) ? text_ : nullptr;
    }
    while (const uint8_t node = control_.pollNode()) {
        if (buildZwavePoll(devices_, node, text_) == ZwaveCheck::Ok) {
            line_ = Line::Poll;
            step_.node = node;
            return text_;
        }
        control_.popPoll(node);
    }
    line_ = Line::Step;
    return buildZwaveStep(step_, text_) ? text_ : nullptr;
}

void ZwaveService::sent(uint32_t nowMs) {
    switch (line_) {
        case Line::None: break;
        case Line::Hello:
            helloSent_ = true;
            helloSentMs_ = nowMs;
            ++helloTries_;
            break;
        case Line::Step: devices_.begin(step_, nowMs); break;
        case Line::Poll: control_.popPoll(step_.node); break;
        case Line::Command: control_.sent(nowMs); break;
    }
    line_ = Line::None;
}
