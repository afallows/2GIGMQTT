#include "ZwaveRecord.h"

#include <stdio.h>
#include <string.h>

namespace {
constexpr char kMarker[] = "ZWB1 ";
constexpr size_t kMarkerLength = sizeof(kMarker) - 1;
constexpr size_t kChecksumLength = 6;  // Space, '*' and four digits.

enum Key : uint8_t {
    kType, kVersion, kBuild, kBoot, kUptime, kSet, kDevices, kNode, kKind,
    kChannels, kSecurity, kReachable, kZone, kControl, kRecords, kName,
    kChannel, kProperty, kValues, kMinimum, kMaximum, kStep, kValue, kSource,
    kSequence, kOn, kOf, kCount, kNext, kPush, kLastSequence, kId, kReply,
    kReason, kPing, kKeyCount
};
const char* const kKeys[] = {
    "t",   "v",    "build", "boot", "up",  "set",  "dev",  "n",   "k",
    "ch",  "sec",  "ok",    "zone", "ctl", "nr",   "name", "c",   "p",
    "vals", "min", "max",   "step", "val", "src",  "q",    "on",  "of",
    "cnt", "next", "push",  "lq",   "id",  "r",    "e",
    "ping"};

// Each list is in the order of its enum.
const char* const kTypes[] = {"hello", "dev",  "cap", "st", "del",
                              "push",  "end", "ack", "res"};
const char* const kKinds[] = {"switch",     "dimmer", "lock",
                              "thermostat", "sensor", "other"};
const char* const kSecurities[] = {"none", "s0", "s2u", "s2a", "s2c"};
const char* const kSources[] = {"rep", "poll", "old"};
const char* const kProperties[] = {"on",   "level", "lock", "temp",
                                   "unit", "mode",  "fan",  "heat",
                                   "cool", "open",  "bat",  "ping"};
const char* const kLocks[] = {"unlocked", "locked", "jammed"};
const char* const kUnits[] = {"C", "F"};
const char* const kModes[] = {"off", "heat", "cool", "auto", "aux"};
const char* const kFans[] = {"auto", "on", "circ"};
const char* const kReplies[] = {"ok", "no", "fail", "time"};
const char* const kReasons[] = {"args", "node", "prop", "value", "busy",
                                "dead", "crc",  "dup",  "late"};

template <typename T, size_t N>
constexpr uint8_t countOf(T (&)[N]) {
    return N;
}
static_assert(countOf(kKeys) == kKeyCount, "one name per key");
// Without ping, which is no property of a device.
constexpr uint8_t kDeviceProperties = countOf(kProperties) - 1;

// Part of the line; data is null for a field that is missing.
struct Text {
    const char* data;
    size_t length;

