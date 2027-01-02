#pragma once

#include <stddef.h>
#include <stdint.h>

// Parser for the "ZWB1" records the panel prints about its Z-Wave devices.
// Plain C++ without Arduino types, so the host tests can build it.

// Longest record, from the Z of ZWB1 to the last checksum digit.
constexpr size_t kZwaveMaxRecordLength = 160;
// Longer names are cut. The record limit leaves room for about 90 characters.
constexpr size_t kZwaveMaxNameLength = 40;
constexpr uint8_t kZwaveMaxNode = 232;
constexpr uint8_t kZwaveMaxChannel = 127;

// A value the panel does not know ("val=-"). Outside the range of every real
// value, so it can never be read as off, closed or locked.
constexpr int16_t kZwaveUnknown = INT16_MIN;
// "bat=low": the device gave a warning instead of a percentage.
constexpr int16_t kZwaveBatteryLow = -1;
constexpr uint8_t kZwaveZoneUnknown = 255;
constexpr uint16_t kZwaveCountUnknown = UINT16_MAX;

enum class ZwaveParse : uint8_t {
    NoMarker,     // Not a record; let the other parsers have the line.
    Damaged,      // Marker found, but cut, overlong or checksum wrong.
    Malformed,    // Checksum good, contents break the format: a panel bug.
    UnknownType,  // Good record of a type this version does not know.
    Partial,      // A dev, cap or st record whose node can be read, but not
                  // all else. What can't be read is unknown in the record.
    Valid,
};

enum class ZwaveRecordType : uint8_t {
    Hello, Device, Capability, State, Removed, Push, End, Ack, Result
};

enum class ZwaveKind : uint8_t {
    Switch, Dimmer, Lock, Thermostat, Sensor, Other  // Also unknown words.
};
enum class ZwaveSecurity : uint8_t {
    None, S0, S2Unauthenticated, S2Authenticated, S2Access, Unknown
};
enum class ZwaveReachable : uint8_t { No, Yes, Unknown };
enum class ZwaveSource : uint8_t { Reported, Polled, Old };
enum class ZwaveProperty : uint8_t {
    On, Level, Lock, Temperature, Unit, Mode, Fan, Heat, Cool, Open, Battery,
    Ping,  // Only for a command: it changes nothing. Never in a record.
    Unknown
};

// Values of the properties that are words, in ZwaveStateRecord::value.
enum ZwaveLockValue : int16_t {
    kZwaveUnlocked, kZwaveLocked, kZwaveJammed
};
enum ZwaveUnitValue : int16_t { kZwaveCelsius, kZwaveFahrenheit };
enum ZwaveModeValue : int16_t {
    kZwaveModeOff, kZwaveModeHeat, kZwaveModeCool, kZwaveModeAuto,
    kZwaveModeAux
};
enum ZwaveFanValue : int16_t { kZwaveFanAuto, kZwaveFanOn, kZwaveFanCirculate };

enum class ZwaveReply : uint8_t { Ok, No, Fail, Time };
enum class ZwaveReason : uint8_t {
    Arguments, Node, Property, Value, Busy, Dead, Checksum, Duplicate, Late,
    Unknown
};

struct ZwaveHelloRecord {
    uint16_t version;
    uint8_t deviceCount;
    bool control;  // The panel accepts zwb_set and zwb_poll.
    bool ping;     // It also knows the property ping.
    uint32_t build;
    uint32_t boot;
    uint32_t uptime;  // Seconds.
};

struct ZwaveDeviceRecord {
    uint8_t node;
    ZwaveKind kind;
    uint8_t channels;
    ZwaveSecurity security;
    ZwaveReachable reachable;
    uint8_t zone;  // 0 = no alarm zone, kZwaveZoneUnknown = not known.
    bool controllable;
    // cap and st records that belong to it, or kZwaveCountUnknown.
    uint16_t recordCount;
    // Valid UTF-8 without control characters (below 0x20, and 0x7F); each
    // such byte arrives as '?'. Quotes and backslashes are possible: escape
    // them for JSON. May be empty.
    char name[kZwaveMaxNameLength + 1];
};

struct ZwaveStateRecord {
    uint8_t node;
    uint8_t channel;
    ZwaveProperty property;
    ZwaveSource source;
    // 0/1, 0-99 and percentages as they are, temperatures in tenths, words as
    // the enums above, or kZwaveUnknown.
    int16_t value;
};

// What a thermostat accepts for one property.
struct ZwaveCapabilityRecord {
    uint8_t node;
    uint8_t channel;
    ZwaveProperty property;
    // Mode and Fan: one bit per supported enum value.
    uint8_t values;
    // Heat and Cool, in tenths, or kZwaveUnknown.
    int16_t minimum;
    int16_t maximum;
    int16_t step;
};

struct ZwaveRemovedRecord {
    uint8_t node;
};

struct ZwavePushRecord {
    bool on;
    uint16_t lastSequence;
};

struct ZwaveEndRecord {
    uint8_t node;  // 0 for a list page.
    uint8_t next;  // First node of the next page, or 0.
    bool push;
    uint16_t count;
    uint16_t lastSequence;
    uint32_t boot;
    uint32_t uptime;
};

struct ZwaveReplyRecord {
    uint16_t id;  // 0 when the panel could not trust or read it.
    ZwaveReply reply;
    ZwaveReason reason;  // Only for an ack with reply No.
};

// Only the member named by type is filled in.
struct ZwaveRecord {
    ZwaveRecordType type;
    // The q of a pushed record; 0 for a record of a list or get.
    uint16_t sequence;
    union {
        ZwaveHelloRecord hello;
        ZwaveDeviceRecord device;
        ZwaveCapabilityRecord capability;
        ZwaveRemovedRecord removed;
        ZwavePushRecord push;
        ZwaveStateRecord state;
        ZwaveEndRecord end;
        ZwaveReplyRecord reply;  // Ack and Result.
    };
};

uint16_t zwaveCrc16(const char* data, size_t length);

// Reads the next record of a line. A line can hold several when a line end was
// lost, so start with offset 0 and repeat until the answer is NoMarker. The
// line needs no terminator and may hold any bytes. record is only meaningful
// when the answer is Valid or Partial. start gets the place of the marker; the
// record ends at offset, unless it is Damaged: then there is no telling.
ZwaveParse parseZwaveRecord(const char* line, size_t length, size_t& offset,
                            ZwaveRecord& record, size_t* start = nullptr);

// The words used in the records, for topics and JSON. Unknown gives "unknown".
const char* zwaveWord(ZwaveKind kind);
const char* zwaveWord(ZwaveSecurity security);
const char* zwaveWord(ZwaveSource source);
const char* zwaveWord(ZwaveProperty property);
const char* zwaveWord(ZwaveReply reply);
const char* zwaveWord(ZwaveReason reason);

// Writes a value as the panel would print it, such as "1", "21.5" or "locked".
// False for an unknown value, so a caller cannot publish it as a real one.
bool zwaveValueText(ZwaveProperty property, int16_t value, char* out,
                    size_t size);

// The reverse, for text that comes from MQTT. False when it is not exactly a
// known word or a number in range; "-" is not a value either.
bool parseZwaveProperty(const char* text, ZwaveProperty& property);
bool parseZwaveValue(const char* text, ZwaveProperty property, int16_t& value);
