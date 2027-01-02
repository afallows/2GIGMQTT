#pragma once

#include "ZwaveCommand.h"

// Commands from MQTT for Z-Wave devices: reads the message, keeps the queue,
// and follows each command until its end. Every command that is taken gets
// exactly one final report, whatever happens to the panel or the connection.
// Plain C++; the caller sends the lines and passes the panel's answers in.

enum class ZwaveStatus : uint8_t {
    Sent, Accepted, Done, Failed, NoAnswer, Expired,
    Unknown  // Only of a ping: the panel can't tell.
};
// The reasons of command_status. None gives an empty reason.
enum class ZwaveFailure : uint8_t {
    None, Invalid, Unsupported, Unavailable, Busy, Node, Property, Value,
    NotControllable, Dead, Late, Device, Damaged, Restart
};
const char* zwaveWord(ZwaveStatus status);
const char* zwaveWord(ZwaveFailure failure);

constexpr size_t kZwaveMaxRequestId = 32;

class ZwaveControl {
  public:
    static constexpr uint8_t kMaxWaiting = 32;
    // Commands the panel has, but has not finished.
    static constexpr uint8_t kMaxRunning = 32;
    // The rest is for commands that only wait for their report: refused ones,
    // and finished ones while MQTT is down.
    static constexpr uint8_t kMaxCommands = 80;
    // Pings have their own room, so that they can't take that of a command.
    static constexpr uint8_t kMaxPings = 32;
    static constexpr uint32_t kPingExpiryMs = 60000;
    // From sending it. The panel must start a ping within the life of the line
    // and be done 27 seconds later. Until then another one to the same device
    // would spoil the result. The rest is for rounding and the console.
    static constexpr uint32_t kPingTimeoutMs =
        kZwaveCommandLifeSeconds * 1000 + 30000;
    // How long a device gets to answer a zwb_poll that stands in for a ping.
    static constexpr uint32_t kPollAnswerMs = 5000;
    static constexpr uint32_t kLockExpiryMs = 10000;
    static constexpr uint32_t kExpiryMs = 30000;
    static constexpr uint32_t kAckTimeoutMs = 3000;
    static constexpr uint32_t kResultTimeoutMs = 30000;

    struct Report {
        const char* requestId;  // Checked characters; safe in JSON.
        uint8_t node;           // 0 when the message had none.
        uint8_t channel;
        ZwaveProperty property;
        ZwaveStatus status;
        ZwaveFailure failure;
    };

    ZwaveControl() = default;
    ~ZwaveControl();
    ZwaveControl(const ZwaveControl&) = delete;
    ZwaveControl& operator=(const ZwaveControl&) = delete;

    // The panel may still remember ids from before a bridge restart, so they
    // start at a random number.
    void begin(uint32_t random);

    // One zwave/set or zwave/ping message. panel says why nothing can be
    // controlled now.
    void request(const char* json, size_t length, const ZwaveDevices& devices,
                 ZwaveFailure panel, uint32_t nowMs, bool ping = false);

    // Returns a node that was silent after a ping by zwb_poll, to be read once
    // from the panel, or 0.
    uint8_t loop(uint32_t nowMs);
    // The line to send now, or null. Built anew each time, because it holds
    // its own expiry time. Call sent() directly after sending it.
    const char* nextLine(const ZwaveDevices& devices, uint32_t nowMs);
    // Returns the node if the line was a new ping, otherwise 0.
    uint8_t sent(uint32_t nowMs);
    struct Outcome {
        uint8_t refusedLock;   // The panel can't control this lock after all.
        uint8_t answeredPing;
    };
    // The nodes are 0 when there is nothing to say.
    Outcome applyReply(const ZwaveRecord& record, uint32_t nowMs);
    bool awaitingAck() const { return active_ != kNone; }

    // Nothing more will be heard about the commands that were sent. reason is
    // that for pings: those end here, sent or not, as this says nothing about
    // the device. Returns the node of a ping that the panel still had, or 0.
    uint8_t panelLost(ZwaveFailure reason);
    // Ends the commands that were not sent.
    void cancelWaiting();

