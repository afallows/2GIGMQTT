#include "ZwaveControl.h"

#include <string.h>

#include <new>

struct ZwaveControl::Storage {
    Command commands[kMaxCommands];
    // In the order they arrived. One more than can be accepted, for a command
    // that goes back to get a new id.
    uint8_t waiting[kMaxWaiting + 1];
    uint8_t waitingCount;
    // A command has at most three reports: sent, accepted and its end.
    struct Entry {
        uint8_t command;
        ZwaveStatus status;
    } reports[kMaxCommands * 3];
    uint8_t firstReport;
    uint8_t reportCount;
};

namespace {
constexpr uint32_t kLineLifeMs = kZwaveCommandLifeSeconds * 1000;
// Longest sensible message; anything longer is not for this topic.
constexpr size_t kMaxJsonLength = 256;
// Past the eight commands the panel remembers.
constexpr uint16_t kDuplicateIdSkip = 16;

// ---- JSON ----

enum class ValueType : uint8_t { Text, Number, True, False, Null };
struct Value {
    ValueType type;
    bool usable;  // False for text that is too long or holds an escape.
    bool exact;   // The number has no more than one decimal.
    int32_t tenths;
    char text[kZwaveMaxRequestId + 1];
};

// Reads one flat object. Anything else is an error, so a message can never
// mean something other than what it says.
class Scanner {
  public:
    Scanner(const char* data, size_t length)
        : next_(data), end_(data + length) {}

    void skipSpace() {
        while (next_ < end_ && (*next_ == ' ' || *next_ == '\t' ||
                                *next_ == '\r' || *next_ == '\n')) {
            ++next_;
        }
    }
    bool atEnd() {
        skipSpace();
        return next_ == end_;
    }
    bool take(char expected) {
        skipSpace();
        if (next_ == end_ || *next_ != expected) return false;
        ++next_;
        return true;
    }
    bool readValue(Value& value) {
        skipSpace();
        if (next_ == end_) return false;
        if (*next_ == '"') return readText(value);
        if (*next_ == '-' || isDigit()) return readNumber(value);
        value.usable = true;
        if (readWord("true")) {
            value.type = ValueType::True;
        } else if (readWord("false")) {
            value.type = ValueType::False;
        } else if (readWord("null")) {
            value.type = ValueType::Null;
        } else {
            return false;
        }
        return true;
    }
    bool readText(Value& value) {
        if (!take('"')) return false;
        value.type = ValueType::Text;
        value.usable = true;
        size_t length = 0;
        while (next_ < end_ && *next_ != '"') {
            const char character = *next_++;
            if (static_cast<uint8_t>(character) < 0x20) return false;
            // No word of this topic needs an escape.
            if (character == '\\') {
                value.usable = false;
                if (next_ == end_) return false;
                ++next_;
            }
            if (length + 1 < sizeof(value.text)) {
                value.text[length++] = character;
            } else {
                value.usable = false;
            }
        }
        value.text[length] = '\0';
        return take('"');
    }

  private:
    const char* next_;
    const char* end_;

