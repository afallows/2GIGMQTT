#pragma once

#include "ZwaveRecord.h"

// Z-Wave devices and their values, as the panel reports them, and which
// command the bridge should send next to stay in step. Plain C++; the caller
// sends the commands, passes the time in and publishes the changes.
//
// Revisions work as in Gc2State: an item whose revision differs from the one
// last published needs publishing. Publish in this order, so that retained
// topics stay right: removals, then transitions, then revisions.

struct ZwaveDevice {
    ZwaveDeviceRecord info;
    // Anything in info except reachable, the capabilities, or which values
    // the device has.
    uint32_t configRevision;
    uint32_t reachableRevision;

  private:
    friend class ZwaveDevices;
    bool used;
    // False while only values have arrived and the dev record is missing.
    bool described;
    bool heard;      // Any record since the current list started.
    bool inRequest;  // Its dev record came in the current page or get.
    bool needsGet;
    uint8_t missedLists;
    uint16_t received;  // cap and st records in the current page or get.
    // The panel refused a lock command, which it can't know in advance for a
    // lock that was added without encryption.
    bool refused;
    ZwaveSecurity refusedSecurity;
    bool pinged;      // pingMs holds a time, not long ago.
    bool pingOpen;    // The panel may still be busy with that one.
    bool polled;      // The same for pollMs.
    bool pollWanted;  // It is back, or it answered a ping.
    uint32_t pingMs;
    uint32_t pollMs;
};

struct ZwaveValue {
    uint8_t node;
    uint8_t slot;  // Of the device, for deviceAt().
    uint8_t channel;
    ZwaveProperty property;
    ZwaveSource source;
    int16_t value;  // See ZwaveStateRecord::value.
    uint32_t revision;

  private:
    friend class ZwaveDevices;
    bool heard;
    uint8_t missedLists;
};

struct ZwaveCapability {
    ZwaveCapabilityRecord info;

  private:
    friend class ZwaveDevices;
    bool heard;
    uint8_t missedLists;
};

// What to send next. buildZwaveStep() makes the line.
enum class ZwaveStepKind : uint8_t { None, Hello, Push, List, Get };
struct ZwaveStep {
    ZwaveStepKind kind;
    uint8_t node;  // First node for List, node for Get.
};

class ZwaveDevices {
  public:
    // The interface expects 20 or more devices, so this leaves room for twice
    // that. Most have one or two values, a thermostat seven and four
    // capabilities.
    static constexpr uint8_t kMaxDevices = 40;
    static constexpr uint8_t kMaxValues = 160;
    static constexpr uint8_t kMaxCapabilities = 32;
    static constexpr uint8_t kMaxQueuedTransitions = 32;
    // A device isn't pinged again in this time.
    static constexpr uint32_t kPingMs = 5000;
    // Nor asked for its state, unless someone wants that. It uses radio and
    // batteries, and a device at the edge of its range comes and goes.
    static constexpr uint32_t kPollIntervalMs = 60000;
    // Silence after which a command counts as unanswered. A page takes about
    // a second.
    static constexpr uint32_t kAnswerTimeoutMs = 5000;

    enum class Outcome : uint8_t {
        Ignored,   // Nothing to store, or no hello yet.
        Applied,
        Resync,    // First hello or a panel restart. Control commands that
                   // still wait for an answer have failed.
        NoMemory,  // The table could not be allocated.
        Full,      // No room for this device or value; counted.
    };

    struct Transition {
        uint8_t node;
        uint8_t slot;
        uint8_t channel;
        ZwaveProperty property;
        ZwaveSource source;
        int16_t value;
        uint32_t revision;
    };

    ZwaveDevices() = default;
    ~ZwaveDevices() { release(); }
    ZwaveDevices(const ZwaveDevices&) = delete;
    ZwaveDevices& operator=(const ZwaveDevices&) = delete;

    // The table is allocated by the first hello. ack and res are ignored.
    Outcome apply(const ZwaveRecord& record, uint32_t nowMs);
    bool ready() const { return storage_ != nullptr; }
    void release();

    // None while an answer is awaited. Before the first hello the caller
    // decides when to send zwb_hello.
    ZwaveStep nextStep() const;
    // Call when the command is sent, not when it is queued.
    void begin(const ZwaveStep& step, uint32_t nowMs);
    // True when an answer was given up now.
    bool checkTimeout(uint32_t nowMs);
    bool waiting() const { return request_ != ZwaveStepKind::None; }
    // Reads everything again; for the regular list every ten minutes.
    void requestList();

    // Reads this device again, as far as the panel knows it.
    void requestGet(uint8_t node);

    void pingSent(uint8_t node, uint32_t nowMs);
    // Its result will not be heard, so the next one waits until it must be
    // over, or until the panel restarts.
    void pingLeftOpen(uint8_t node);
    void pollSent(uint8_t node, uint32_t nowMs);
    bool pingedJustNow(uint8_t node) const;
    // The values of a device that was away can be old, whatever their source
    // says, so it is asked once. Returns a node to send zwb_poll to, or 0.
    uint8_t nodeToPoll() const;
    void pingAnswered(uint8_t node);
    // Forgets the times above before they get too old to compare.
    void checkTimes(uint32_t nowMs, uint32_t openPingMs);

