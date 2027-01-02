#include "ZwaveService.h"

namespace {
bool isDue(uint32_t deadline, uint32_t nowMs) {
    return static_cast<int32_t>(nowMs - deadline) >= 0;
}
}  // namespace

// ---- Panel to bridge ----

bool ZwaveService::handleLine(const char* line, size_t length,
                              uint32_t nowMs, TextHandler onText,
                              void* context) {
    size_t offset = 0;
    size_t textAt = 0;  // Start of the text that is not passed on yet.
    bool found = false;
    bool cut = false;  // From the first damaged record to the line's end.
    while (true) {
        ZwaveRecord record;
        size_t start = length;
        const ZwaveParse result =
            parseZwaveRecord(line, length, offset, record, &start);
        if (result == ZwaveParse::NoMarker && !found) return false;
        found = true;
        // Where a damaged record ends is not known, so it stays in the text.
        // Not so what comes before the first one.
        const bool damaged = result == ZwaveParse::Damaged;
        if (!damaged || !cut) {
            if (onText != nullptr && start > textAt) {
                onText(context, line + textAt, start - textAt, cut);
            }
            textAt = damaged ? start : offset;
        }
        if (result == ZwaveParse::NoMarker) return true;
        if (damaged) cut = true;
        if (damaged || result == ZwaveParse::Malformed ||
            result == ZwaveParse::Partial) {
            ++damaged_;
        }
        if (result != ZwaveParse::Valid && result != ZwaveParse::Partial) {
            continue;
        }
        if (record.type == ZwaveRecordType::Ack ||
            record.type == ZwaveRecordType::Result) {
            const ZwaveControl::Outcome reply =
                control_.applyReply(record, nowMs);
            if (reply.refusedLock != 0) devices_.refuseLock(reply.refusedLock);
            if (reply.answeredPing != 0) {
                devices_.pingAnswered(reply.answeredPing);
            }
            if (record.type == ZwaveRecordType::Ack &&
                record.reply.reply == ZwaveReply::No &&
                record.reply.reason == ZwaveReason::Late) {
                askClock(nowMs);
            }
            continue;
        }
        // What was only read from the panel's memory proves nothing.
        if (record.type == ZwaveRecordType::State && record.sequence != 0) {
            control_.deviceReported(record.state.node);
        }
        const ZwaveDevices::Outcome outcome = devices_.apply(record, nowMs);
        // Commands sent before a panel restart get no answer any more.
        if (outcome == ZwaveDevices::Outcome::Resync) {
            loseSync(ZwaveFailure::Restart);
        }
        if (record.type == ZwaveRecordType::Hello) applyHello(outcome, nowMs);
    }
}

void ZwaveService::loseSync(ZwaveFailure reason) {
    const uint8_t pinged = control_.panelLost(reason);
    if (pinged != 0 && reason != ZwaveFailure::Restart) {
        devices_.pingLeftOpen(pinged);
    }
    synced_ = false;
    listsBefore_ = devices_.listCount();
}

void ZwaveService::applyHello(ZwaveDevices::Outcome outcome, uint32_t nowMs) {
    // Same panel start: after a break the values may still be old. After a
    // restart the table asks for a list by itself.
    if (outcome == ZwaveDevices::Outcome::Applied && !helloHeard_) {
        devices_.requestList();
    }
    // One for the clock must not put the regular list off each time.
    if (outcome != ZwaveDevices::Outcome::Applied || !helloHeard_) {
        nextListMs_ = nowMs + kListIntervalMs;
    }
    clockWanted_ = false;
    clockSent_ = false;
    support_ = ZwaveSupport::Yes;
    helloWanted_ = false;
    helloSent_ = false;
    helloHeard_ = link_ == ZwaveLink::Open && devices_.ready();
}

// The uptime is taken to be that of the moment the record was read. After a
// long stall of the bridge that is too late, and commands would arrive at the
// panel with an expiry time that has passed.
void ZwaveService::askClock(uint32_t nowMs) {
    if (clockAsked_ && nowMs - clockAskedMs_ < kClockIntervalMs) return;
    clockWanted_ = true;
    clockAsked_ = true;
    clockAskedMs_ = nowMs;
}

void ZwaveService::listSoon(uint32_t nowMs) {
    if (isDue(nextListMs_, nowMs + kListSoonMs)) return;
    nextListMs_ = nowMs + kListSoonMs;
}