    bool isDigit() const {
        return next_ < end_ && *next_ >= '0' && *next_ <= '9';
    }
    bool readWord(const char* word) {
        const size_t length = strlen(word);
        if (static_cast<size_t>(end_ - next_) < length ||
            memcmp(next_, word, length) != 0) {
            return false;
        }
        next_ += length;
        return true;
    }
    bool readNumber(Value& value) {
        value.type = ValueType::Number;
        value.usable = true;
        value.exact = true;
        const bool negative = *next_ == '-';
        if (negative) ++next_;
        if (!isDigit()) return false;
        const bool leadingZero = *next_ == '0';
        int32_t whole = 0;
        uint8_t digits = 0;
        for (; isDigit(); ++next_) {
            if (++digits <= 6) whole = whole * 10 + (*next_ - '0');
        }
        if (leadingZero && digits > 1) return false;
        if (digits > 6) value.usable = false;
        value.tenths = whole * 10;
        if (next_ < end_ && *next_ == '.') {
            ++next_;
            if (!isDigit()) return false;
            value.tenths += *next_++ - '0';
            for (; isDigit(); ++next_) {
                if (*next_ != '0') value.exact = false;
            }
        }
        if (negative) value.tenths = -value.tenths;
        // Also refuses an exponent, which nothing here needs.
        return next_ == end_ || *next_ == ',' || *next_ == '}' ||
               *next_ == ' ' || *next_ == '\t' || *next_ == '\r' ||
               *next_ == '\n';
    }
};

bool isWhole(const Value& value) {
    return value.type == ValueType::Number && value.exact &&
           value.tenths % 10 == 0;
}

bool isRequestId(const char* text) {
    for (; *text != '\0'; ++text) {
        const char character = *text;
        if (!((character >= 'A' && character <= 'Z') ||
              (character >= 'a' && character <= 'z') ||
              (character >= '0' && character <= '9') || character == '-' ||
              character == '_')) {
            return false;
        }
    }
    return true;
}

// Only the JSON type and the words; the range is up to ZwaveCommand.
bool convertValue(const Value& input, ZwaveProperty property, int16_t& value) {
    value = 0;
    if (!input.usable) return false;
    switch (property) {
        case ZwaveProperty::On:
            value = input.type == ValueType::True;
            return input.type == ValueType::True ||
                   input.type == ValueType::False;
        case ZwaveProperty::Level:
            if (!isWhole(input) || input.tenths < 0 || input.tenths > 990) {
                return false;
            }
            value = static_cast<int16_t>(input.tenths / 10);
            return true;
        case ZwaveProperty::Heat:
        case ZwaveProperty::Cool:
            if (input.type != ValueType::Number || !input.exact ||
                input.tenths < -9999 || input.tenths > 9999) {
                return false;
            }
            value = static_cast<int16_t>(input.tenths);
            return true;
        case ZwaveProperty::Lock:
        case ZwaveProperty::Mode:
        case ZwaveProperty::Fan:
            return input.type == ValueType::Text &&
                   parseZwaveValue(input.text, property, value);
        default:
            return true;  // Cannot be set, which ZwaveCommand reports.
    }
}

// ---- Reasons ----

ZwaveFailure failureFor(ZwaveCheck check) {
    switch (check) {
        case ZwaveCheck::Ok: return ZwaveFailure::None;
        case ZwaveCheck::Control: return ZwaveFailure::NotControllable;
        case ZwaveCheck::Node: return ZwaveFailure::Node;
        case ZwaveCheck::Property: return ZwaveFailure::Property;
        case ZwaveCheck::Value: return ZwaveFailure::Value;
        default: return ZwaveFailure::Unavailable;
    }
}

ZwaveFailure failureFor(ZwaveReason reason) {
    switch (reason) {
        case ZwaveReason::Arguments: return ZwaveFailure::Invalid;
        case ZwaveReason::Node: return ZwaveFailure::Node;
        case ZwaveReason::Property: return ZwaveFailure::Property;
        case ZwaveReason::Value: return ZwaveFailure::Value;
        case ZwaveReason::Busy:
        case ZwaveReason::Duplicate: return ZwaveFailure::Busy;
        case ZwaveReason::Dead: return ZwaveFailure::Dead;
        case ZwaveReason::Late: return ZwaveFailure::Late;
        case ZwaveReason::Checksum: return ZwaveFailure::Damaged;
        default: return ZwaveFailure::Device;
    }
}
}  // namespace

const char* zwaveWord(ZwaveStatus status) {
    switch (status) {
        case ZwaveStatus::Sent: return "sent";
        case ZwaveStatus::Accepted: return "accepted";
        case ZwaveStatus::Done: return "done";
        case ZwaveStatus::Failed: return "failed";
        case ZwaveStatus::NoAnswer: return "no_answer";
        case ZwaveStatus::Expired: break;
    }
    return "expired";
}

