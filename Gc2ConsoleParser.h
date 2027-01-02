#pragma once

#include <Arduino.h>

#include "Gc2State.h"

class Gc2ConsoleParser {
  public:
    explicit Gc2ConsoleParser(Gc2State& state) : state_(state) {}

    void processLine(const String& line);
    // The same for a part of a line, which is not counted. True when it means
    // something.
    bool processText(const String& text);
    void noteBridgeCommand(const String& action);
    void beginTroubleSnapshot();
    void beginAlarmMemorySnapshot();
    void finishTimedSnapshots();
    static Gc2ZoneKind classifyZone(const String& zoneType,
                                    const String& decodedName);

  private:
    Gc2State& state_;
    uint8_t recentZone_ = 0;
    uint32_t recentZoneAt_ = 0;
    // Zone whose "OPENED" line was printed last; the panel then speaks its
    // name. Zero when none, or when two opened too close together to tell.
    uint8_t namedZone_ = 0;
    uint32_t openedAt_ = 0;
    uint8_t openedZone_ = 0;
    String pendingAlarmMode_ = "unknown";
    String pendingAlarmOrigin_ = "unknown";
    int pendingAlarmUser_ = -1;
    uint32_t pendingAlarmFlags_ = 0;
    uint8_t pendingBypassUser_ = 0;
    String pendingBypassType_;
    String pendingBypassOrigin_ = "unknown";
    String bridgeCommandAction_;
    uint32_t bridgeCommandAt_ = 0;
    uint32_t troubleSnapshotStartedAt_ = 0;
    // build_info block of GC2 V1.5; ignored once a BUILDINFO: line is seen.
    uint32_t blockBuild_ = 0;
    bool inBuildInfoBlock_ = false;
    bool buildInfoLineSeen_ = false;
    uint32_t alarmMemorySnapshotStartedAt_ = 0;

    static String normalizeState(String value);
    static String collapseSpaces(String value);
    bool parseZonePacket(const String& line);
    bool parseZoneSnapshot(const String& line);
    bool parseZoneTableRow(const String& line);
    bool parseZoneTroubleV15(const String& line);
    bool parseZoneState(const String& line);
    bool parseZoneEvent(const String& line);
    bool parseZoneTrouble(const String& line);
    bool parsePanelSecurity(const String& line);
    bool parseAlarmMemory(const String& line);
    bool parseAlarmState(const String& line);
    bool parseAlarmActivity(const String& line);
    bool parseZoneBypass(const String& line);
    bool consumeBridgeCommand(const String& prefix);
    bool parseBattery(const String& line);
    bool parseSounderVolume(const String& line);
    bool parseBuildInfo(const String& line);
    bool parseChimeName(const String& line);
    bool parseZoneInfo(const String& line);
    void learnZoneType(const String& line);
};