    bool is(const char* word) const {
        return data != nullptr && strlen(word) == length &&
               memcmp(data, word, length) == 0;
    }
};

int findWord(const Text& text, const char* const* words, uint8_t count) {
    for (uint8_t index = 0; index < count; ++index) {
        if (text.is(words[index])) return index;
    }
    return -1;
}

const char* wordAt(const char* const* words, uint8_t count, int index) {
    return index >= 0 && index < count ? words[index] : "unknown";
}

bool parseNumber(const Text& text, uint32_t maximum, uint32_t& value) {
    if (text.length == 0) return false;
    value = 0;
    for (size_t index = 0; index < text.length; ++index) {
        const uint32_t digit = static_cast<uint8_t>(text.data[index]) - '0';
        if (digit > 9 || digit > maximum || value > (maximum - digit) / 10) {
            return false;
        }
        value = value * 10 + digit;
    }
    return true;
}

template <typename T>
bool readNumber(const Text& text, uint32_t minimum, uint32_t maximum,
                T& target) {
    uint32_t value;
    if (!parseNumber(text, maximum, value) || value < minimum) return false;
    target = static_cast<T>(value);
    return true;
}

// "21.5" becomes 215. A whole number is accepted as well.
bool parseTenths(Text text, int16_t& target) {
    const bool negative = text.length > 0 && text.data[0] == '-';
    if (negative) {
        ++text.data;
        --text.length;
    }
    uint32_t tenth = 0;
    if (text.length >= 2 && text.data[text.length - 2] == '.') {
        if (!parseNumber(Text{text.data + text.length - 1, 1}, 9, tenth)) {
            return false;
        }
        text.length -= 2;
    }
    uint32_t whole;
    if (!parseNumber(text, 999, whole)) return false;
    const int value = static_cast<int>(whole * 10 + tenth);
    target = static_cast<int16_t>(negative ? -value : value);
    return true;
}

// Words this version does not know become unknown rather than being dropped:
// keeping the previous value would show a state the device has left.
int16_t wordValue(const Text& text, const char* const* words, uint8_t count) {
    const int index = findWord(text, words, count);
    return index < 0 ? kZwaveUnknown : static_cast<int16_t>(index);
}

bool parseValue(const Text& text, ZwaveProperty property, int16_t& value) {
    if (text.length == 0) return false;
    value = kZwaveUnknown;
    if (text.is("-")) return true;
    switch (property) {
        case ZwaveProperty::On:
        case ZwaveProperty::Open:
            return readNumber(text, 0, 1, value);
        case ZwaveProperty::Level:
            return readNumber(text, 0, 99, value);
        case ZwaveProperty::Battery:
            if (text.is("low")) {
                value = kZwaveBatteryLow;
                return true;
            }
            return readNumber(text, 0, 100, value);
        case ZwaveProperty::Temperature:
        case ZwaveProperty::Heat:
        case ZwaveProperty::Cool:
            return parseTenths(text, value);
        case ZwaveProperty::Lock:
            value = wordValue(text, kLocks, countOf(kLocks));
            return true;
        case ZwaveProperty::Unit:
            value = wordValue(text, kUnits, countOf(kUnits));
            return true;
        case ZwaveProperty::Mode:
            value = wordValue(text, kModes, countOf(kModes));
            return true;
        case ZwaveProperty::Fan:
            value = wordValue(text, kFans, countOf(kFans));
            return true;
        case ZwaveProperty::Ping:
        case ZwaveProperty::Unknown:
            break;
    }
    return true;
}

int hexDigit(char character, bool lowercaseAllowed) {
    if (character >= '0' && character <= '9') return character - '0';
    if (character >= 'A' && character <= 'F') return character - 'A' + 10;
    if (lowercaseAllowed && character >= 'a' && character <= 'f') {
        return character - 'a' + 10;
    }
    return -1;
}

// Length of the UTF-8 character at data, or 0 when it is not a valid one.
size_t characterLength(const uint8_t* data, size_t available) {
    const uint8_t lead = data[0];
    if (lead < 0x80) return lead < 0x20 || lead == 0x7F ? 0 : 1;
    const size_t length = lead >= 0xC2 && lead <= 0xDF   ? 2
                          : lead >= 0xE0 && lead <= 0xEF ? 3
                          : lead >= 0xF0 && lead <= 0xF4 ? 4
                                                         : 0;
    if (length == 0 || length > available) return 0;
    for (size_t index = 1; index < length; ++index) {
        if ((data[index] & 0xC0) != 0x80) return 0;
    }
    // Overlong forms, surrogates and values past the end of Unicode.
    if ((lead == 0xE0 && data[1] < 0xA0) || (lead == 0xED && data[1] > 0x9F) ||
        (lead == 0xF0 && data[1] < 0x90) || (lead == 0xF4 && data[1] > 0x8F)) {
        return 0;
    }
    return length;
}

// The whole name is checked, including the part that does not fit.
bool parseName(const Text& text, char (&name)[kZwaveMaxNameLength + 1]) {
    if (text.data == nullptr) return false;
    name[0] = '\0';
    if (text.is("-")) return true;
    uint8_t raw[kZwaveMaxRecordLength];
    size_t length = 0;
    for (size_t index = 0; index < text.length; ++index) {
        int character = text.data[index];
        if (character == '%') {
            if (text.length - index < 3) return false;
            const int high = hexDigit(text.data[index + 1], true);
            const int low = hexDigit(text.data[index + 2], true);
            if (high < 0 || low < 0) return false;
            character = high * 16 + low;
            index += 2;
        }
        raw[length++] = static_cast<uint8_t>(character);
    }
    // Invalid bytes would make the JSON unreadable for Home Assistant.
    size_t used = 0;
    for (size_t index = 0; index < length;) {
        const size_t size = characterLength(raw + index, length - index);
        const size_t needed = size == 0 ? 1 : size;
        if (used + needed > kZwaveMaxNameLength) break;
        if (size == 0) {
            name[used] = '?';
        } else {
            memcpy(name + used, raw + index, size);
        }
        used += needed;
        index += needed;
    }
    name[used] = '\0';
    return true;
}

bool splitFields(const char* body, size_t length, Text (&fields)[kKeyCount]) {
    size_t start = 0;
    while (start <= length) {
        size_t equals = length;
        size_t end = start;
        for (; end < length && body[end] != ' '; ++end) {
            if (body[end] < 0x21 || body[end] > 0x7E) return false;
            if (body[end] == '=' && equals == length) equals = end;
        }
        // Also catches two spaces in a row and a space at the end.
        if (equals == length || equals == start) return false;
        const int key = findWord(Text{body + start, equals - start}, kKeys,
                                 kKeyCount);
        if (key >= 0) {
            // Given twice, there is no telling which one is right.
            if (fields[key].data != nullptr) return false;
            fields[key] = Text{body + equals + 1, end - equals - 1};
        }
        start = end + 1;
    }
    return true;
}

// The records of a page are counted, and a device with a wrong count is read
// again. So a dev, cap or st record is used whenever it says which device it is
// about: otherwise one device with an odd value would keep the list incomplete
// for ever, and with it every other device unavailable.
ZwaveParse wholeIf(bool whole) {
    return whole ? ZwaveParse::Valid : ZwaveParse::Partial;
}

ZwaveParse parseDevice(const Text (&fields)[kKeyCount],
                       ZwaveDeviceRecord& device) {
    const Text& kind = fields[kKind];
    const Text& security = fields[kSecurity];
    const Text& reachable = fields[kReachable];
    const Text& zone = fields[kZone];
    const Text& control = fields[kControl];
    if (!readNumber(fields[kNode], 1, kZwaveMaxNode, device.node)) {
        return ZwaveParse::Malformed;
    }
    bool whole = kind.length != 0 && security.length != 0;
    if (!readNumber(fields[kRecords], 0, kZwaveCountUnknown - 1,
                    device.recordCount)) {
        device.recordCount = kZwaveCountUnknown;
        whole = false;
    }
    const int kindIndex = findWord(kind, kKinds, countOf(kKinds));
    device.kind = kindIndex < 0 ? ZwaveKind::Other
                                : static_cast<ZwaveKind>(kindIndex);
    const int securityIndex =
        findWord(security, kSecurities, countOf(kSecurities));
    device.security = securityIndex < 0
                          ? ZwaveSecurity::Unknown
                          : static_cast<ZwaveSecurity>(securityIndex);
    if (reachable.is("-")) {
        device.reachable = ZwaveReachable::Unknown;
    } else if (!readNumber(reachable, 0, 1, device.reachable)) {
        device.reachable = ZwaveReachable::Unknown;
        whole = false;
    }
    if (zone.is("-")) {
        device.zone = kZwaveZoneUnknown;
    } else if (!readNumber(zone, 0, kZwaveZoneUnknown - 1, device.zone)) {
        device.zone = kZwaveZoneUnknown;
        whole = false;
    }
    device.controllable = true;
    if (control.is("-")) {
        device.controllable = false;
    } else if (control.data != nullptr &&
               !readNumber(control, 0, 1, device.controllable)) {
        device.controllable = false;
        whole = false;
    }
    if (!readNumber(fields[kChannels], 1, kZwaveMaxChannel, device.channels)) {
        // As the panel itself describes a device it hasn't read fully.
        device.channels = 1;
        device.controllable = false;
        whole = false;
    }
    if (!parseName(fields[kName], device.name)) {
        device.name[0] = '\0';
        whole = false;
    }
    return wholeIf(whole);
}

ZwaveParse parseState(const Text (&fields)[kKeyCount],
                      ZwaveStateRecord& state) {
    if (!readNumber(fields[kNode], 1, kZwaveMaxNode, state.node)) {
        return ZwaveParse::Malformed;
    }
    const bool placed =
        readNumber(fields[kChannel], 0, kZwaveMaxChannel, state.channel) &&
        fields[kProperty].length != 0;
    if (!placed) state.channel = 0;
    const int property =
        findWord(fields[kProperty], kProperties, kDeviceProperties);
    state.property = property < 0 || !placed
                         ? ZwaveProperty::Unknown
                         : static_cast<ZwaveProperty>(property);
    // An unknown source is trusted least.
    const int source = findWord(fields[kSource], kSources, countOf(kSources));
    state.source =
        source < 0 ? ZwaveSource::Old : static_cast<ZwaveSource>(source);
    const bool valued = parseValue(fields[kValue], state.property, state.value);
    if (!valued) state.value = kZwaveUnknown;
    return wholeIf(placed && valued && fields[kSource].length != 0);
}

// "off,heat,cool" becomes one bit per word. A word this version does not know
// is left out, as it could not be set either.
bool parseWordSet(Text list, const char* const* words, uint8_t count,
                  uint8_t& values) {
    values = 0;
    if (list.length == 0) return false;
    if (list.is("-")) return true;
    size_t start = 0;
    while (start <= list.length) {
        size_t end = start;
        while (end < list.length && list.data[end] != ',') ++end;
        if (end == start) return false;
        const int index =
            findWord(Text{list.data + start, end - start}, words, count);
        if (index >= 0) values |= static_cast<uint8_t>(1 << index);
        start = end + 1;
    }
    return true;
}

bool parseLimit(const Text& text, int16_t& limit) {
    limit = kZwaveUnknown;
    return text.is("-") || parseTenths(text, limit);
}

ZwaveParse parseCapability(const Text (&fields)[kKeyCount],
                           ZwaveCapabilityRecord& capability) {
    if (!readNumber(fields[kNode], 1, kZwaveMaxNode, capability.node)) {
        return ZwaveParse::Malformed;
    }
    const bool placed = readNumber(fields[kChannel], 0, kZwaveMaxChannel,
                                   capability.channel) &&
                        fields[kProperty].length != 0;
    if (!placed) capability.channel = 0;
    const int property =
        findWord(fields[kProperty], kProperties, kDeviceProperties);
    capability.property = property < 0 || !placed
                              ? ZwaveProperty::Unknown
                              : static_cast<ZwaveProperty>(property);
    capability.values = 0;
    capability.minimum = kZwaveUnknown;
    capability.maximum = kZwaveUnknown;
    capability.step = kZwaveUnknown;
    bool whole = true;
    switch (capability.property) {
        case ZwaveProperty::Mode:
            whole = parseWordSet(fields[kValues], kModes, countOf(kModes),
                                 capability.values);
            break;
        case ZwaveProperty::Fan:
            whole = parseWordSet(fields[kValues], kFans, countOf(kFans),
                                 capability.values);
            break;
        case ZwaveProperty::Heat:
        case ZwaveProperty::Cool: {
            const bool minimum =
                parseLimit(fields[kMinimum], capability.minimum);
            const bool maximum =
                parseLimit(fields[kMaximum], capability.maximum);
            const bool step = parseLimit(fields[kStep], capability.step) &&
                              (capability.step == kZwaveUnknown ||
                               capability.step > 0);
            const bool ordered = capability.minimum == kZwaveUnknown ||
                                 capability.maximum == kZwaveUnknown ||
                                 capability.minimum <= capability.maximum;
            if (!minimum || !ordered) capability.minimum = kZwaveUnknown;
            if (!maximum || !ordered) capability.maximum = kZwaveUnknown;
            if (!step) capability.step = kZwaveUnknown;
            whole = minimum && maximum && step && ordered;
            break;
        }
        default:
            capability.property = ZwaveProperty::Unknown;
            break;
    }
    return wholeIf(placed && whole);
}

bool parseHello(const Text (&fields)[kKeyCount], ZwaveHelloRecord& hello) {
    hello.control = false;
    hello.ping = fields[kPing].is("1");
    return readNumber(fields[kVersion], 1, UINT16_MAX, hello.version) &&
           readNumber(fields[kBuild], 0, UINT32_MAX, hello.build) &&
           readNumber(fields[kBoot], 0, UINT32_MAX, hello.boot) &&
           readNumber(fields[kUptime], 0, UINT32_MAX, hello.uptime) &&
           readNumber(fields[kDevices], 0, kZwaveMaxNode, hello.deviceCount) &&
           (fields[kSet].data == nullptr ||
            readNumber(fields[kSet], 0, 1, hello.control));
}

bool parseEnd(const Text (&fields)[kKeyCount], ZwaveEndRecord& end) {
    end.node = 0;
    return (fields[kOf].is("list") ||
            readNumber(fields[kOf], 1, kZwaveMaxNode, end.node)) &&
           readNumber(fields[kCount], 0, UINT16_MAX, end.count) &&
           readNumber(fields[kNext], 0, kZwaveMaxNode, end.next) &&
           readNumber(fields[kBoot], 0, UINT32_MAX, end.boot) &&
           readNumber(fields[kUptime], 0, UINT32_MAX, end.uptime) &&
           readNumber(fields[kPush], 0, 1, end.push) &&
           readNumber(fields[kLastSequence], 0, UINT16_MAX, end.lastSequence);
}

bool parseReply(const Text (&fields)[kKeyCount], bool ack,
                ZwaveReplyRecord& reply) {
    if (fields[kId].is("-")) {
        reply.id = 0;
    } else if (!readNumber(fields[kId], 0, UINT16_MAX, reply.id)) {
        return false;
    }
    const int word = findWord(fields[kReply], kReplies, countOf(kReplies));
    if (word < 0) return false;
    reply.reply = static_cast<ZwaveReply>(word);
    if (reply.reply != ZwaveReply::Ok &&
        ack != (reply.reply == ZwaveReply::No)) {
        return false;
    }
    // A refusal still counts when its reason is missing or new.
    const int reason = findWord(fields[kReason], kReasons, countOf(kReasons));
    reply.reason =
        reason < 0 ? ZwaveReason::Unknown : static_cast<ZwaveReason>(reason);
    return true;
}

}  // namespace