const char* zwaveWord(ZwaveFailure failure) {
    switch (failure) {
        case ZwaveFailure::None: break;
        case ZwaveFailure::Invalid: return "invalid";
        case ZwaveFailure::Unsupported: return "unsupported";
        case ZwaveFailure::Unavailable: return "unavailable";
        case ZwaveFailure::Busy: return "busy";
        case ZwaveFailure::Node: return "node";
        case ZwaveFailure::Property: return "property";
        case ZwaveFailure::Value: return "value";
        case ZwaveFailure::NotControllable: return "not_controllable";
        case ZwaveFailure::Dead: return "dead";
        case ZwaveFailure::Late: return "late";
        case ZwaveFailure::Device: return "device";
        case ZwaveFailure::Damaged: return "damaged";
        case ZwaveFailure::Restart: return "restart";
    }
    return "";
}

ZwaveControl::~ZwaveControl() { delete storage_; }

size_t ZwaveControl::storageSize() { return sizeof(Storage); }

void ZwaveControl::begin(uint32_t random) {
    nextId_ = static_cast<uint16_t>(random % kZwaveMaxCommandId + 1);
}

void ZwaveControl::advanceId(uint16_t steps) {
    nextId_ = static_cast<uint16_t>(
        (static_cast<uint32_t>(nextId_) - 1 + steps) % kZwaveMaxCommandId + 1);
}

// ---- New commands ----

// Returns false with the reason in failure. What could be read stays in
// command, so that the sender can recognise the refusal.
bool ZwaveControl::parse(const char* json, size_t length, Command& command,
                         ZwaveFailure& failure) {
    static const char* const kKeys[] = {"node", "channel", "property", "value",
                                        "request_id"};
    enum { kNode, kChannel, kProperty, kValue, kRequestId, kKeyCount };
    command.property = ZwaveProperty::Unknown;
    failure = ZwaveFailure::Invalid;
    if (length > kMaxJsonLength) return false;

    Scanner scanner(json, length);
    Value values[kKeyCount]{};
    bool given[kKeyCount]{};
    bool good = scanner.take('{');
    bool complete = false;
    bool keysGood = true;
    while (good && !complete) {
        Value name{};
        Value value{};
        good = scanner.readText(name) && scanner.take(':') &&
               scanner.readValue(value);
        if (!good) break;
        int key = 0;
        while (key < kKeyCount && strcmp(name.text, kKeys[key]) != 0) ++key;
        if (!name.usable || key == kKeyCount || given[key]) {
            // Keep reading: the request_id may still follow.
            keysGood = false;
        } else {
            given[key] = true;
            values[key] = value;
        }
        complete = scanner.take('}');
        good = complete || scanner.take(',');
    }

    const Value& requestId = values[kRequestId];
    const bool idGood = !given[kRequestId] ||
                        (requestId.type == ValueType::Text &&
                         requestId.usable && isRequestId(requestId.text));
    if (given[kRequestId] && idGood) {
        memcpy(command.requestId, requestId.text, sizeof(command.requestId));
    }
    if (!good || !keysGood || !idGood || !scanner.atEnd() || !given[kNode] ||
        !given[kProperty] || !given[kValue] || !isWhole(values[kNode]) ||
        (given[kChannel] && !isWhole(values[kChannel])) ||
        values[kProperty].type != ValueType::Text) {
        return false;
    }

    failure = ZwaveFailure::Node;
    const Value& node = values[kNode];
    const Value& channel = values[kChannel];
    if (!node.usable || node.tenths < 10 ||
        node.tenths > kZwaveMaxNode * 10) {
        return false;
    }
    command.node = static_cast<uint8_t>(node.tenths / 10);
    if (given[kChannel]) {
        if (!channel.usable || channel.tenths < 0 ||
            channel.tenths > kZwaveMaxChannel * 10) {
            return false;
        }
        command.channel = static_cast<uint8_t>(channel.tenths / 10);
    }
    failure = ZwaveFailure::Property;
    if (!values[kProperty].usable ||
        !parseZwaveProperty(values[kProperty].text, command.property)) {
        return false;
    }
    failure = ZwaveFailure::Value;
    return convertValue(values[kValue], command.property, command.value);
}

