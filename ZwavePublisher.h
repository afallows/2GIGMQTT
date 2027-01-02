#pragma once

#include "ZwaveService.h"

// Makes the MQTT messages of docs/zwave-mqtt.md, one at a time and in an order
// that keeps the retained topics right. It also knows which nodes have topics
// on the broker, so that those of a removed device are cleared, even when it
// was removed while the bridge was off. Plain C++ for the host tests.

class ZwavePublisher {
  public:
    struct Message {
        char topic[32];  // Below the root topic, such as "zwave/020/2/state".
        char payload[768];  // Empty to clear the topic.
    };

    // The connection is new: everything has to be published again.
    void reset();
    // The next message, or false. Call published() once it is out; otherwise
    // the same one is made again.
    bool next(ZwaveService& service, uint32_t nowMs, Message& message);
    // Only what readers need before the bridge goes silent on purpose: the
    // ends of commands, and available=false.
    bool nextFarewell(const ZwaveService& service, Message& message);
    void published(ZwaveService& service, uint32_t nowMs);
    // The status as it is, outside the order of next().
    void makeStatus(const ZwaveService& service, Message& message);

    // The nodes with topics, three bytes each, to keep across a restart.
    static constexpr size_t kMemorySize = 3 * 80;
    void restoreMemory(const uint8_t* data, size_t length);
    size_t saveMemory(uint8_t (&data)[kMemorySize]) const;
    // True once after a change.
    bool takeMemoryChange();

  private:
    enum class Kind : uint8_t {
        None, Clear, Transition, Report, Config, State, Availability, Missing,
        Status
    };
    // What was published about a node. kind is 0 when it has no topics.
    struct Node {
        uint8_t channels;  // Highest relay that ever had a topic.
        uint8_t kind : 4;  // ZwaveKind + 1.
        bool listed : 1;   // Complete on this connection.
        // Has topics from before the bridge started, and not been seen since.
        bool remembered : 1;
        bool offline : 1;  // Published as such while it is not seen.
    };
    struct Status {
        ZwaveSupport support;
        bool available;
        bool control;
        uint16_t version;
        uint32_t build;
        uint32_t lists;
        uint32_t damaged;
        uint32_t lostPushes;
    };

    Node nodes_[kZwaveMaxNode + 1]{};
    uint32_t configRevision_[ZwaveDevices::kMaxDevices]{};
    uint32_t reachableRevision_[ZwaveDevices::kMaxDevices]{};
    uint32_t valueRevision_[ZwaveDevices::kMaxValues]{};
    Status status_{};
    bool statusPublished_ = false;
    bool nodesChanged_ = false;
    bool nodeCleared_ = false;
    // All nodes have been published on this connection, since the last time
    // the bridge became available.
    bool complete_ = false;
    bool memoryChanged_ = false;
    bool dropTransitions_ = false;
    uint32_t askedList_ = 0;  // The list after which a second one was wanted.
    uint32_t statusMs_ = 0;

    Kind kind_ = Kind::None;  // Of the message that next() made last.
    uint8_t slot_ = 0;
    uint8_t channel_ = 0;
    uint8_t value_ = 0;
    // Node whose topics are being cleared, and how far that is.
    uint8_t clearNode_ = 0;
    uint8_t clearStep_ = 0;
    uint8_t missingNode_ = 0;
    // After a config, all states of that device follow.
    bool statesDue_ = false;
    uint8_t statesSlot_ = 0;
    uint8_t statesChannel_ = 0;

    void makeClear(Message& message);
    bool nextRemoval(ZwaveDevices& devices, Message& message);
    bool nextTransition(ZwaveDevices& devices, Message& message);
    bool nextReport(const ZwaveControl& control, Message& message);
    bool nextDevice(const ZwaveDevices& devices, Message& message);
    void makeConfig(const ZwaveDevices& devices, uint8_t slot,
                    Message& message);
    void makeState(const ZwaveDevices& devices, uint8_t slot, uint8_t channel,
                   const ZwaveDevices::Transition* transition,
                   Message& message);
    bool statusUrgent(const Status& now) const;
    bool mustClear(const ZwaveDevices& devices, uint8_t node) const;
    bool isListed(const ZwaveDevices& devices, uint8_t node) const;
    bool nextMissing(ZwaveService& service, uint32_t nowMs, Message& message);
    void startClear(const ZwaveDevices& devices, uint8_t node);
    void listIfComplete(const ZwaveDevices& devices);
    static Status currentStatus(const ZwaveService& service);
};