uint16_t zwaveCrc16(const char* data, size_t length) {
    uint16_t crc = 0xFFFF;
    for (size_t index = 0; index < length; ++index) {
        crc ^= static_cast<uint16_t>(static_cast<uint8_t>(data[index]) << 8);
        for (uint8_t bit = 0; bit < 8; ++bit) {
            crc = static_cast<uint16_t>((crc & 0x8000) ? (crc << 1) ^ 0x1021
                                                       : crc << 1);
        }
    }
    return crc;
}

ZwaveParse parseZwaveRecord(const char* line, size_t length, size_t& offset,
                            ZwaveRecord& record, size_t* startAt) {
    while (offset + kMarkerLength <= length &&
           memcmp(line + offset, kMarker, kMarkerLength) != 0) {
        ++offset;
    }
    if (offset + kMarkerLength > length) return ZwaveParse::NoMarker;
    const char* start = line + offset;
    if (startAt != nullptr) *startAt = offset;
    size_t available = length - offset;
    if (available > kZwaveMaxRecordLength) available = kZwaveMaxRecordLength;
    // A cut record can have a good one inside its text, so after damage the
    // search goes on directly behind the marker.
    offset += kMarkerLength;

    // Values hold no spaces, so the first " *" is the checksum. Text after it
    // is other output that took the place of the line end.
    size_t end = kMarkerLength - 1;
    while (end + kChecksumLength <= available &&
           (start[end] != ' ' || start[end + 1] != '*')) {
        ++end;
    }
    if (end + kChecksumLength > available) return ZwaveParse::Damaged;
    uint16_t expected = 0;
    for (size_t index = end + 2; index < end + kChecksumLength; ++index) {
        const int digit = hexDigit(start[index], false);
        if (digit < 0) return ZwaveParse::Damaged;
        expected = static_cast<uint16_t>(expected << 4 | digit);
    }
    if (zwaveCrc16(start, end) != expected) return ZwaveParse::Damaged;
    // Past the whole record: a device name may end in "ZWB1".
    offset += end + kChecksumLength - kMarkerLength;

    Text fields[kKeyCount]{};
    if (end <= kMarkerLength ||
        !splitFields(start + kMarkerLength, end - kMarkerLength, fields) ||
        fields[kType].length == 0) {
        return ZwaveParse::Malformed;
    }
    const int type = findWord(fields[kType], kTypes, countOf(kTypes));
    if (type < 0) return ZwaveParse::UnknownType;
    record.type = static_cast<ZwaveRecordType>(type);
    record.sequence = 0;
    if (fields[kSequence].data != nullptr &&
        !readNumber(fields[kSequence], 1, UINT16_MAX, record.sequence)) {
        return ZwaveParse::Malformed;
    }

    bool good = false;
    switch (record.type) {
        case ZwaveRecordType::Hello:
            good = parseHello(fields, record.hello);
            break;
        case ZwaveRecordType::Device:
            return parseDevice(fields, record.device);
        case ZwaveRecordType::Capability:
            return parseCapability(fields, record.capability);
        case ZwaveRecordType::State:
            return parseState(fields, record.state);
        case ZwaveRecordType::Removed:
            good = record.sequence != 0 &&
                   readNumber(fields[kNode], 1, kZwaveMaxNode,
                              record.removed.node);
            break;
        case ZwaveRecordType::Push:
            good = readNumber(fields[kOn], 0, 1, record.push.on) &&
                   readNumber(fields[kLastSequence], 0, UINT16_MAX,
                              record.push.lastSequence);
            break;
        case ZwaveRecordType::End:
            good = parseEnd(fields, record.end);
            break;
        case ZwaveRecordType::Ack:
        case ZwaveRecordType::Result:
            good = parseReply(fields, record.type == ZwaveRecordType::Ack,
                              record.reply);
            break;
    }
    return good ? ZwaveParse::Valid : ZwaveParse::Malformed;
}