uint8_t ZwaveControl::readPing(const char* json, size_t length) {
    if (length > kMaxJsonLength) return 0;
    Scanner scanner(json, length);
    Value name{};
    Value node{};
    if (!scanner.take('{') || !scanner.readText(name) || !name.usable ||
        strcmp(name.text, "node") != 0 || !scanner.take(':') ||
        !scanner.readValue(node) || !scanner.take('}') || !scanner.atEnd() ||
        !isWhole(node) || !node.usable || node.tenths < 10 ||
        node.tenths > kZwaveMaxNode * 10) {
        return 0;
    }
    return static_cast<uint8_t>(node.tenths / 10);
}

uint8_t ZwaveControl::add(const Command& command) {
    for (uint8_t index = 0; index < kMaxCommands; ++index) {
        if (storage_->commands[index].stage != Stage::Free) continue;
        storage_->commands[index] = command;
        return index;
    }
    return kNone;
}

void ZwaveControl::request(const char* json, size_t length,
                           const ZwaveDevices& devices, ZwaveFailure panel,
                           uint32_t nowMs) {
    if (length == 0) return;  // Someone cleared a retained message.
    if (storage_ == nullptr) storage_ = new (std::nothrow) Storage();
    if (storage_ == nullptr) {
        ++dropped_;
        return;
    }
    Command command{};
    command.stage = Stage::Waiting;
    command.receivedMs = nowMs;
    ZwaveFailure failure;
    if (parse(json, length, command, failure)) {
        failure = panel;
        if (failure == ZwaveFailure::None) {
            char line[kZwaveCommandSize];
            failure = failureFor(buildZwaveSet(
                devices, nowMs, nextId_, command.node, command.channel,
                command.property, command.value, line));
        }
        if (failure == ZwaveFailure::None &&
            storage_->waitingCount >= kMaxWaiting) {
            // A lock takes the place of the last one that isn't.
            const uint8_t last = storage_->waiting[kMaxWaiting - 1];
            if (command.property == ZwaveProperty::Lock &&
                storage_->commands[last].property != ZwaveProperty::Lock) {
                removeWaiting(kMaxWaiting - 1);
                finish(last, ZwaveStatus::Failed, ZwaveFailure::Busy);
            } else {
                failure = ZwaveFailure::Busy;
            }
        }
    }
    const uint8_t index = add(command);
    if (index == kNone) {
        ++dropped_;
    } else if (failure != ZwaveFailure::None) {
        finish(index, ZwaveStatus::Failed, failure);
    } else {
        addWaiting(index);
    }
}

// ---- Sending ----

// A door should not wait behind a scene full of lights, least of all because
// its command is dropped after ten seconds. Commands for the same device stay
// in order.
void ZwaveControl::addWaiting(uint8_t index) {
    const Command& command = storage_->commands[index];
    uint8_t position = storage_->waitingCount;
    while (command.property == ZwaveProperty::Lock && position > 0) {
        const Command& other =
            storage_->commands[storage_->waiting[position - 1]];
        if (other.property == ZwaveProperty::Lock ||
            other.node == command.node) {
            break;
        }
        --position;
    }
    memmove(storage_->waiting + position + 1, storage_->waiting + position,
            storage_->waitingCount - position);
    storage_->waiting[position] = index;
    ++storage_->waitingCount;
}

bool ZwaveControl::lockWaiting() const {
    return storage_ != nullptr && storage_->waitingCount > 0 &&
           storage_->commands[storage_->waiting[0]].property ==
               ZwaveProperty::Lock;
}