    // A lock command goes out next. Those don't wait for anything else.
    bool lockWaiting() const;
    // A new ping goes out next, as nothing else is waiting.
    bool pingNext(uint32_t nowMs) const;
    // The device whose ping by zwb_poll waits longest, or 0.
    uint8_t pingToPoll(uint32_t nowMs) const;
    // Of the command that waits for its ack, or null.
    const char* activeRequestId() const;

    // Devices to ask for their state with zwb_poll. They take turns. This is
    // also how a panel without the property ping is made to ping a device.
    void askState(uint8_t node);
    uint8_t pollNode() const;
    // True when it was a ping.
    bool pollSent(uint8_t node, uint32_t nowMs);
    // It can't be asked: the device is gone.
    void dropPoll(uint8_t node);
    // The device sent a new value by itself or because it was asked.
    void deviceReported(uint8_t node);

    bool peekReport(Report& report) const;
    void popReport();

    // Messages that could not even be refused: too many at once.
    uint32_t droppedCount() const { return dropped_; }
    static size_t storageSize();

  private:
    static constexpr uint8_t kNone = 255;
    static constexpr uint8_t kSlots = kMaxCommands + kMaxPings;
    // At most three for a command: sent, accepted and its end. A ping has two.
    static constexpr uint16_t kMaxReports = kMaxCommands * 3 + kMaxPings * 2;
    enum class Stage : uint8_t {
        Free, Waiting, AwaitAck, AwaitResult,
        AwaitPoll, AwaitReport,  // A ping by zwb_poll, before and after that.
        Ended
    };
    struct Command {
        char requestId[kZwaveMaxRequestId + 1];
        uint8_t node;
        uint8_t channel;
        ZwaveProperty property;
        Stage stage;
        ZwaveStatus end;
        ZwaveFailure failure;
        bool retried;  // With a new id.
        bool accepted;
        int16_t value;
        uint16_t id;
        uint32_t receivedMs;
        // Start of the wait for the result. For a ping when it was sent.
        uint32_t sinceMs;
    };
    struct Storage;

    // Allocated by the first message, as few bridges ever get one.
    Storage* storage_ = nullptr;
    uint16_t nextId_ = 1;
    uint32_t dropped_ = 0;
    uint8_t pollNodes_[kZwaveMaxNode / 8 + 1]{};
    uint8_t lastPolled_ = 0;

    // The command whose ack is awaited. Only one at a time, because an ack
    // for a damaged line carries no id.
    uint8_t active_ = kNone;
    uint8_t sends_ = 0;
    uint8_t damaged_ = 0;         // Sends the panel called damaged.
    bool sendDamaged_ = false;    // The last one is among them.
    bool damageUnclear_ = false;  // More such answers than sends.
    bool resend_ = false;
    uint32_t firstSentMs_ = 0;
    uint32_t lastSentMs_ = 0;
    char line_[kZwaveCommandSize]{};

    static bool parse(const char* json, size_t length, Command& command,
                      ZwaveFailure& failure);
    uint8_t add(const Command& command);
    ZwaveFailure checkPing(const ZwaveDevices& devices, Command& ping) const;
    uint8_t findPing(uint8_t node) const;
    uint8_t nextPing(uint32_t nowMs) const;
    uint8_t oldestPing(Stage stage, uint32_t nowMs) const;
    uint8_t nextIndex(uint32_t nowMs) const;
    void clearPoll(uint8_t node);
    uint8_t findId(uint16_t id) const;
    uint8_t runningCount() const;
    bool lineExpired(uint32_t nowMs) const;
    bool surelyDamaged() const;
    void advanceId(uint16_t steps);
    void addWaiting(uint8_t index);
    void removeWaiting(uint8_t position);
    void retryWithNewId();
    void awaitResult(uint32_t nowMs);
    void applyAck(const ZwaveReplyRecord& reply, uint32_t nowMs);
    void applyDamaged();
    void finish(uint8_t index, ZwaveStatus status,
                ZwaveFailure failure = ZwaveFailure::None);
    void noAnswer(uint8_t index);
    void report(uint8_t index, ZwaveStatus status);
};