const char* zwaveWord(ZwaveKind kind) {
    return wordAt(kKinds, countOf(kKinds), static_cast<int>(kind));
}

const char* zwaveWord(ZwaveSecurity security) {
    return wordAt(kSecurities, countOf(kSecurities),
                  static_cast<int>(security));
}

const char* zwaveWord(ZwaveSource source) {
    return wordAt(kSources, countOf(kSources), static_cast<int>(source));
}

const char* zwaveWord(ZwaveProperty property) {
    return wordAt(kProperties, countOf(kProperties),
                  static_cast<int>(property));
}

const char* zwaveWord(ZwaveReply reply) {
    return wordAt(kReplies, countOf(kReplies), static_cast<int>(reply));
}

const char* zwaveWord(ZwaveReason reason) {
    return wordAt(kReasons, countOf(kReasons), static_cast<int>(reason));
}

bool zwaveValueText(ZwaveProperty property, int16_t value, char* out,
                    size_t size) {
    if (size == 0) return false;
    out[0] = '\0';
    if (value == kZwaveUnknown || property == ZwaveProperty::Unknown) {
        return false;
    }
    const char* word = nullptr;
    int written;
    switch (property) {
        case ZwaveProperty::Lock:
            word = wordAt(kLocks, countOf(kLocks), value);
            break;
        case ZwaveProperty::Unit:
            word = wordAt(kUnits, countOf(kUnits), value);
            break;
        case ZwaveProperty::Mode:
            word = wordAt(kModes, countOf(kModes), value);
            break;
        case ZwaveProperty::Fan:
            word = wordAt(kFans, countOf(kFans), value);
            break;
        case ZwaveProperty::Battery:
            if (value == kZwaveBatteryLow) word = "low";
            break;
        default:
            break;
    }
    if (word != nullptr) {
        written = snprintf(out, size, "%s", word);
    } else if (property == ZwaveProperty::Temperature ||
               property == ZwaveProperty::Heat ||
               property == ZwaveProperty::Cool) {
        const int tenths = value < 0 ? -value : value;
        written = snprintf(out, size, "%s%d.%d", value < 0 ? "-" : "",
                           tenths / 10, tenths % 10);
    } else {
        written = snprintf(out, size, "%d", value);
    }
    return written > 0 && static_cast<size_t>(written) < size;
}

bool parseZwaveProperty(const char* text, ZwaveProperty& property) {
    const int index =
        findWord(Text{text, strlen(text)}, kProperties, kDeviceProperties);
    if (index < 0) return false;
    property = static_cast<ZwaveProperty>(index);
    return true;
}

bool parseZwaveValue(const char* text, ZwaveProperty property,
                     int16_t& value) {
    return parseValue(Text{text, strlen(text)}, property, value) &&
           value != kZwaveUnknown;
}