const char* ZwaveControl::activeRequestId() const {
    return active_ == kNone ? nullptr : storage_->commands[active_].requestId;
}

void ZwaveControl::removeWaiting(uint8_t position) {
    --storage_->waitingCount;
    memmove(storage_->waiting + position, storage_->waiting + position + 1,
            storage_->waitingCount - position);
}

uint8_t ZwaveControl::runningCount() const {
    uint8_t total = 0;
    for (const Command& command : storage_->commands) {
        if (command.stage == Stage::AwaitAck ||
            command.stage == Stage::AwaitResult) {
            ++total;
        }
    }
    return total;
}

bool ZwaveControl::lineExpired(uint32_t nowMs) const {
    return nowMs - firstSentMs_ >= kLineLifeMs;
}

// Every copy of the line was damaged, so the panel did nothing.
bool ZwaveControl::surelyDamaged() const {
    return damaged_ >= sends_ && !damageUnclear_;
}

void ZwaveControl::loop(uint32_t nowMs) {
    if (storage_ == nullptr) return;
    for (uint8_t position = 0; position < storage_->waitingCount;) {
        const uint8_t index = storage_->waiting[position];
        const Command& command = storage_->commands[index];
        const uint32_t limit = command.property == ZwaveProperty::Lock
                                   ? kLockExpiryMs
                                   : kExpiryMs;
        if (nowMs - command.receivedMs < limit) {
            ++position;
            continue;
        }
        removeWaiting(position);
        finish(index, ZwaveStatus::Expired);
    }
    if (active_ != kNone) {
        if (!resend_ && nowMs - lastSentMs_ >= kAckTimeoutMs) {
            if (sends_ < 2) {
                resend_ = true;
            } else if (surelyDamaged()) {
                finish(active_, ZwaveStatus::Failed, ZwaveFailure::Damaged);
            } else {
                awaitResult(nowMs);
            }
        }
        // An alarm command can hold the repeat up until it is too late.
        if (resend_ && lineExpired(nowMs)) {
            if (surelyDamaged()) {
                finish(active_, ZwaveStatus::Failed, ZwaveFailure::Damaged);
            } else {
                awaitResult(nowMs);
            }
        }
    }
    for (uint8_t index = 0; index < kMaxCommands; ++index) {
        const Command& command = storage_->commands[index];
        if (command.stage == Stage::AwaitResult &&
            nowMs - command.sinceMs >= kResultTimeoutMs) {
            noAnswer(index);
        }
    }
}

const char* ZwaveControl::nextLine(const ZwaveDevices& devices,
                                   uint32_t nowMs) {
    if (storage_ == nullptr) return nullptr;
    if (active_ != kNone) {
        return resend_ && !lineExpired(nowMs) ? line_ : nullptr;
    }
    while (storage_->waitingCount > 0) {
        if (runningCount() >= kMaxRunning) return nullptr;
        const uint8_t index = storage_->waiting[0];
        const Command& command = storage_->commands[index];
        // Checked again: the device may have changed or gone since.
        const ZwaveCheck check = buildZwaveSet(
            devices, nowMs, nextId_, command.node, command.channel,
            command.property, command.value, line_);
        if (check == ZwaveCheck::Ok) return line_;
        // After a restart the list comes first; the command may outlast that.
        if (check == ZwaveCheck::NotReady || check == ZwaveCheck::Clock) {
            return nullptr;
        }
        removeWaiting(0);
        finish(index, ZwaveStatus::Failed, failureFor(check));
    }
    return nullptr;
}

