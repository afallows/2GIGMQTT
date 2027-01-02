#pragma once

#include "ZwaveCommand.h"

// Commands from MQTT for Z-Wave devices: reads the message, keeps the queue,
// and follows each command until its end. Every command that is taken gets
// exactly one final report, whatever happens to the panel or the connection.
// Plain C++; the caller sends the lines and passes the panel's answers in.

enum class ZwaveStatus : uint8_t {
    Sent, Accepted, Done, Failed, NoAnswer, Expired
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

    // One zwave/set message. panel says why nothing can be controlled now.
    void request(const char* json, size_t length, const ZwaveDevices& devices,
                 ZwaveFailure panel, uint32_t nowMs);

    void loop(uint32_t nowMs);
    // The line to send now, or null. Built anew each time, because it holds
    // its own expiry time. Call sent() directly after sending it.
    const char* nextLine(const ZwaveDevices& devices, uint32_t nowMs);
    void sent(uint32_t nowMs);
    // Returns the node of a lock that the panel can't control after all, or 0.
    uint8_t applyReply(const ZwaveRecord& record, uint32_t nowMs);
    bool awaitingAck() const { return active_ != kNone; }

    // Nothing more will be heard about the commands that were sent.
    void panelLost();
    // Ends the commands that were not sent.
    void cancelWaiting();

    // A lock command goes out next. Those don't wait for anything else.
    bool lockWaiting() const;
    // Of the command that waits for its ack, or null.
    const char* activeRequestId() const;

    // The node of a zwave/ping message, or 0 when it can't be read.
    static uint8_t readPing(const char* json, size_t length);

    // Devices to ask for their state, because a command got no answer or
    // someone pinged them. They take turns.
    void askState(uint8_t node);
    uint8_t pollNode() const;
    void popPoll(uint8_t node);

    bool peekReport(Report& report) const;
    void popReport();

    // Messages that could not even be refused: too many at once.
    uint32_t droppedCount() const { return dropped_; }
    static size_t storageSize();

  private:
    static constexpr uint8_t kNone = 255;
    enum class Stage : uint8_t { Free, Waiting, AwaitAck, AwaitResult, Ended };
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
        uint32_t sinceMs;  // Start of the wait for the result.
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
