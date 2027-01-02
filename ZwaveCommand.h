#pragma once

#include "ZwaveDevices.h"

// Builds the zwb_ command lines. Nothing from MQTT reaches the console as
// text: a line is only made from numbers and words checked here, against what
// the panel said about the device. Lines have no line end.

// Room for the longest line and its terminator.
constexpr size_t kZwaveCommandSize = 64;
// The panel refuses a command that it only runs after this. A repeat must be
// the same line, and sent within this time.
constexpr uint32_t kZwaveCommandLifeSeconds = 10;
// Higher ids are kept for commands typed by hand.
constexpr uint16_t kZwaveMaxCommandId = 59999;

enum class ZwaveCheck : uint8_t {
    Ok,
    NotReady,  // No complete list since the last panel start.
    Control,   // The panel cannot control anything, or not this device.
    Node,      // No such device or channel.
    Property,  // The device does not have it, or it can only be read.
    Value,     // Out of range, or not supported by this thermostat.
    Clock,     // The panel's uptime is not known well enough.
    Id,        // The caller's mistake: 0 or too high.
};
// The word for command_status; the same as the panel's where there is one.
const char* zwaveWord(ZwaveCheck check);

// zwb_hello, zwb_push 1, zwb_list and zwb_get. False for None or a bad node.
bool buildZwaveStep(const ZwaveStep& step, char (&line)[kZwaveCommandSize]);
// zwb_hello before there is a table to ask for steps.
constexpr ZwaveStep kZwaveHelloStep{ZwaveStepKind::Hello, 0};
constexpr char kZwavePushOffCommand[] = "zwb_push 0";

// Both leave the line empty unless the answer is Ok.
ZwaveCheck buildZwavePoll(const ZwaveDevices& devices, uint8_t node,
                          char (&line)[kZwaveCommandSize]);
// Every known device can be pinged, with channel 0 and value 1, if the panel
// can. Otherwise value is as in ZwaveStateRecord. A setpoint has to be a step
// of the thermostat; rounding is up to the caller.
ZwaveCheck buildZwaveSet(const ZwaveDevices& devices, uint32_t nowMs,
                         uint16_t id, uint8_t node, uint8_t channel,
                         ZwaveProperty property, int16_t value,
                         char (&line)[kZwaveCommandSize]);