void ZwaveControl::sent(uint32_t nowMs) {
    if (storage_ == nullptr) return;
    lastSentMs_ = nowMs;
    if (active_ != kNone) {
        ++sends_;
        sendDamaged_ = false;
        resend_ = false;
        return;
    }
    if (storage_->waitingCount == 0) return;
    active_ = storage_->waiting[0];
    removeWaiting(0);
    sends_ = 1;
    damaged_ = 0;
    sendDamaged_ = false;
    damageUnclear_ = false;
    resend_ = false;
    firstSentMs_ = nowMs;
    Command& command = storage_->commands[active_];
    command.stage = Stage::AwaitAck;
    command.id = nextId_;
    advanceId(1);
    if (!command.retried) report(active_, ZwaveStatus::Sent);
}

// ---- Answers ----

// The next command may go out from here on.
void ZwaveControl::awaitResult(uint32_t nowMs) {
    Command& command = storage_->commands[active_];
    command.stage = Stage::AwaitResult;
    command.sinceMs = nowMs;
    active_ = kNone;
}

uint8_t ZwaveControl::findId(uint16_t id) const {
    for (uint8_t index = 0; index < kMaxCommands; ++index) {
        const Command& command = storage_->commands[index];
        if (command.id == id && (command.stage == Stage::AwaitAck ||
                                 command.stage == Stage::AwaitResult)) {
            return index;
        }
    }
    return kNone;
}

uint8_t ZwaveControl::applyReply(const ZwaveRecord& record, uint32_t nowMs) {
    if (storage_ == nullptr) return 0;
    const uint8_t index =
        record.reply.id == 0 ? kNone : findId(record.reply.id);
    if (record.type == ZwaveRecordType::Ack) {
        uint8_t refused = 0;
        if (index != kNone && record.reply.reply == ZwaveReply::No &&
            record.reply.reason == ZwaveReason::Property &&
            storage_->commands[index].property == ZwaveProperty::Lock &&
            !storage_->commands[index].accepted) {
            refused = storage_->commands[index].node;
        }
        applyAck(record.reply, nowMs);
        return refused;
    }
    // Also right without an ack: that one may have been lost.
    if (record.type != ZwaveRecordType::Result || index == kNone) return 0;
    switch (record.reply.reply) {
        case ZwaveReply::Ok:
            finish(index, ZwaveStatus::Done);
            break;
        case ZwaveReply::Time:
            noAnswer(index);
            break;
        default:
            finish(index, ZwaveStatus::Failed, ZwaveFailure::Device);
            break;
    }
    return 0;
}

void ZwaveControl::applyAck(const ZwaveReplyRecord& reply, uint32_t nowMs) {
    // Without an id it can only belong to the command that waits for its ack.
    const uint8_t index = reply.id == 0 ? active_ : findId(reply.id);
    if (index == kNone) return;
    Command& command = storage_->commands[index];
    if (command.accepted) return;  // The answer to a repeat.
    if (reply.reply == ZwaveReply::Ok) {
        if (reply.id == 0) return;
        command.accepted = true;
        command.sinceMs = nowMs;
        if (index == active_) awaitResult(nowMs);
        report(index, ZwaveStatus::Accepted);
        return;
    }
    if (reply.reason == ZwaveReason::Checksum) {
        if (index == active_) applyDamaged();
        return;
    }
    if (reply.reason == ZwaveReason::Duplicate && index == active_ &&
        !command.retried) {
        retryWithNewId();
        return;
    }
    // Late for the repeat, and nothing was heard about the first one. A panel
    // that remembers it repeats that answer, so this one has restarted since,
    // and may have run it before.
    if (reply.reason == ZwaveReason::Late && index == active_ &&
        damaged_ + 1 < sends_) {
        noAnswer(index);
        return;
    }
    finish(index, ZwaveStatus::Failed, failureFor(reply.reason));
}

// The panel did nothing with a damaged line, but it may have run the one sent
// before it, whose ack was then lost. Without an id there is also no telling
// which line an answer is about, so a second one for the same send counts for
// nothing and makes the outcome unclear. The end comes after the usual wait:
// an ack can still follow.
void ZwaveControl::applyDamaged() {
    if (sendDamaged_) {
        damageUnclear_ = true;
        return;
    }
    sendDamaged_ = true;
    ++damaged_;
    if (sends_ < 2) resend_ = true;
}