    // The panel can't control this lock: shown as such until the panel
    // restarts or the lock becomes a different device.
    void refuseLock(uint8_t node);

    // All devices have been read since the last panel start.
    bool listKnown() const { return listKnown_; }
    uint32_t listCount() const { return lists_; }
    // Lists in a row, up to now, in which nothing was missing. A device that
    // is not in the table after two of them is not on the panel.
    uint8_t completeListsInRow() const { return completeLists_; }
    uint32_t incompleteListCount() const { return incompleteLists_; }
    uint32_t lostPushCount() const { return lostPushes_; }
    // The panel's uptime in seconds. False without a recent hello or end.
    bool uptime(uint32_t nowMs, uint32_t& seconds) const;

    // Slots keep their device until it is removed. Null for an empty slot and
    // for a device whose dev record has not arrived.
    const ZwaveDevice* deviceAt(uint8_t slot) const;
    const ZwaveDevice* findDevice(uint8_t node) const;
    const ZwaveValue* valueAt(uint8_t index) const;
    const ZwaveValue* findValue(uint8_t node, uint8_t channel,
                                ZwaveProperty property) const;
    const ZwaveCapabilityRecord* findCapability(uint8_t node, uint8_t channel,
                                                ZwaveProperty property) const;
    uint8_t deviceCount() const;
    const ZwaveHelloRecord& hello() const { return hello_; }

    // Every change of a known value is queued in order, so on-off-on is
    // published as three messages. A first value only gets a revision.
    bool peekTransition(Transition& transition) const;
    void popTransition();

    // A device that is gone, or that became a different one (new kind or
    // channel count): clear its topics for channels 0 to highestChannel. In
    // the second case findDevice() already returns the new device.
    bool peekRemoved(uint8_t& node, uint8_t& highestChannel) const;
    void popRemoved();

    // Changes with every other revision or removal; compare before scanning.
    uint32_t revision() const { return revision_; }
    void markAllForRepublish();

    uint32_t droppedTransitionCount() const { return droppedTransitions_; }
    uint32_t rejectedCount() const { return rejected_; }
    static size_t storageSize();

  private:
    struct Storage;

    Storage* storage_ = nullptr;
    ZwaveHelloRecord hello_{};
    uint32_t revision_ = 0;
    uint32_t droppedTransitions_ = 0;
    uint32_t rejected_ = 0;
    uint32_t lists_ = 0;
    uint32_t incompleteLists_ = 0;
    uint32_t lostPushes_ = 0;
    uint32_t uptime_ = 0;
    uint32_t uptimeAtMs_ = 0;
    uint32_t lastRecordMs_ = 0;
    uint16_t received_ = 0;
    uint16_t lastSequence_ = 0;
    ZwaveStepKind request_ = ZwaveStepKind::None;
    uint8_t requestNode_ = 0;
    uint8_t page_ = 0;  // First node of the page being read; 0 = no list.
    uint8_t automaticLists_ = 0;
    uint8_t completeLists_ = 0;
    bool sequenceKnown_ = false;
    bool helloWanted_ = false;
    bool helloMissed_ = false;
    bool pushWanted_ = false;
    bool listWanted_ = false;
    bool pageRetried_ = false;
    bool listExact_ = false;  // Every page had the right count.
    bool listRead_ = false;   // As above, or the gaps can be read one by one.
    bool listKnown_ = false;

    uint32_t newRevision();
    int slotOf(uint8_t node) const;
    int addDevice(uint8_t node);
    ZwaveDevice* deviceFor(uint8_t node, bool create);
    ZwaveDevice* usedDevice(uint8_t node) const;
    ZwaveValue* valueOf(uint8_t node, uint8_t channel, ZwaveProperty property);
    ZwaveCapability* capabilityOf(uint8_t node, uint8_t channel,
                                  ZwaveProperty property);
    bool belongsToRequest(uint8_t node, uint16_t sequence) const;
    void countRecord(ZwaveDevice* device, uint8_t node, uint16_t sequence);
    Outcome reject();
    void noteSequence(uint16_t sequence);
    void noteLastSequence(uint16_t sequence);
    void restart();
    Outcome applyHello(const ZwaveHelloRecord& hello, uint32_t nowMs);
    Outcome applyDevice(const ZwaveDeviceRecord& record, uint16_t sequence,
                        uint32_t nowMs);
    Outcome applyCapability(const ZwaveCapabilityRecord& info,
                            uint16_t sequence);
    Outcome applyState(const ZwaveStateRecord& state, uint16_t sequence);
    Outcome applyEnd(const ZwaveEndRecord& end, uint32_t nowMs);
    void finishPage(const ZwaveEndRecord& end);
    void finishGet(bool complete);
    void finishList();
    void abandonList();
    bool repeatList();
    void checkListKnown();
    bool findGaps(uint16_t expected, bool request);
    void clearMissed();
    void removeUnheard();
    void removeDevice(uint8_t slot);
    void clearNode(uint8_t slot);
    void queueTransition(const ZwaveValue& value);
};