void ZwaveService::setLink(ZwaveLink link, uint32_t nowMs) {
    if (link == link_) return;
    link_ = link;
    helloWanted_ = false;
    helloSent_ = false;
    helloHeard_ = false;
    clockWanted_ = false;
    clockSent_ = false;
    loseSync(ZwaveFailure::Unavailable);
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
    devices_.checkTimes(nowMs, ZwaveControl::kPingTimeoutMs);
    const uint8_t silent = control_.loop(nowMs);
    if (silent != 0) devices_.requestGet(silent);
    const uint8_t back =
        available() && controllable() ? devices_.nodeToPoll() : 0;
    if (back != 0) control_.askState(back);
    // A read that can't go out even then, on a busy panel, gives the commands
    // another turn.
    if (!readWaiting(nowMs) ||
        nowMs - readWaitingMs_ >= kReadMaxWaitMs + kHoldMs) {
        readWaitingMs_ = nowMs;
    }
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

void ZwaveService::request(const char* json, size_t length, uint32_t nowMs,
                           bool ping) {
    ZwaveFailure reason = ZwaveFailure::None;
    if (support_ == ZwaveSupport::No || (available() && !controllable())) {
        reason = ZwaveFailure::Unsupported;
    } else if (!available()) {
        reason = ZwaveFailure::Unavailable;
    }
    control_.request(json, length, devices_, reason, nowMs, ping);
}

// Whether nextRead() would be asked, and could give a line. Between two tries
// of a hello, and after the last, it does not.
bool ZwaveService::canRead(uint32_t nowMs) const {
    return !readsPaused_ &&
           (helloWanted_ ? isDue(nextHelloMs_, nowMs) : helloHeard_);
}

bool ZwaveService::readWaiting(uint32_t nowMs) const {
    return link_ == ZwaveLink::Open && synced_ && canRead(nowMs) &&
           !helloSent_ && !devices_.waiting() &&
           (control_.pollNode() != 0 ||
            devices_.nextStep().kind != ZwaveStepKind::None);
}

const char* ZwaveService::nextCommand(uint32_t nowMs) {
    if (!available()) return nullptr;
    // The next one would be too late as well.
    if ((clockWanted_ || clockSent_) && nowMs - clockAskedMs_ < kHoldMs) {
        return nullptr;
    }
    if (nowMs - readWaitingMs_ >= kReadMaxWaitMs && !control_.lockWaiting() &&
        !control_.awaitingAck()) {
        return nullptr;
    }
    if (!pingFirst_ && nowMs - readWaitingMs_ < kPingYieldMs &&
        readWaiting(nowMs) && pingNext(nowMs)) {
        return nullptr;
    }
    line_ = Line::Command;
    const char* command = control_.nextLine(devices_, nowMs);
    if (command != nullptr || canRead(nowMs) || control_.awaitingAck() ||
        helloSent_ || devices_.waiting()) {
        return command;
    }
    // Someone waits for this one, although it is a read.
    const uint8_t node = control_.pingToPoll(nowMs);
    if (node == 0) return nullptr;
    if (buildZwavePoll(devices_, node, text_) != ZwaveCheck::Ok) {
        control_.dropPoll(node);
        return nullptr;
    }
    line_ = Line::Poll;
    step_.node = node;
    return text_;
}

const char* ZwaveService::nextRead(uint32_t nowMs) {
    // An answer in between could be taken for the awaited one.
    if (link_ != ZwaveLink::Open || helloSent_ || devices_.waiting() ||
        control_.awaitingAck()) {
        return nullptr;
    }
    if (!helloWanted_) {
        if (!helloHeard_) return nullptr;
        if (clockWanted_) {
            // Nothing is lost when this one gets no answer.
            line_ = Line::Step;
            step_ = kZwaveHelloStep;
            return buildZwaveStep(step_, text_) ? text_ : nullptr;
        }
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
    // Polls take turns with the lists, so that many pings can't stop those.
    const bool pollNow = !stepFirst_ || step_.kind == ZwaveStepKind::None;
    while (const uint8_t node = pollNow ? control_.pollNode() : 0) {
        if (buildZwavePoll(devices_, node, text_) == ZwaveCheck::Ok) {
            line_ = Line::Poll;
            step_.node = node;
            return text_;
        }
        control_.dropPoll(node);
    }
    line_ = Line::Step;
    return buildZwaveStep(step_, text_) ? text_ : nullptr;
}

void ZwaveService::sent(uint32_t nowMs) {
    if (line_ == Line::Step || line_ == Line::Poll) {
        readWaitingMs_ = nowMs;
        pingFirst_ = true;
    }
    switch (line_) {
        case Line::None: break;
        case Line::Hello:
            helloSent_ = true;
            helloSentMs_ = nowMs;
            ++helloTries_;
            break;
        case Line::Step:
            if (step_.kind == ZwaveStepKind::Hello) {
                clockWanted_ = false;
                clockSent_ = true;
            }
            devices_.begin(step_, nowMs);
            stepFirst_ = false;
            break;
        case Line::Poll:
            devices_.pollSent(step_.node, nowMs);
            if (control_.pollSent(step_.node, nowMs)) {
                devices_.pingSent(step_.node, nowMs);
            }
            stepFirst_ = true;
            break;
        case Line::Command: {
            const uint8_t pinged = control_.sent(nowMs);
            if (pinged == 0) break;
            devices_.pingSent(pinged, nowMs);
            pingFirst_ = false;
            break;
        }
    }
    line_ = Line::None;
}