// The id was still in use from before a bridge restart, so nothing was done.
// The command goes back to the front; its time keeps running.
void ZwaveControl::retryWithNewId() {
    Command& command = storage_->commands[active_];
    command.retried = true;
    command.stage = Stage::Waiting;
    memmove(storage_->waiting + 1, storage_->waiting, storage_->waitingCount);
    storage_->waiting[0] = active_;
    ++storage_->waitingCount;
    active_ = kNone;
    advanceId(kDuplicateIdSkip);
}

void ZwaveControl::panelLost() {
    memset(pollNodes_, 0, sizeof(pollNodes_));
    if (storage_ == nullptr) return;
    for (uint8_t index = 0; index < kMaxCommands; ++index) {
        const Stage stage = storage_->commands[index].stage;
        if (stage == Stage::AwaitAck || stage == Stage::AwaitResult) {
            finish(index, ZwaveStatus::NoAnswer, ZwaveFailure::Restart);
        }
    }
}

void ZwaveControl::cancelWaiting() {
    while (storage_ != nullptr && storage_->waitingCount > 0) {
        const uint8_t index = storage_->waiting[0];
        removeWaiting(0);
        finish(index, ZwaveStatus::Failed, ZwaveFailure::Unavailable);
    }
}

// Never sent again: the device may have acted. Its state tells.
void ZwaveControl::noAnswer(uint8_t index) {
    askState(storage_->commands[index].node);
    finish(index, ZwaveStatus::NoAnswer);
}

void ZwaveControl::askState(uint8_t node) {
    pollNodes_[node / 8] |= static_cast<uint8_t>(1U << (node % 8));
}

uint8_t ZwaveControl::pollNode() const {
    uint8_t node = lastPolled_;
    for (uint8_t step = 0; step < kZwaveMaxNode; ++step) {
        node = node % kZwaveMaxNode + 1;
        if ((pollNodes_[node / 8] >> (node % 8) & 1) != 0) return node;
    }
    return 0;
}

void ZwaveControl::popPoll(uint8_t node) {
    lastPolled_ = node;
    pollNodes_[node / 8] &= static_cast<uint8_t>(~(1U << (node % 8)));
}

// ---- Reports ----

void ZwaveControl::finish(uint8_t index, ZwaveStatus status,
                          ZwaveFailure failure) {
    Command& command = storage_->commands[index];
    command.stage = Stage::Ended;
    command.end = status;
    command.failure = failure;
    if (index == active_) active_ = kNone;
    report(index, status);
}

void ZwaveControl::report(uint8_t index, ZwaveStatus status) {
    constexpr uint16_t kCapacity = kMaxCommands * 3;
    static_assert(kCapacity <= UINT8_MAX, "counts are 8 bits");
    const uint16_t position =
        (storage_->firstReport + storage_->reportCount) % kCapacity;
    storage_->reports[position] = {index, status};
    ++storage_->reportCount;
}

bool ZwaveControl::peekReport(Report& report) const {
    if (storage_ == nullptr || storage_->reportCount == 0) return false;
    const Storage::Entry& entry = storage_->reports[storage_->firstReport];
    const Command& command = storage_->commands[entry.command];
    const bool last = entry.status >= ZwaveStatus::Done;
    report = Report{command.requestId, command.node,   command.channel,
                    command.property,  entry.status,
                    last ? command.failure : ZwaveFailure::None};
    return true;
}

void ZwaveControl::popReport() {
    if (storage_ == nullptr || storage_->reportCount == 0) return;
    const Storage::Entry& entry = storage_->reports[storage_->firstReport];
    if (entry.status >= ZwaveStatus::Done) {
        storage_->commands[entry.command] = Command{};
    }
    storage_->firstReport =
        (storage_->firstReport + 1) % (kMaxCommands * 3);
    --storage_->reportCount;
}
