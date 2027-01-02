#pragma once

#include "ZwaveControl.h"

// The Z-Wave side of the panel link: finds out whether the panel supports it,
// keeps the device table in step, and carries out commands. PanelBridge feeds
// it lines and asks what to send; it decides nothing about when the console is
// free, so alarm commands always come first. Plain C++ for the host tests.

// Whether the bridge can talk to the panel's debug console.
enum class ZwaveLink : uint8_t {
    Off,     // Nothing may be sent: listen-only, passthrough or no UART.
    Locked,  // Debug access is being (re)gained.
    Open,
};
enum class ZwaveSupport : uint8_t { Unknown, No, Yes };

class ZwaveService {
  public:
    static constexpr uint32_t kHelloTimeoutMs = 5000;
    static constexpr uint32_t kHelloRetryMs = 30000;
    static constexpr uint8_t kHelloTries = 3;
    static constexpr uint32_t kListIntervalMs = 10UL * 60UL * 1000UL;
    static constexpr uint32_t kListSoonMs = 60000;
    // At most one hello in this time to set the panel's clock right.
    static constexpr uint32_t kClockIntervalMs = 60000;
    // A steady stream of commands lets a read through after this time, for
    // which it pauses at most as long as the second.
    static constexpr uint32_t kReadMaxWaitMs = 60000;
    static constexpr uint32_t kHoldMs = 10000;
    // A ping lets a waiting read go first for no longer than this.
    static constexpr uint32_t kPingYieldMs = 20000;

    // Gets the parts of a line that are not records, such as another line that
    // lost its own line end. damaged: it may hold pieces of a record.
    using TextHandler = void (*)(void* context, const char* text,
                                 size_t length, bool damaged);

    void begin(uint32_t random) { control_.begin(random); }

    // True when the line holds a record, good or damaged. Other parsers may
    // only see what onText gets then: a lock's "unlocked" looks like the
    // panel's debug unlock.
    bool handleLine(const char* line, size_t length, uint32_t nowMs,
                    TextHandler onText = nullptr, void* context = nullptr);
    // A change to Open starts a new sync. The regular check of the debug
    // unlock is no change, so a stock panel isn't asked again each time.
    void setLink(ZwaveLink link, uint32_t nowMs);
    // The caller asks for no reads now, so nothing may wait for one.
    void pauseReads(bool paused) { readsPaused_ = paused; }
    void loop(uint32_t nowMs);

    // The next line to send, or null. Commands for devices and everything
    // else are apart, because only the latter can wait for a quiet moment.
    // Call sent() directly after sending a line.
    const char* nextCommand(uint32_t nowMs);
    const char* nextRead(uint32_t nowMs);
    void sent(uint32_t nowMs);

    // One zwave/set or zwave/ping message.
    void request(const char* json, size_t length, uint32_t nowMs,
                 bool ping = false);
    // The next command is only a ping, which takes turns with every poll that
    // is due instead of going first.
    bool pingNext(uint32_t nowMs) const { return control_.pingNext(nowMs); }
    // The next regular list comes within a minute.
    void listSoon(uint32_t nowMs);

    ZwaveLink link() const { return link_; }
    ZwaveSupport support() const { return support_; }
    // The devices are known and the panel can be reached.
    bool available() const { return link_ == ZwaveLink::Open && synced_; }
    bool controllable() const {
        return support_ == ZwaveSupport::Yes && devices_.hello().control;
    }
    uint32_t damagedCount() const { return damaged_; }
    ZwaveDevices& devices() { return devices_; }
    const ZwaveDevices& devices() const { return devices_; }
    ZwaveControl& control() { return control_; }
    const ZwaveControl& control() const { return control_; }

  private:
    enum class Line : uint8_t { None, Hello, Step, Poll, Command };

    ZwaveDevices devices_;
    ZwaveControl control_;
    ZwaveLink link_ = ZwaveLink::Off;
    ZwaveSupport support_ = ZwaveSupport::Unknown;
    bool helloWanted_ = false;
    bool helloSent_ = false;   // And not answered yet.
    bool helloHeard_ = false;  // Since the link opened.
    bool synced_ = false;
    uint8_t helloTries_ = 0;
    uint32_t nextHelloMs_ = 0;
    uint32_t helloSentMs_ = 0;
    uint32_t nextListMs_ = 0;
    uint32_t listsBefore_ = 0;
    uint32_t damaged_ = 0;
    bool clockWanted_ = false;  // A hello is wanted for the uptime only.
    bool clockSent_ = false;
    bool clockAsked_ = false;  // clockAskedMs_ holds a time.
    uint32_t clockAskedMs_ = 0;
    bool readsPaused_ = false;
    uint32_t readWaitingMs_ = 0;  // Since when a read has been waiting.
    Line line_ = Line::None;
    ZwaveStep step_{ZwaveStepKind::None, 0};
    bool stepFirst_ = false;  // The last read was a poll.
    bool pingFirst_ = false;  // No ping since the last read.
    char text_[kZwaveCommandSize]{};

    void startHello(uint32_t nowMs);
    void applyHello(ZwaveDevices::Outcome outcome, uint32_t nowMs);
    void loseSync(ZwaveFailure reason);
    void askClock(uint32_t nowMs);
    bool canRead(uint32_t nowMs) const;
    bool readWaiting(uint32_t nowMs) const;
};
