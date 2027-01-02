#include "PanelBridge.h"

#include "AppConfig.h"
#include "DeviceIdentity.h"
#include "UsbPassthrough.h"

#include <driver/uart.h>
#include <esp_idf_version.h>
#include <lwip/sockets.h>

#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(5, 5, 0)
#error "GC2 Bridge requires Arduino-ESP32 3.3.x (ESP-IDF 5.5) or newer."
#endif

namespace {
constexpr uint8_t kTelnetIac = 255;
constexpr uint8_t kTelnetDo = 253;
constexpr uint8_t kTelnetDont = 254;
constexpr uint8_t kTelnetWill = 251;
constexpr uint8_t kTelnetWont = 252;
constexpr uint8_t kTelnetSubBegin = 250;
constexpr uint8_t kTelnetSubEnd = 240;
constexpr uint8_t kTelnetEcho = 1;
constexpr uint8_t kTelnetSuppressGoAhead = 3;

constexpr char kArmAwayRemoteCommand[] = "arm_flags 0 A00";
constexpr char kArmAwayPlainCommand[] = "arm_away 0";

bool isHexDigit(char value) {
    return (value >= '0' && value <= '9') ||
           (value >= 'a' && value <= 'f') ||
           (value >= 'A' && value <= 'F');
}

uint8_t hexValue(char value) {
    if (value >= '0' && value <= '9') return value - '0';
    if (value >= 'a' && value <= 'f') return value - 'a' + 10;
    return value - 'A' + 10;
}

bool parseEightHexDigitsAfter(const String& line, const String& marker,
                              uint32_t& output) {
    int position = line.indexOf(marker);
    if (position < 0) return false;
    position += marker.length();

    while (position < static_cast<int>(line.length()) &&
           !isHexDigit(line[position])) {
        ++position;
    }
    if (position + 8 > static_cast<int>(line.length())) return false;

    uint32_t value = 0;
    for (int index = 0; index < 8; ++index) {
        if (!isHexDigit(line[position + index])) return false;
        value = (value << 4) | hexValue(line[position + index]);
    }
    if (value == 0 || value == 0xFFFFFFFFUL) return false;
    output = value;
    return true;
}

// GC2 V1.5 has no panel serial number; its unlock code is derived from the
// Z-Wave home ID, printed by panel_misc as "ZWAVE home ID  0x%08X". Newer
// firmware prints "legacy ZWAVE home ID" and uses its real serial number, so
// that line is deliberately not accepted. The "0x" is skipped only here: other
// lines with "SN  0x..." describe sensors, not the panel.
bool parseZwaveHomeId(const String& line, uint32_t& output) {
    static const char kMarker[] = "ZWAVE home ID";
    if (!line.startsWith(kMarker)) return false;
    const int prefix = line.indexOf("0x", strlen(kMarker));
    if (prefix < 0) return false;
    return parseEightHexDigitsAfter(line.substring(prefix), "0x", output);
}

bool parseRtcDate(const String& line, uint8_t& month, uint8_t& day,
                  uint16_t& year) {
    const int rtcPosition = line.indexOf("RTC");
    if (rtcPosition < 0) return false;

    for (int position = rtcPosition;
         position + 9 < static_cast<int>(line.length()); ++position) {
        if (!isDigit(line[position])) continue;

        int firstSlash = line.indexOf('/', position);
        if (firstSlash < 0 || firstSlash - position > 2) continue;
        int secondSlash = line.indexOf('/', firstSlash + 1);
        if (secondSlash < 0 || secondSlash - firstSlash > 3) continue;

        const int parsedMonth = line.substring(position, firstSlash).toInt();
        const int parsedDay =
            line.substring(firstSlash + 1, secondSlash).toInt();
        int end = secondSlash + 1;
        while (end < static_cast<int>(line.length()) && isDigit(line[end])) {
            ++end;
        }
        const int parsedYear = line.substring(secondSlash + 1, end).toInt();
        if (parsedMonth < 1 || parsedMonth > 12 || parsedDay < 1 ||
            parsedDay > 31 || parsedYear < 2000 || parsedYear > 2099) {
            continue;
        }

        month = parsedMonth;
        day = parsedDay;
        year = parsedYear;
        return true;
    }
    return false;
}
}  // namespace

PanelBridge::PanelBridge(CredentialStore& credentials,
                         Gc2ConsoleParser& parser, Gc2State& state,
                         ZoneMemory& zoneMemory)
    : credentials_(credentials),
      parser_(parser),
      state_(state),
      zoneMemory_(zoneMemory),
      panel_(Serial1),
      server_(AppConfig::kTelnetPort) {}

void PanelBridge::begin() {
    // GPIO6 is connected to a live panel bus that may also be driven by the
    // 345 MHz receiver.  Keep it electrically high-impedance until an
    // intentional command is sent; merely avoiding write() is insufficient
    // because an attached UART TX actively drives the idle-high state.
    panel_.end();
    pinMode(AppConfig::kPanelTxPin, INPUT);

    zwave_.begin(esp_random());

    // An unprovisioned bridge stays listen-only: its owner has not yet
    // chosen whether it may transmit.
    setListenOnly(!credentials_.hasTelnetPassword() ||
                  credentials_.listenOnly());

    bootTime_ = millis();
    baudStateStartedAt_ = bootTime_;
    panelLine_.reserve(512);
    validationLine_.reserve(512);
    telnetLine_.reserve(AppConfig::kMaxConsoleCommandLength);

    Serial.print(F("[uart] Passive baud detection starts "));
    Serial.print(AppConfig::kBaudDetectDelayMs / 1000);
    Serial.println(F(" seconds after power-up."));
}

bool PanelBridge::deadlineReached(uint32_t deadline) {
    return static_cast<int32_t>(millis() - deadline) >= 0;
}

void PanelBridge::setNetworkReady(bool ready) {
    networkReady_ = ready;
    if (ready && !serverStarted_) {
        server_.begin();
        server_.setNoDelay(true);
        serverStarted_ = true;
        Serial.print(F("[telnet] Listening on port "));
        Serial.println(AppConfig::kTelnetPort);
    }
    if (ready && panelReady()) {
        // Re-read retained alarm memory when Home Assistant connectivity
        // returns, in case an alarm occurred while MQTT was unavailable.
        nextAlarmMemoryPollAt_ = millis() + AppConfig::kCommandIntervalMs;
    }
    if (!ready) disconnectClient();
}

void PanelBridge::stopNetwork() {
    disconnectClient();
    if (serverStarted_) {
        server_.end();
        serverStarted_ = false;
    }
    networkReady_ = false;
}

void PanelBridge::releaseForPassthrough() {
    sendClientStatus(
        "USB passthrough started; the bridge is offline until it restarts.");
    flushClient(true);
    abortAlarmControl("USB passthrough started");
    stopZwave();
    stopNetwork();
    panel_.end();
    pinMode(AppConfig::kPanelTxPin, INPUT);
}

void PanelBridge::loop() {
    // Usually never set, since it needs a UI lag report. Keep it current once
    // passed: after 2^31 ms (24.8 days) it would read as still to come.
    if (deadlineReached(pollBackoffUntil_)) pollBackoffUntil_ = millis();
    processBaudDetection();
    if (baudState_ == BaudState::Validating) {
        processBaudValidation();
    }
    if (panelReady()) {
        processPanelInput();
        parser_.finishTimedSnapshots();
        processUnlock();
        processUnlockSupervisor();
        processAlarmControl();
    }
    processZwave();
    if (panelReady()) processMonitorPolling();
    processServer();
    processManualCommandQueue();
}

void PanelBridge::processBaudDetection() {
    switch (baudState_) {
        case BaudState::Waiting:
            if (millis() - bootTime_ >= AppConfig::kBaudDetectDelayMs) {
                startBaudValidation();
            }
            break;

        case BaudState::RetryDelay:
            if (millis() - baudStateStartedAt_ >=
                AppConfig::kBaudRetryDelayMs) {
                startBaudValidation();
            }
            break;

        case BaudState::Validating:
        case BaudState::Ready: break;
    }
}

bool PanelBridge::validBaud(uint32_t baud) {
    return baud > 0 && baud <= UART_BITRATE_MAX;
}

void PanelBridge::addBaudCandidate(uint32_t baud) {
    if (!validBaud(baud) || baudCandidateCount_ >= kMaxBaudCandidates) return;
    for (uint8_t index = 0; index < baudCandidateCount_; ++index) {
        if (baudCandidates_[index] == baud) return;
    }
    baudCandidates_[baudCandidateCount_++] = baud;
}

void PanelBridge::startBaudValidation() {
    baudCandidateCount_ = 0;
    baudCandidateIndex_ = 0;
    // Hardware edge timing on ordinary ASCII repeatedly produced integer
    // harmonics. Automatic selection is therefore based solely on decoded
    // panel evidence at the three rates observed on GC2-family bench units.
    addBaudCandidate(19200);
    addBaudCandidate(115200);
    addBaudCandidate(38400);
    startCurrentBaudCandidate();
}

void PanelBridge::startCurrentBaudCandidate() {
    if (baudCandidateIndex_ >= baudCandidateCount_) {
        baudState_ = BaudState::RetryDelay;
        baudStateStartedAt_ = millis();
        trialBaud_ = 0;
        sendClientStatus(
            "No baud candidate produced readable panel text; restarting the fixed trial sequence.");
        return;
    }

    panel_.end();
    pinMode(AppConfig::kPanelTxPin, INPUT);
    panel_.setRxBufferSize(AppConfig::kPanelRxBufferSize);
    panel_.setTxBufferSize(AppConfig::kPanelTxBufferSize);
    trialBaud_ = baudCandidates_[baudCandidateIndex_];
    panel_.begin(trialBaud_, SERIAL_8N1, AppConfig::kPanelRxPin,
                 -1);
    baudState_ = BaudState::Validating;
    baudStateStartedAt_ = millis();
    validationByteCount_ = 0;
    validationPrintableCount_ = 0;
    validationLine_ = String();
    validationLine_.reserve(512);

    Serial.print(F("[uart] Passively validating candidate "));
    Serial.print(trialBaud_);
    Serial.println(F(" baud for up to 60 seconds; UART transmission remains blocked."));
    sendClientStatus(String("Passively testing ") + trialBaud_ +
                     " baud for readable panel text.");
}

bool PanelBridge::plausiblePanelText(const String& input) {
    String line = input;
    line.trim();
    if (line.length() < 6) return false;

    String lowercase = line;
    lowercase.toLowerCase();
    for (const char* marker : {
             "buildinfo:", "sensor --", "pir --", "zone ",
             "alarm_", "panel_", "sensors_", "zwave_", "sounder_",
             "topegmessage:", "supervisory packet", "powerup ",
             "debug_lock_state", "battery", " mv", "firmware",
             "version", "serial number"}) {
        if (lowercase.indexOf(marker) >= 0) return true;
    }
    if (lowercase.startsWith("event") ||
        lowercase.indexOf(" event ") >= 0 ||
        lowercase.indexOf(" event:") >= 0) {
        return true;
    }

    // Most runtime GC2-family logs use [hours:minutes:seconds.fraction].
    // Validate the shape rather than any exact timestamp or message text so
    // different firmware revisions and panel programming remain compatible.
    if (line[0] == '[') {
        const int close = line.indexOf(']');
        if (close >= 6 && close <= 20) {
            uint8_t colons = 0;
            bool timestampValid = true;
            for (int index = 1; index < close; ++index) {
                const char character = line[index];
                if (character == ':') {
                    ++colons;
                } else if (character != '.' && !isDigit(character)) {
                    timestampValid = false;
                    break;
                }
            }
            uint8_t lettersAfterTimestamp = 0;
            for (int index = close + 1;
                 index < static_cast<int>(line.length()); ++index) {
                if (isAlpha(line[index])) ++lettersAfterTimestamp;
            }
            if (timestampValid && colons >= 2 &&
                lettersAfterTimestamp >= 3) {
                return true;
            }
        }
    }
    return false;
}

void PanelBridge::processBaudValidation() {
    while (panel_.available() > 0) {
        const int value = panel_.read();
        if (value < 0) break;
        const uint8_t byte = static_cast<uint8_t>(value);
        ++validationByteCount_;

        const bool textual = (byte >= 0x20 && byte <= 0x7E) || byte == '\r' ||
                             byte == '\n' || byte == '\t';
        if (textual) ++validationPrintableCount_;

        if (byte == '\r' || byte == '\n') {
            if (!validationLine_.isEmpty()) {
                const bool streamIsText =
                    validationPrintableCount_ * 100U >=
                    validationByteCount_ * 85U;
                if (streamIsText && plausiblePanelText(validationLine_)) {
                    const String evidence = validationLine_;
                    acceptCurrentBaudCandidate(evidence);
                    return;
                }
                validationLine_ = String();
                validationLine_.reserve(512);
            }
        } else if (byte >= 0x20 && byte <= 0x7E) {
            if (validationLine_.length() < 511) {
                validationLine_ += static_cast<char>(byte);
            }
        } else if (byte != '\t') {
            validationLine_ = String();
            validationLine_.reserve(512);
        }
    }

    if (millis() - baudStateStartedAt_ >=
        AppConfig::kBaudValidationWindowMs) {
        rejectCurrentBaudCandidate(
            "no recognizable panel text in the 60-second trial");
    }
}

void PanelBridge::rejectCurrentBaudCandidate(const char* reason) {
    Serial.print(F("[uart] Candidate "));
    Serial.print(trialBaud_);
    Serial.print(F(" rejected: "));
    Serial.println(reason);
    panel_.end();
    pinMode(AppConfig::kPanelTxPin, INPUT);
    ++baudCandidateIndex_;
    startCurrentBaudCandidate();
}

void PanelBridge::acceptCurrentBaudCandidate(const String& evidence) {
    currentBaud_ = trialBaud_;
    baudState_ = BaudState::Ready;
    installUartErrorCounters();
    unlockPhase_ = UnlockPhase::NotStarted;
    nextUnlockActionAt_ = 0;
    nextUnlockSupervisionAt_ =
        millis() + AppConfig::kDebugUnlockInitialDelayMs;
    nextZoneMetadataPollAt_ =
        millis() + AppConfig::kZoneMetadataInitialDelayMs;
    nextZoneStatePollAt_ = millis() + AppConfig::kZoneStateInitialDelayMs;
    nextZoneTroublePollAt_ =
        millis() + AppConfig::kZoneTroubleInitialDelayMs;
    nextSounderStatusPollAt_ =
        millis() + AppConfig::kSounderStatusInitialDelayMs;
    nextPanelStatusPollAt_ =
        millis() + AppConfig::kPanelStatusInitialDelayMs;
    nextAlarmMemoryPollAt_ =
        millis() + AppConfig::kAlarmMemoryInitialDelayMs;
    panelLine_ = String();
    panelLine_.reserve(512);

    Serial.print(F("[uart] Validated "));
    Serial.print(currentBaud_);
    Serial.print(F(" baud from readable panel text: "));
    Serial.println(evidence.substring(0, 120));
    sendClientStatus(String("UART validated at ") + currentBaud_ +
                     " baud from readable panel text.");
    inspectPanelLine(evidence);
}

void PanelBridge::restartBaudDetection() {
    if (baudState_ == BaudState::Ready ||
        baudState_ == BaudState::Validating) {
        panel_.end();
    }
    pinMode(AppConfig::kPanelTxPin, INPUT);
    abortAlarmControl("panel UART restarted");
    stopZwave();
    currentBaud_ = 0;
    baudState_ = BaudState::RetryDelay;
    baudStateStartedAt_ = millis() - AppConfig::kBaudRetryDelayMs;
    panelLine_ = String();
    panelLine_.reserve(512);
    commandQueue_.clear();
    unlockPhase_ = UnlockPhase::NotStarted;
    nextUnlockActionAt_ = 0;
    nextUnlockSupervisionAt_ = 0;
    nextZoneMetadataPollAt_ = 0;
    nextZoneStatePollAt_ = 0;
    nextZoneTroublePollAt_ = 0;
    nextSounderStatusPollAt_ = 0;
    nextPanelStatusPollAt_ = 0;
    nextAlarmMemoryPollAt_ = 0;
    trialBaud_ = 0;
    validationLine_ = String();
}

void PanelBridge::requestAutoBaud() { restartBaudDetection(); }

bool PanelBridge::setBaudOverride(uint32_t baud) {
    if (!validBaud(baud)) return false;
    if (panelReady() && currentBaud_ == baud) return true;
    startPanelUart(baud);
    return true;
}

String PanelBridge::baudState() const {
    return panelReady() ? String(currentBaud_) : String("detecting");
}

void PanelBridge::startPanelUart(uint32_t baud) {
    if (baudState_ == BaudState::Ready ||
        baudState_ == BaudState::Validating) {
        panel_.end();
    }
    pinMode(AppConfig::kPanelTxPin, INPUT);
    abortAlarmControl("panel UART restarted");
    stopZwave();
    panel_.setRxBufferSize(AppConfig::kPanelRxBufferSize);
    panel_.setTxBufferSize(AppConfig::kPanelTxBufferSize);
    panel_.begin(baud, SERIAL_8N1, AppConfig::kPanelRxPin,
                 -1);
    installUartErrorCounters();

    currentBaud_ = baud;
    baudState_ = BaudState::Ready;
    // Monitor mode maintains debug access and permits the narrow, read-only
    // zone metadata poll. Strict zero-transmit mode remains available through
    // /listen on.
    unlockPhase_ = UnlockPhase::NotStarted;
    nextUnlockActionAt_ = 0;
    nextUnlockSupervisionAt_ =
        millis() + AppConfig::kDebugUnlockInitialDelayMs;
    nextZoneMetadataPollAt_ =
        millis() + AppConfig::kZoneMetadataInitialDelayMs;
    nextZoneStatePollAt_ = millis() + AppConfig::kZoneStateInitialDelayMs;
    nextZoneTroublePollAt_ =
        millis() + AppConfig::kZoneTroubleInitialDelayMs;
    nextSounderStatusPollAt_ =
        millis() + AppConfig::kSounderStatusInitialDelayMs;
    nextPanelStatusPollAt_ =
        millis() + AppConfig::kPanelStatusInitialDelayMs;
    nextAlarmMemoryPollAt_ =
        millis() + AppConfig::kAlarmMemoryInitialDelayMs;
    Serial.print(F("[uart] Panel UART set to "));
    Serial.print(baud);
    Serial.println(F(" baud, 8N1."));
    sendClientStatus(String("UART detected at ") + baud + " baud.");
}

void PanelBridge::installUartErrorCounters() {
    // Make lost or damaged panel bytes visible instead of silently missing a
    // zone transition. The callback runs on the UART event task, so it only
    // bumps counters.
    panel_.onReceiveError([this](hardwareSerial_error_t error) {
        ++uartErrorCount_;
        if (error == UART_FIFO_OVF_ERROR || error == UART_BUFFER_FULL_ERROR) {
            ++uartOverflowCount_;
        } else if (error == UART_FRAME_ERROR || error == UART_PARITY_ERROR ||
                   error == UART_BREAK_ERROR) {
            ++uartFrameErrorCount_;
        }
    });
}

void PanelBridge::sendStatusReport() {
    String report = DeviceIdentity::firmwareString();
    report += F("\r\n  panel access:   ");
    report += listenOnly_ ? F("listen only (saved)")
                          : txMode_ == TxMode::Passive ? F("listen only until restart")
                                                       : F("transmissions allowed");
    report += F("\r\n  baud:           ");
    report += baudState();
    report += F("\r\n  panel bytes:    ");
    report += panelByteCount_;
    report += F("\r\n  non-text bytes: ");
    report += panelNonTextByteCount_;
    report += F("\r\n  UART overflows: ");
    report += uartOverflowCount_.load();
    report += F("\r\n  framing/break:  ");
    report += uartFrameErrorCount_.load();
    report += F("\r\n  Telnet dropped: ");
    report += telnetDroppedTotal_;
    report += F("\r\n  Z-Wave:         ");
    report += zwave_.support() == ZwaveSupport::Yes  ? F("supported")
              : zwave_.support() == ZwaveSupport::No ? F("not supported")
                                                     : F("not known yet");
    report += F(", ");
    report += zwave_.devices().deviceCount();
    report += F(" devices, ");
    report += zwave_.damagedCount();
    report += F(" damaged records");
    report += F("\r\n  uptime seconds: ");
    report += millis() / 1000;
    sendClientStatus(report);
}

void PanelBridge::sendZoneReport() {
    String report = F("Zones (type, name, source):");
    for (uint8_t number = 1; number < Gc2State::kMaxZones; ++number) {
        const Gc2ZoneSnapshot& zone = state_.zone(number);
        // Unused slots keep a programmed name but are not real zones.
        if (!zone.discovered && (zone.metadataKnown || zone.name.isEmpty())) {
            continue;
        }
        char prefix[12];
        snprintf(prefix, sizeof(prefix), "\r\n  %02u  ", number);
        report += prefix;
        report += zone.zoneType.isEmpty() ? String(F("unknown type"))
                                          : zone.zoneType;
        report += F(", ");
        report += zone.name.isEmpty() ? String(F("no name yet")) : zone.name;
        report += zone.programmed ? F(", panel") : F(", learned");
    }
    sendClientStatus(report);
}

void PanelBridge::processPanelInput() {
    uint8_t input[512];
    while (panel_.available() > 0) {
        const int count = panel_.read(input, sizeof(input));
        if (count <= 0) break;
        lastPanelRxAt_ = millis();
        for (int index = 0; index < count; ++index) {
            processPanelByte(input[index]);
        }
        // Parsing/state updates always happen before a potentially slow TCP
        // client is serviced, so Telnet backpressure cannot delay conditioning
        // of bytes that have already been removed from the UART FIFO.
        writePanelDataToClient(input, count);
    }
}

void PanelBridge::processPanelByte(uint8_t value) {
    ++panelByteCount_;
    if (value > 0x7E || (value < 0x20 && value != '\r' && value != '\n' &&
                         value != '\t')) {
        ++panelNonTextByteCount_;
    }
    if (value == '\r' || value == '\n') {
        if (!panelLine_.isEmpty()) {
            inspectPanelLine(panelLine_);
            panelLine_ = String();
            panelLine_.reserve(512);
        }
        return;
    }

    if ((value >= 0x20 && value <= 0x7E) || value == '\t') {
        if (panelLine_.length() < 511) {
            panelLine_ += static_cast<char>(value);
        } else {
            panelLine_ = String();
            panelLine_.reserve(512);
        }
    }
}

void PanelBridge::inspectPanelLine(const String& line) {
    // Before everything else, also when damaged: the code below would take a
    // lock's "val=unlocked" for the panel's debug unlock.
    // What else is on the line is still read, because a zone or alarm message
    // that lost its line end is never repeated.
    const auto readText = [](void* context, const char* text, size_t length,
                             bool damaged) {
        String part;
        part.reserve(length);
        for (size_t index = 0; index < length; ++index) part += text[index];
        part.trim();
        if (part.isEmpty()) return;
        PanelBridge& bridge = *static_cast<PanelBridge*>(context);
        if (!bridge.parser_.processText(part) && damaged) {
            // A row of the zone list has to be at the start.
            const int zoneAt = part.indexOf("Zone ");
            if (zoneAt > 0) bridge.parser_.processText(part.substring(zoneAt));
        }
        bridge.inspectPanelText(part, !damaged);
    };
    if (zwave_.handleLine(line.c_str(), line.length(), millis(), readText,
                          this)) {
        state_.notePanelLine(true);
        return;
    }
    parser_.processLine(line);
    inspectPanelText(line, true);
}

// mayUnlock is false when the text can hold a piece of a Z-Wave record.
void PanelBridge::inspectPanelText(const String& line, bool mayUnlock) {
    if (line.indexOf("TROUBLE_MEMORY_UPDATED") >= 0) {
        nextZoneTroublePollAt_ = millis();
        troubleMemoryChanged_ = true;
    }
    if (line.indexOf("ALARM_MEMORY_UPDATED") >= 0) {
        nextAlarmMemoryPollAt_ = millis();
        alarmMemoryChanged_ = true;
    }
    if (line.indexOf("UI TIMER lag") >= 0) {
        // The panel's UI task is running behind; sustained load from here is
        // what ends in a data abort and reboot. Stop optional polling.
        if (deadlineReached(pollBackoffUntil_)) {
            Serial.println(F("[panel] UI task lag reported; pausing read-only polls."));
            sendClientStatus("Panel reported UI task lag; read-only polling paused for 60 seconds.");
        }
        pollBackoffUntil_ = millis() + AppConfig::kPanelLagBackoffMs;
    }

    String lowercase = line;
    lowercase.toLowerCase();
    if (mayUnlock &&
        (unlockPhase_ == UnlockPhase::WaitUnlock ||
         unlockPhase_ == UnlockPhase::SendVerification ||
         unlockPhase_ == UnlockPhase::WaitVerification) &&
        // The console may echo a zwb_set that unlocks a door, and a record
        // may have lost its marker.
        lowercase.indexOf("zwb_") < 0 &&
        lowercase.indexOf("val=unlocked") < 0 &&
        (lowercase.indexOf("unlocked") >= 0 ||
         lowercase.indexOf("not locked") >= 0)) {
        debugLockState_ = 2;
    }

    uint32_t serialNumber = 0;
    if (line.indexOf("PowerUp Serial Number") < 0 &&
        (parseEightHexDigitsAfter(line, " SN ", serialNumber) ||
         parseEightHexDigitsAfter(line, "Serial Number", serialNumber) ||
         parseEightHexDigitsAfter(line, "XCVR network ID", serialNumber))) {
        panelSerialNumber_ = serialNumber;
    }
    uint32_t homeId = 0;
    if (parseZwaveHomeId(line, homeId)) zwaveHomeId_ = homeId;

    // Firmware without arm_flags (GC2 V1.5) rejects it by name and does
    // nothing. Match the name: an empty line is rejected with the same text
    // followed by stale characters.
    if (alarmControlPhase_ == AlarmControlPhase::WaitCommand &&
        alarmCommandText_ == kArmAwayRemoteCommand &&
        line.indexOf("no matching diag commands for arm_flags") >= 0) {
        // Resend from here rather than through the queue, so that a disarm
        // already waiting still runs after this arm request, not before it.
        alarmCommandText_ = kArmAwayPlainCommand;
        alarmCommandTransmitted_ = false;
        alarmControlStartedAt_ = millis();
        alarmControlPhase_ = AlarmControlPhase::SendCommand;
        nextAlarmControlActionAt_ = millis();
        setAlarmCommandStatus(
            "sending", "panel has no arm_flags command; using arm_away");
    }

    uint8_t month = 0;
    uint8_t day = 0;
    uint16_t year = 0;
    if (parseRtcDate(line, month, day, year)) {
        panelMonth_ = month;
        panelDay_ = day;
        panelYear_ = year;
    }

    const int lockPosition = line.indexOf("debug_lock_state");
    if (lockPosition >= 0) {
        int position = lockPosition + strlen("debug_lock_state");
        while (position < static_cast<int>(line.length()) &&
               !isDigit(line[position])) {
            ++position;
        }
        if (position < static_cast<int>(line.length())) {
            const int state = line.substring(position).toInt();
            // Digits of a damaged record may have joined it.
            if (mayUnlock) debugLockState_ = state;
        }
    }

    if (line.indexOf("is not available when debug is locked") >= 0) {
        debugLockState_ = 1;
        if (unlockPhase_ == UnlockPhase::Complete ||
            unlockPhase_ == UnlockPhase::Failed ||
            unlockPhase_ == UnlockPhase::NotStarted) {
            unlockPhase_ = UnlockPhase::NotStarted;
            nextUnlockSupervisionAt_ = millis();
            sendClientStatus(
                "Panel debug access is locked; automatic re-unlock scheduled.");
        }
    }
    if (lowercase.indexOf("debug is now locked") >= 0) {
        debugLockState_ = 1;
        unlockPhase_ = UnlockPhase::NotStarted;
        nextUnlockSupervisionAt_ = millis();
    }
}

bool PanelBridge::attachPanelTx() {
    if (listenOnly_) return false;
    if (!panel_.setPins(-1, AppConfig::kPanelTxPin)) {
        Serial.println(F("[uart] Could not attach panel TX pin."));
        releasePanelTx();
        return false;
    }
    return true;
}

void PanelBridge::releasePanelTx() {
    // pinMode claims the pad from the UART peripheral manager and disconnects
    // the output matrix, returning the pin to a true high-impedance input.
    pinMode(AppConfig::kPanelTxPin, INPUT);
}

bool PanelBridge::sendPanelCommand(const String& command) {
    if (txMode_ != TxMode::Maintenance) return false;
    return sendBridgeCommand(command);
}

bool PanelBridge::sendBridgeCommand(const String& command) {
    const uint32_t sinceCommand = millis() - lastPanelCommandAt_;
    if (txMode_ == TxMode::Passive || !panelReady() ||
        sinceCommand < AppConfig::kCommandIntervalMs) {
        return false;
    }
    // Let the previous reply (or unsolicited output) finish first. A console
    // that never pauses must not block commands forever, so give up waiting
    // for silence after kPanelQuietMaxWaitMs.
    if (millis() - lastPanelRxAt_ < AppConfig::kPanelQuietBeforeCommandMs &&
        sinceCommand < AppConfig::kCommandIntervalMs +
                           AppConfig::kPanelQuietMaxWaitMs) {
        return false;
    }
    if (!attachPanelTx()) return false;
    // Switching the pin to the UART can put a stray 0x00 on the line. GC2 V1.5
    // keeps it at the front of its line buffer and then reads the command as
    // an empty string. Let the line settle, then end that junk line with its
    // own CR. At worst the panel answers it with a harmless "invalid command".
    delay(AppConfig::kPanelTxSettleMs);
    panel_.write('\r');
    panel_.write(reinterpret_cast<const uint8_t*>(command.c_str()),
                 command.length());
    panel_.write('\r');
    panel_.flush(true);
    releasePanelTx();
    lastPanelCommandAt_ = millis();
    return true;
}

bool PanelBridge::sendMonitorCommand(const char* command) {
    if (txMode_ != TxMode::Monitor || command == nullptr) return false;
    if (!sendBridgeCommand(String(command))) return false;
    lastPollAt_ = lastPanelCommandAt_;
    return true;
}

void PanelBridge::processMonitorPolling() {
    if (txMode_ != TxMode::Monitor ||
        alarmControlPhase_ != AlarmControlPhase::Idle ||
        (unlockPhase_ != UnlockPhase::NotStarted &&
         unlockPhase_ != UnlockPhase::Complete &&
         unlockPhase_ != UnlockPhase::Failed)) {
        return;
    }
    // One read-only poll per spacing window, never a burst, and none while
    // the panel reports UI lag.
    if (millis() - lastPanelCommandAt_ < AppConfig::kMonitorPollSpacingMs ||
        !deadlineReached(pollBackoffUntil_)) {
        return;
    }

    if (deadlineReached(nextZoneMetadataPollAt_) &&
        sendMonitorCommand("zone_info 1")) {
        nextZoneMetadataPollAt_ = millis() + AppConfig::kZoneMetadataRefreshMs;
        sendClientStatus(
            "Refreshing read-only zone names and programming metadata.");
        return;
    }
    if (deadlineReached(nextZoneStatePollAt_) &&
        sendMonitorCommand("zones")) {
        nextZoneStatePollAt_ = millis() + AppConfig::kZoneStateRefreshMs;
        return;
    }
    if (deadlineReached(nextZoneTroublePollAt_) &&
        sendMonitorCommand("trouble_memory")) {
        parser_.beginTroubleSnapshot();
        troubleMemoryChanged_ = false;
        nextZoneTroublePollAt_ = millis() + AppConfig::kZoneTroubleRefreshMs;
        return;
    }
    if (deadlineReached(nextSounderStatusPollAt_) &&
        sendMonitorCommand("sounder_status")) {
        nextSounderStatusPollAt_ =
            millis() + AppConfig::kSounderStatusRefreshMs;
        return;
    }
    if (deadlineReached(nextPanelStatusPollAt_) &&
        sendMonitorCommand("panel_status")) {
        nextPanelStatusPollAt_ = millis() + AppConfig::kPanelStatusRefreshMs;
        return;
    }
    if (deadlineReached(nextAlarmMemoryPollAt_) &&
        sendMonitorCommand("alarm_memory")) {
        parser_.beginAlarmMemorySnapshot();
        alarmMemoryChanged_ = false;
        nextAlarmMemoryPollAt_ = millis() + AppConfig::kAlarmMemoryRefreshMs;
    }
}

bool PanelBridge::monitorPollDue() const {
    if (txMode_ != TxMode::Monitor) return false;
    for (const uint32_t deadline :
         {nextZoneMetadataPollAt_, nextZoneStatePollAt_, nextZoneTroublePollAt_,
          nextSounderStatusPollAt_, nextPanelStatusPollAt_,
          nextAlarmMemoryPollAt_}) {
        if (deadlineReached(deadline)) return true;
    }
    return false;
}

bool PanelBridge::monitorPollLate() const {
    if (txMode_ != TxMode::Monitor) return false;
    if (troubleMemoryChanged_ || alarmMemoryChanged_) return true;
    const struct {
        uint32_t deadline;
        uint32_t interval;
    } polls[] = {
        {nextZoneMetadataPollAt_, AppConfig::kZoneMetadataRefreshMs},
        {nextZoneStatePollAt_, AppConfig::kZoneStateRefreshMs},
        {nextZoneTroublePollAt_, AppConfig::kZoneTroubleRefreshMs},
        {nextSounderStatusPollAt_, AppConfig::kSounderStatusRefreshMs},
        {nextPanelStatusPollAt_, AppConfig::kPanelStatusRefreshMs},
        {nextAlarmMemoryPollAt_, AppConfig::kAlarmMemoryRefreshMs},
    };
    for (const auto& poll : polls) {
        const uint32_t allowed =
            poll.interval < AppConfig::kMonitorPollMaxDelayMs
                ? poll.interval
                : AppConfig::kMonitorPollMaxDelayMs;
        if (deadlineReached(poll.deadline + allowed)) return true;
    }
    return false;
}

void PanelBridge::processZwave() {
    if (!panelReady() || listenOnly_ || txMode_ == TxMode::Passive) {
        zwave_.setLink(ZwaveLink::Off, millis());
    } else if (unlockPhase_ == UnlockPhase::Complete && debugLockState_ == 2) {
        zwave_.setLink(ZwaveLink::Open, millis());
    } else if (debugLockState_ == 1 ||
               (unlockPhase_ != UnlockPhase::SendVerification &&
                unlockPhase_ != UnlockPhase::WaitVerification)) {
        // The five-minute check of an unlocked panel only verifies, and is no
        // reason to start over.
        zwave_.setLink(ZwaveLink::Locked, millis());
    }
    const bool lagging = !deadlineReached(pollBackoffUntil_);
    zwave_.pauseReads(lagging);
    zwave_.loop(millis());

    // Alarm commands, the unlock and typed commands all go first.
    if (zwave_.link() != ZwaveLink::Open ||
        unlockPhase_ != UnlockPhase::Complete || debugLockState_ != 2 ||
        alarmControlPhase_ != AlarmControlPhase::Idle ||
        !protectedQueue_.empty() || !commandQueue_.empty() ||
        millis() - lastPanelCommandAt_ < AppConfig::kCommandIntervalMs) {
        return;
    }

    // The polls need a pause, which a steady stream of commands never leaves.
    // Hold the commands back once one is late, but let one through between two
    // late polls: a lock command doesn't live long enough to wait for several.
    const bool pollFirst =
        !lagging && lastPollAt_ != lastPanelCommandAt_ &&
        (monitorPollLate() ||
         (zwave_.pingNext(millis()) && monitorPollDue()));
    if (!pollFirst) {
        const char* command = zwave_.nextCommand(millis());
        if (command != nullptr) {
            if (sendBridgeCommand(command)) zwave_.sent(lastPanelCommandAt_);
            return;
        }
    }

    // Reading the devices takes turns with the polls.
    if (lagging || pollFirst ||
        millis() - lastPanelCommandAt_ < AppConfig::kMonitorPollSpacingMs ||
        (zwaveReadSentAt_ == lastPanelCommandAt_ && monitorPollDue())) {
        return;
    }
    const char* read = zwave_.nextRead(millis());
    if (read != nullptr && sendBridgeCommand(read)) {
        zwaveReadSentAt_ = lastPanelCommandAt_;
        zwave_.sent(lastPanelCommandAt_);
    }
}

uint32_t PanelBridge::calculateUnlockCode(uint32_t serialNumber, uint8_t day,
                                          uint8_t month, uint16_t year) {
    const uint8_t input[] = {
        static_cast<uint8_t>(serialNumber >> 24),
        static_cast<uint8_t>(serialNumber >> 16),
        static_cast<uint8_t>(serialNumber >> 8),
        static_cast<uint8_t>(serialNumber),
        day,
        month,
        static_cast<uint8_t>(year % 100),
        0x12,
        0x34,
        0x56,
        0x78,
    };

    uint32_t hash = 0x811C9DC5UL;
    for (const uint8_t value : input) {
        hash ^= value;
        hash *= 0x01000193UL;
    }
    return hash;
}

void PanelBridge::processUnlock() {
    if (!deadlineReached(nextUnlockActionAt_)) return;

    switch (unlockPhase_) {
        case UnlockPhase::NotStarted:
        case UnlockPhase::Complete:
        case UnlockPhase::Failed: return;

        case UnlockPhase::SendCalibration:
            if (sendBridgeCommand("cal_values")) {
                unlockPhase_ = UnlockPhase::WaitCalibration;
                nextUnlockActionAt_ = millis() + 6500;
            }
            break;

        case UnlockPhase::WaitCalibration:
            unlockPhase_ = UnlockPhase::SendBuildInfo;
            nextUnlockActionAt_ = millis();
            break;

        case UnlockPhase::SendBuildInfo:
            if (sendBridgeCommand("build_info")) {
                unlockPhase_ = UnlockPhase::WaitBuildInfo;
                nextUnlockActionAt_ = millis() + 6000;
            }
            break;

        case UnlockPhase::WaitBuildInfo:
            unlockPhase_ = UnlockPhase::SendRtc;
            nextUnlockActionAt_ = millis();
            break;

        case UnlockPhase::SendRtc:
            if (sendBridgeCommand("rtc")) {
                unlockPhase_ = UnlockPhase::WaitRtc;
                nextUnlockActionAt_ = millis() + 6500;
            }
            break;

        case UnlockPhase::WaitRtc:
            unlockPhase_ = UnlockPhase::EvaluateIdentity;
            nextUnlockActionAt_ = millis();
            break;

        case UnlockPhase::SendHomeId:
            if (sendBridgeCommand("panel_misc")) {
                unlockPhase_ = UnlockPhase::WaitHomeId;
                nextUnlockActionAt_ = millis() + 6000;
            }
            break;

        case UnlockPhase::WaitHomeId:
            unlockPhase_ = UnlockPhase::EvaluateIdentity;
            nextUnlockActionAt_ = millis();
            break;

        case UnlockPhase::EvaluateIdentity:
            if ((panelSerialNumber_ != 0 || zwaveHomeId_ != 0) &&
                panelYear_ != 0) {
                unlockPhase_ = UnlockPhase::SendUnlock;
                nextUnlockActionAt_ = millis();
            } else if (panelSerialNumber_ == 0 && panelYear_ != 0 &&
                       !homeIdRequested_) {
                // The date was read but no serial number was: try the GC2
                // V1.5 source before repeating the whole sequence.
                homeIdRequested_ = true;
                unlockPhase_ = UnlockPhase::SendHomeId;
                nextUnlockActionAt_ = millis();
            } else if (++identityAttempts_ < 3) {
                homeIdRequested_ = false;
                unlockPhase_ = UnlockPhase::SendCalibration;
                nextUnlockActionAt_ = millis() + 3000;
            } else {
                unlockPhase_ = UnlockPhase::Failed;
                nextUnlockSupervisionAt_ =
                    millis() + AppConfig::kDebugUnlockRetryIntervalMs;
                Serial.println(F("[unlock] Could not obtain panel identity and RTC date."));
                sendClientStatus(
                    "Automatic unlock could not read the panel identity/date; another attempt will be made in 30 seconds.");
            }
            break;

        case UnlockPhase::SendUnlock: {
            char command[24];
            const uint32_t code = calculateUnlockCode(
                panelSerialNumber_ != 0 ? panelSerialNumber_ : zwaveHomeId_,
                panelDay_, panelMonth_, panelYear_);
            snprintf(command, sizeof(command), "unlock %08lx",
                     static_cast<unsigned long>(code));
            if (sendBridgeCommand(command)) {
                debugLockState_ = -1;
                ++unlockAttempts_;
                unlockPhase_ = UnlockPhase::WaitUnlock;
                nextUnlockActionAt_ = millis() + 1500;
                Serial.println(F("[unlock] Daily service code submitted."));
            }
            memset(command, 0, sizeof(command));
            break;
        }

        case UnlockPhase::WaitUnlock:
            unlockPhase_ = UnlockPhase::SendVerification;
            nextUnlockActionAt_ = millis();
            break;

        case UnlockPhase::SendVerification:
            if (sendBridgeCommand("panel_misc")) {
                ++unlockVerificationAttempts_;
                unlockPhase_ = UnlockPhase::WaitVerification;
                nextUnlockActionAt_ = millis() + 6000;
            }
            break;

        case UnlockPhase::WaitVerification:
            if (debugLockState_ == 2) {
                unlockPhase_ = UnlockPhase::Complete;
                unlockAttempts_ = 0;
                unlockVerificationAttempts_ = 0;
                nextUnlockSupervisionAt_ =
                    millis() + AppConfig::kDebugUnlockCheckIntervalMs;
                Serial.println(F("[unlock] Panel reports the maintenance console is unlocked."));
                sendClientStatus(
                    "Panel maintenance console unlocked; persistent supervision active.");
            } else if (debugLockState_ == 1 && unlockAttempts_ < 3) {
                unlockPhase_ = UnlockPhase::SendUnlock;
                nextUnlockActionAt_ = millis() + 5000;
            } else if (debugLockState_ < 0 &&
                       unlockVerificationAttempts_ < 3) {
                unlockPhase_ = UnlockPhase::SendVerification;
                nextUnlockActionAt_ = millis() + 2000;
            } else {
                unlockPhase_ = UnlockPhase::Failed;
                nextUnlockSupervisionAt_ =
                    millis() + AppConfig::kDebugUnlockRetryIntervalMs;
                Serial.println(F("[unlock] Persistent debug unlock could not be verified."));
                sendClientStatus(
                    "Automatic unlock failed; another attempt will be made in 30 seconds.");
            }
            break;
    }
}

void PanelBridge::processUnlockSupervisor() {
    if (txMode_ == TxMode::Passive ||
        alarmControlPhase_ != AlarmControlPhase::Idle ||
        !deadlineReached(nextUnlockSupervisionAt_)) {
        return;
    }
    if (unlockPhase_ != UnlockPhase::NotStarted &&
        unlockPhase_ != UnlockPhase::Complete &&
        unlockPhase_ != UnlockPhase::Failed) {
        return;
    }

    if (debugLockState_ == 2 && unlockPhase_ == UnlockPhase::Complete) {
        debugLockState_ = -1;
        unlockVerificationAttempts_ = 0;
        unlockPhase_ = UnlockPhase::SendVerification;
        nextUnlockActionAt_ = millis();
        nextUnlockSupervisionAt_ = UINT32_MAX;
        Serial.println(F("[unlock] Verifying persistent debug access."));
        return;
    }

    scheduleAutomaticUnlock();
    Serial.println(F("[unlock] Starting persistent debug unlock."));
}

bool PanelBridge::requestAlarmCommand(AlarmCommand command) {
    String requestedAction;
    String requestedText;
    switch (command) {
        case AlarmCommand::ArmHome:
            requestedAction = F("arm_home");
            requestedText = F("arm_stay 0");
            break;
        case AlarmCommand::ArmAway:
            requestedAction = F("arm_away");
            // Plain arm_away becomes Stay when no exit door opens during the
            // exit delay (the panel's auto-stay feature). 0x800 marks the
            // request remote, which skips auto-stay; 0x200 keeps the normal
            // exit delay that a remote request would otherwise skip.
            // Firmware without arm_flags falls back to plain arm_away in
            // inspectPanelLine().
            requestedText = kArmAwayRemoteCommand;
            break;
        case AlarmCommand::Disarm:
            requestedAction = F("disarm");
            requestedText = F("disarm 0");
            break;
    }

    return beginProtectedCommand(requestedAction, requestedText);
}

bool PanelBridge::requestZoneBypass(uint8_t zone, bool bypassed) {
    if (zone == 0 || zone >= Gc2State::kMaxZones) return false;
    char action[32];
    char command[24];
    snprintf(action, sizeof(action), "%s_zone_%02u",
             bypassed ? "bypass" : "unbypass", zone);
    snprintf(command, sizeof(command), "%s %u",
             bypassed ? "bypass" : "unbypass", zone);
    return beginProtectedCommand(action, command);
}

bool PanelBridge::requestZoneChime(uint8_t zone, uint8_t mode) {
    // zone_chime <zone 0-74> <type>; type 0=none, 1=voice,
    // 2=voice+dingdong, 3=loud dingdong, 4=voice+loud dingdong, 5=dingdong.
    // The panel commits the zone record to its settings flash, so callers
    // must only request a value that differs from the retained one.
    if (zone == 0 || zone >= Gc2State::kMaxZones || mode > 5) return false;
    char action[32];
    char command[24];
    snprintf(action, sizeof(action), "zone_chime_%02u_%u", zone, mode);
    snprintf(command, sizeof(command), "zone_chime %u %u", zone, mode);
    return beginProtectedCommand(action, command);
}

bool PanelBridge::requestSounderVolume(uint8_t percent) {
    if (percent > 100) return false;
    char action[24];
    char command[24];
    snprintf(action, sizeof(action), "sounder_volume_%u", percent);
    snprintf(command, sizeof(command), "sounder_volume %u", percent);
    const bool accepted = beginProtectedCommand(action, command);
    if (accepted) {
        nextSounderStatusPollAt_ = millis() + AppConfig::kCommandIntervalMs;
    }
    return accepted;
}

bool PanelBridge::beginProtectedCommand(const String& action,
                                        const String& command) {
    if (alarmControlPhase_ != AlarmControlPhase::Idle) {
        // Another protected command is in flight. Queue this one so a burst
        // (two zone selects changed by one automation) is sent one per
        // second instead of being dropped. Identical pending actions are
        // collapsed.
        for (const ProtectedCommand& pending : protectedQueue_) {
            if (pending.action == action) return true;
        }
        if (protectedQueue_.size() >= AppConfig::kMaxQueuedPanelCommands) {
            Serial.print(F("[panel] Command queue full; dropped "));
            Serial.println(action);
            return false;
        }
        protectedQueue_.push_back(ProtectedCommand{action, command});
        Serial.print(F("[panel] Queued "));
        Serial.print(action);
        Serial.print(F(" behind "));
        Serial.println(alarmCommandAction_);
        sendClientStatus(String("MQTT panel action queued: ") + action + '.');
        return true;
    }
    return startProtectedCommand(action, command);
}

bool PanelBridge::startProtectedCommand(const String& action,
                                        const String& command) {
    alarmCommandAction_ = action;
    alarmCommandText_ = command;
    if (!panelReady()) {
        setAlarmCommandStatus("rejected", "UART baud is not locked yet");
        return false;
    }
    if (txMode_ == TxMode::Passive) {
        setAlarmCommandStatus("rejected", "strict passive mode is active");
        return false;
    }
    alarmCommandTransmitted_ = false;
    alarmControlStartedAt_ = millis();
    if (unlockPhase_ == UnlockPhase::Complete && debugLockState_ == 2) {
        alarmControlPhase_ = AlarmControlPhase::SendCommand;
        nextAlarmControlActionAt_ = millis();
        setAlarmCommandStatus("sending", "persistent debug unlock verified");
    } else {
        if (unlockPhase_ == UnlockPhase::NotStarted ||
            unlockPhase_ == UnlockPhase::Failed) {
            scheduleAutomaticUnlock();
        }
        alarmControlPhase_ = AlarmControlPhase::Unlocking;
        nextAlarmControlActionAt_ = millis();
        setAlarmCommandStatus("unlocking", "waiting for persistent debug access");
    }
    sendClientStatus(String("MQTT panel action accepted: ") +
                     alarmCommandAction_ + '.');
    return true;
}

void PanelBridge::processAlarmControl() {
    if (alarmControlPhase_ == AlarmControlPhase::Idle) {
        if (!protectedQueue_.empty()) {
            const ProtectedCommand next = protectedQueue_.front();
            protectedQueue_.pop_front();
            startProtectedCommand(next.action, next.command);
        }
        return;
    }
    if (alarmControlPhase_ != AlarmControlPhase::WaitCommand &&
        millis() - alarmControlStartedAt_ >=
            AppConfig::kAlarmControlTimeoutMs) {
        abortAlarmControl("timed out waiting for debug access or transmission");
        return;
    }
    if (!deadlineReached(nextAlarmControlActionAt_)) return;

    switch (alarmControlPhase_) {
        case AlarmControlPhase::Idle: return;

        case AlarmControlPhase::Unlocking:
            if (unlockPhase_ == UnlockPhase::NotStarted) {
                // The panel re-locked (or the sequence was reset) while this
                // command waited. The unlock supervisor stands down while a
                // command is in flight, so restart the sequence from here.
                scheduleAutomaticUnlock();
            } else if (unlockPhase_ == UnlockPhase::Complete) {
                if (debugLockState_ == 2) {
                    alarmControlPhase_ = AlarmControlPhase::SendCommand;
                    setAlarmCommandStatus("sending", "debug unlock verified");
                } else {
                    alarmControlPhase_ = AlarmControlPhase::Idle;
                    setAlarmCommandStatus("failed", "debug unlock could not be verified");
                    alarmCommandText_ = String();
                }
                nextAlarmControlActionAt_ = millis();
            } else if (unlockPhase_ == UnlockPhase::Failed) {
                alarmControlPhase_ = AlarmControlPhase::Idle;
                nextAlarmControlActionAt_ = millis();
                setAlarmCommandStatus("failed", "debug unlock failed");
                alarmCommandText_ = String();
            }
            break;

        case AlarmControlPhase::SendCommand:
            if (unlockPhase_ != UnlockPhase::Complete ||
                debugLockState_ != 2) {
                if (unlockPhase_ == UnlockPhase::NotStarted ||
                    unlockPhase_ == UnlockPhase::Failed) {
                    scheduleAutomaticUnlock();
                }
                alarmControlPhase_ = AlarmControlPhase::Unlocking;
                nextAlarmControlActionAt_ = millis();
                setAlarmCommandStatus(
                    "unlocking",
                    "debug access changed before command transmission");
                break;
            }
            if (sendBridgeCommand(alarmCommandText_)) {
                parser_.noteBridgeCommand(alarmCommandAction_);
                alarmCommandTransmitted_ = true;
                alarmControlPhase_ = AlarmControlPhase::WaitCommand;
                nextAlarmControlActionAt_ =
                    millis() + (alarmCommandText_ == kArmAwayRemoteCommand
                                    ? AppConfig::kArmFlagsReplyWaitMs
                                    : 250);
                setAlarmCommandStatus("submitted", "command sent with persistent debug access");
            }
            break;

        case AlarmControlPhase::WaitCommand:
            finishAlarmControl();
            break;
    }
}

void PanelBridge::setAlarmCommandStatus(const String& status,
                                        const String& detail) {
    alarmCommandStatus_ = status;
    alarmCommandDetail_ = detail;
    if (++alarmCommandRevision_ == 0) alarmCommandRevision_ = 1;
    Serial.print(F("[panel] "));
    Serial.print(alarmCommandAction_);
    Serial.print(F(": "));
    Serial.print(status);
    Serial.print(F(" - "));
    Serial.println(detail);
}

void PanelBridge::finishAlarmControl() {
    releasePanelTx();
    alarmControlPhase_ = AlarmControlPhase::Idle;
    nextAlarmControlActionAt_ = 0;

    if (alarmCommandTransmitted_) {
        setAlarmCommandStatus(
            "submitted",
            alarmCommandText_ == kArmAwayPlainCommand
                ? "arm_away sent; panel may choose Stay if no exit door opens"
                : "command sent; panel output confirmation pending");
        if (alarmCommandAction_.startsWith("zone_chime_")) {
            // The zone_chime echo is only a database transaction trace. The
            // authoritative value is the "Ch" column of a fresh zone_info
            // read, so pull the programming table forward instead of waiting
            // for the normal six-hour refresh.
            nextZoneMetadataPollAt_ =
                millis() + 2 * AppConfig::kCommandIntervalMs;
        }
    } else {
        setAlarmCommandStatus("failed", "command was not sent");
    }
    sendClientStatus(String("MQTT panel action ") + alarmCommandAction_ +
                     ": " + alarmCommandStatus_ + ".");
    alarmCommandText_ = String();
}

void PanelBridge::abortAlarmControl(const String& reason) {
    const size_t queued = protectedQueue_.size();
    protectedQueue_.clear();
    if (alarmControlPhase_ != AlarmControlPhase::Idle) {
        releasePanelTx();
        alarmControlPhase_ = AlarmControlPhase::Idle;
        nextAlarmControlActionAt_ = 0;
        setAlarmCommandStatus("failed", reason);
        alarmCommandText_ = String();
    }
    if (queued > 0) {
        Serial.print(F("[panel] Discarded "));
        Serial.print(queued);
        Serial.print(F(" queued action(s): "));
        Serial.println(reason);
        sendClientStatus(String("Discarded ") + queued +
                         " queued MQTT panel action(s): " + reason + '.');
    }
}

String PanelBridge::debugUnlockState() const {
    if (listenOnly_) return F("listen_only");
    if (debugLockState_ == 2 && unlockPhase_ == UnlockPhase::Complete) {
        return F("unlocked");
    }
    if (debugLockState_ == 1) return F("locked");
    if (unlockPhase_ != UnlockPhase::NotStarted &&
        unlockPhase_ != UnlockPhase::Complete &&
        unlockPhase_ != UnlockPhase::Failed) {
        return F("unlocking");
    }
    return F("unknown");
}

void PanelBridge::processServer() {
    if (!networkReady_ || !serverStarted_) return;
    acceptClient();
    if (client_ && clientAuthState_ == ClientAuthState::AwaitingPassword &&
        millis() - clientConnectedAt_ >= AppConfig::kTelnetAuthTimeoutMs) {
        clientPrint(F("\r\nLogin timed out.\r\n"));
        Serial.println(F("[telnet] Client did not authenticate in time."));
        disconnectClient();
        return;
    }
    if (client_ && clientBlockedSince_ != 0 &&
        millis() - clientBlockedSince_ >= AppConfig::kTelnetStalledClientMs) {
        Serial.print(F("[telnet] Client stopped accepting data; disconnecting after "));
        Serial.print(clientDroppedBytes_);
        Serial.println(F(" dropped bytes."));
        disconnectClient();
        return;
    }
    processTelnetInput();
    flushClient(false);
}

void PanelBridge::acceptClient() {
    if (!server_.hasClient()) return;
    WiFiClient candidate = server_.accept();
    if (!candidate) return;

    if (client_ && client_.connected()) {
        candidate.print(F("\r\nGC2 Bridge already has an active client.\r\n"));
        candidate.stop();
        return;
    }

    client_ = candidate;
    configureClientSocket();
    clientConnectedAt_ = millis();
    clientBlockedSince_ = 0;
    clientDroppedBytes_ = 0;
    telnetTxHead_ = 0;
    telnetTxCount_ = 0;
    clientAuthState_ = ClientAuthState::AwaitingPassword;
    failedPasswordAttempts_ = 0;
    telnetParseState_ = TelnetParseState::Data;
    telnetLine_ = String();
    commandQueue_.clear();
    sendConnectionBanner();
}

void PanelBridge::disconnectClient() {
    flushClient(true);  // Best effort, so a closing message can be seen.
    if (client_) client_.stop();
    telnetTxHead_ = 0;
    telnetTxCount_ = 0;
    clientAuthState_ = ClientAuthState::Disconnected;
    clientBlockedSince_ = 0;
    clientDroppedBytes_ = 0;
    telnetLine_ = String();
    commandQueue_.clear();
}

void PanelBridge::sendConnectionBanner() {
    if (!client_ || !client_.connected()) return;
    const uint8_t negotiation[] = {
        kTelnetIac, kTelnetWill, kTelnetEcho,
        kTelnetIac, kTelnetWill, kTelnetSuppressGoAhead,
        kTelnetIac, kTelnetDo, kTelnetSuppressGoAhead,
    };
    clientWrite(negotiation, sizeof(negotiation));
    clientPrint(F("\r\nGC2 UART Bridge\r\nPassword: "));
}

void PanelBridge::configureClientSocket() {
    client_.setNoDelay(true);
    // Detect a peer that vanished without closing (laptop asleep, Wi-Fi
    // dropped) in about a minute instead of TCP's multi-hour default.
    const int enable = 1;
    client_.setSocketOption(SOL_SOCKET, SO_KEEPALIVE, &enable, sizeof(enable));
#ifdef TCP_KEEPIDLE
    const int idle = AppConfig::kTelnetKeepAliveIdleSeconds;
    const int interval = AppConfig::kTelnetKeepAliveIntervalSeconds;
    const int count = AppConfig::kTelnetKeepAliveCount;
    client_.setSocketOption(IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
    client_.setSocketOption(IPPROTO_TCP, TCP_KEEPINTVL, &interval,
                            sizeof(interval));
    client_.setSocketOption(IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
#endif
}

bool PanelBridge::clientWrite(const uint8_t* data, size_t length) {
    // WiFiClient::write retries a full socket for up to ten seconds per call,
    // which would stall UART draining behind a slow or vanished client. Queue
    // instead; flushClient() sends without blocking. Only output that finds
    // the queue full is dropped, and it is counted.
    if (!client_ || length == 0) return false;
    if (telnetTxCount_ == 0) telnetTxQueuedAt_ = millis();
    const size_t accepted = min(length, sizeof(telnetTx_) - telnetTxCount_);
    for (size_t index = 0; index < accepted; ++index) {
        telnetTx_[(telnetTxHead_ + telnetTxCount_) % sizeof(telnetTx_)] =
            data[index];
        ++telnetTxCount_;
    }
    clientDroppedBytes_ += length - accepted;
    telnetDroppedTotal_ += length - accepted;
    return accepted == length;
}

void PanelBridge::flushClient(bool force) {
    if (!client_ || telnetTxCount_ == 0) return;
    if (!force && telnetTxCount_ < AppConfig::kTelnetTxBatchSize &&
        millis() - telnetTxQueuedAt_ < AppConfig::kTelnetTxMaxDelayMs) {
        return;
    }
    const int socket = client_.fd();
    if (socket < 0) return;

    while (telnetTxCount_ > 0) {
        const size_t contiguous =
            min(telnetTxCount_, sizeof(telnetTx_) - telnetTxHead_);
        const int sent = send(socket, telnetTx_ + telnetTxHead_, contiguous,
                              MSG_DONTWAIT);
        if (sent <= 0) {
            if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
                telnetTxCount_ = 0;
                disconnectClient();
                return;
            }
            // Normal while earlier packets await acknowledgement; retried on
            // the next loop pass.
            if (clientBlockedSince_ == 0) clientBlockedSince_ = millis();
            return;
        }
        telnetTxHead_ = (telnetTxHead_ + sent) % sizeof(telnetTx_);
        telnetTxCount_ -= sent;
        clientBlockedSince_ = 0;
        telnetTxQueuedAt_ = millis();
    }
    if (clientDroppedBytes_ != 0) {
        Serial.print(F("[telnet] Client recovered; "));
        Serial.print(clientDroppedBytes_);
        Serial.println(F(" bytes were dropped while it was not reading."));
        clientDroppedBytes_ = 0;
    }
}

bool PanelBridge::clientPrint(const String& text) {
    return clientWrite(reinterpret_cast<const uint8_t*>(text.c_str()),
                       text.length());
}

void PanelBridge::processTelnetInput() {
    if (!client_ || !client_.connected()) {
        if (clientAuthState_ != ClientAuthState::Disconnected) {
            disconnectClient();
        }
        return;
    }

    while (client_.available() > 0) {
        const int value = client_.read();
        if (value < 0) break;
        processTelnetByte(static_cast<uint8_t>(value));
    }
}

void PanelBridge::processTelnetByte(uint8_t value) {
    switch (telnetParseState_) {
        case TelnetParseState::Data:
            if (value == kTelnetIac) {
                telnetParseState_ = TelnetParseState::Iac;
            } else {
                processTelnetData(value);
            }
            break;

        case TelnetParseState::Iac:
            if (value == kTelnetIac) {
                processTelnetData(value);
                telnetParseState_ = TelnetParseState::Data;
            } else if (value == kTelnetDo || value == kTelnetDont ||
                       value == kTelnetWill || value == kTelnetWont) {
                telnetParseState_ = TelnetParseState::Option;
            } else if (value == kTelnetSubBegin) {
                telnetParseState_ = TelnetParseState::Subnegotiation;
            } else {
                telnetParseState_ = TelnetParseState::Data;
            }
            break;

        case TelnetParseState::Option:
            telnetParseState_ = TelnetParseState::Data;
            break;

        case TelnetParseState::Subnegotiation:
            if (value == kTelnetIac) {
                telnetParseState_ = TelnetParseState::SubIac;
            }
            break;

        case TelnetParseState::SubIac:
            telnetParseState_ = value == kTelnetSubEnd
                                     ? TelnetParseState::Data
                                     : TelnetParseState::Subnegotiation;
            break;
    }
}

void PanelBridge::processTelnetData(uint8_t value) {
    if (suppressByteAfterCr_ && (value == '\n' || value == 0)) {
        suppressByteAfterCr_ = false;
        return;
    }
    suppressByteAfterCr_ = false;

    if (value == '\r' || value == '\n') {
        suppressByteAfterCr_ = value == '\r';
        finishTelnetLine();
        return;
    }

    if (value == 0x08 || value == 0x7F) {
        if (!telnetLine_.isEmpty()) {
            telnetLine_.remove(telnetLine_.length() - 1);
            if (clientAuthState_ == ClientAuthState::Authenticated) {
                clientPrint(F("\b \b"));
            }
        }
        return;
    }

    if (value < 0x20 || value > 0x7E ||
        telnetLine_.length() >= AppConfig::kMaxConsoleCommandLength) {
        return;
    }

    telnetLine_ += static_cast<char>(value);
    if (clientAuthState_ == ClientAuthState::Authenticated) {
        clientWrite(&value, 1);
    }
}

void PanelBridge::finishTelnetLine() {
    if (clientAuthState_ == ClientAuthState::AwaitingPassword) {
        const bool accepted = credentials_.verifyTelnetPassword(telnetLine_);
        if (accepted &&
            !credentials_.ensureOtaPasswordHashForVerifiedPassword(
                telnetLine_)) {
            Serial.println(F("[ota] Could not initialize OTA authentication."));
        }
        telnetLine_ = String();
        if (accepted) {
            clientAuthState_ = ClientAuthState::Authenticated;
            failedPasswordAttempts_ = 0;
            clientPrint(F("\r\nAccess granted.\r\n"));
            sendClientStatus(panelReady()
                                 ? String("UART ready at ") + currentBaud_ +
                                       " baud."
                                 : "Waiting for delayed UART baud detection.");
            sendClientStatus(
                txMode_ == TxMode::Passive
                    ? (listenOnly_
                           ? "Listen-only is the saved setting; nothing is transmitted to the panel."
                           : "Passive mode is active; all UART transmissions are blocked.")
                    : txMode_ == TxMode::Monitor
                          ? "Monitor mode is active; debug access is supervised."
                          : "Maintenance transmission is enabled.");
        } else if (++failedPasswordAttempts_ >= 3) {
            clientPrint(F("\r\nToo many failed attempts.\r\n"));
            disconnectClient();
        } else {
            clientPrint(F("\r\nIncorrect password.\r\nPassword: "));
        }
        return;
    }

    if (clientAuthState_ != ClientAuthState::Authenticated) {
        telnetLine_ = String();
        return;
    }

    clientPrint(F("\r\n"));
    if (telnetLine_.isEmpty()) return;

    if (processLocalCommand(telnetLine_)) {
        telnetLine_ = String();
        return;
    }

    if (txMode_ != TxMode::Maintenance) {
        sendClientStatus(
            listenOnly_
                ? "Command blocked: listen-only is the saved setting."
                : "Command blocked; use /listen off to enter maintenance mode.");
    } else if (commandQueue_.size() >=
               AppConfig::kMaxQueuedConsoleCommands) {
        sendClientStatus("Command queue full; line discarded.");
    } else {
        commandQueue_.push_back(telnetLine_);
    }
    telnetLine_ = String();
}

bool PanelBridge::processLocalCommand(const String& command) {
    String normalized = command;
    normalized.trim();
    normalized.toLowerCase();

    if (normalized == "/listen on" || normalized == "/mode passive") {
        enterPassiveMode("strict passive mode enabled");
        sendClientStatus(
            listenOnly_
                ? "Listen-only is the saved setting; all UART transmissions are blocked."
                : "Listen-only mode enabled until restart; all UART transmissions are blocked. Use /passive on to keep it.");
        return true;
    }

    if (normalized == "/passthrough") {
#if USB_PASSTHROUGH_AVAILABLE
        // Only RESET ends passthrough, so never strand a bridge that has no PC.
        if (UsbPassthrough::hostConnected()) {
            passthroughRequested_ = true;
        } else {
            sendClientStatus(
                "USB passthrough not started: no PC is connected to the ESP32's USB port.");
        }
#else
        sendClientStatus(
            "This build has no USB passthrough. Set USB Mode to USB-OTG (TinyUSB) and USB CDC On Boot to Enabled.");
#endif
        return true;
    }

    if (normalized == "/status") {
        sendStatusReport();
        return true;
    }

    if (normalized == "/zones") {
        sendZoneReport();
        return true;
    }

    if (normalized == "/zones forget") {
        zoneMemory_.forget();
        nextZoneMetadataPollAt_ = millis();
        sendClientStatus(
            "Saved zone names and types cleared. They will be learned or read again.");
        return true;
    }

    if (normalized == "/passive on" || normalized == "/passive off") {
        const bool enable = normalized == "/passive on";
        if (!credentials_.setListenOnly(enable)) {
            // Fail safe: honor a request to stop transmitting even when it
            // could not be saved, and never start transmitting on an error.
            if (enable) setListenOnly(true);
            sendClientStatus("Could not save the listen-only setting.");
            return true;
        }
        setListenOnly(enable);
        sendClientStatus(
            enable ? "Listen-only saved. This bridge will never transmit to the panel, including after restarts."
                   : "Listen-only turned off. Monitor mode, debug unlock, polling, and controls are active.");
        return true;
    }

    if (listenOnly_ &&
        (normalized == "/monitor" || normalized == "/mode monitor" ||
         normalized == "/listen off" || normalized == "/mode maintenance" ||
         normalized == "/unlock")) {
        sendClientStatus(
            "Blocked: listen-only is the saved setting. Use /passive off to allow transmissions.");
        return true;
    }

    if (normalized == "/monitor" || normalized == "/mode monitor") {
        enterMonitorMode();
        sendClientStatus(
            "Monitor mode enabled; persistent unlock supervision and read-only polling are active.");
        return true;
    }

    if (normalized == "/listen off" ||
        normalized == "/mode maintenance") {
        txMode_ = TxMode::Maintenance;
        nextUnlockSupervisionAt_ = millis();
        sendClientStatus(
            "Maintenance mode enabled; authenticated UART commands and persistent unlock supervision are active.");
        return true;
    }

    if (normalized == "/unlock") {
        if (txMode_ == TxMode::Passive) {
            sendClientStatus(
                "Unlock blocked by strict passive mode; use /monitor or /listen off first.");
        } else {
            scheduleAutomaticUnlock();
            sendClientStatus("Persistent automatic unlock scheduled.");
        }
        return true;
    }

    if (normalized == "/baud auto") {
        requestAutoBaud();
        sendClientStatus("Automatic UART baud detection restarted.");
        return true;
    }

    if (normalized.startsWith("/baud ")) {
        String value = normalized.substring(6);
        value.trim();
        bool numeric = !value.isEmpty();
        for (const char character : value) {
            if (!isDigit(character)) {
                numeric = false;
                break;
            }
        }
        const uint32_t requested = numeric ? value.toInt() : 0;
        if (!setBaudOverride(requested)) {
            sendClientStatus("Unsupported baud rate.");
        } else {
            sendClientStatus(String("UART manually set to ") + requested +
                             " baud.");
        }
        return true;
    }

    return false;
}

void PanelBridge::setListenOnly(bool enabled) {
    listenOnly_ = enabled;
    if (enabled) {
        enterPassiveMode("listen-only is enabled");
    } else {
        enterMonitorMode();
    }
    Serial.println(enabled
                       ? F("[panel] Listen-only: nothing will be transmitted to the panel.")
                       : F("[panel] Transmissions to the panel are allowed."));
}

void PanelBridge::enterPassiveMode(const char* reason) {
    txMode_ = TxMode::Passive;
    stopZwave();
    commandQueue_.clear();
    abortAlarmControl(reason);
    unlockPhase_ = UnlockPhase::NotStarted;
    debugLockState_ = -1;
    releasePanelTx();
}

void PanelBridge::enterMonitorMode() {
    txMode_ = TxMode::Monitor;
    commandQueue_.clear();
    nextZoneMetadataPollAt_ = millis();
    nextZoneStatePollAt_ = millis();
    nextZoneTroublePollAt_ = millis();
    nextSounderStatusPollAt_ = millis();
    nextPanelStatusPollAt_ = millis();
    nextAlarmMemoryPollAt_ = millis();
    nextUnlockSupervisionAt_ = millis();
}

void PanelBridge::scheduleAutomaticUnlock() {
    panelSerialNumber_ = 0;
    zwaveHomeId_ = 0;
    homeIdRequested_ = false;
    panelMonth_ = 0;
    panelDay_ = 0;
    panelYear_ = 0;
    debugLockState_ = -1;
    identityAttempts_ = 0;
    unlockAttempts_ = 0;
    unlockVerificationAttempts_ = 0;
    unlockPhase_ = UnlockPhase::SendCalibration;
    nextUnlockActionAt_ = millis();
    nextUnlockSupervisionAt_ = UINT32_MAX;
}

bool PanelBridge::userInputAllowed() const {
    return alarmControlPhase_ == AlarmControlPhase::Idle &&
           (unlockPhase_ == UnlockPhase::NotStarted ||
            unlockPhase_ == UnlockPhase::Complete ||
            unlockPhase_ == UnlockPhase::Failed);
}

void PanelBridge::processManualCommandQueue() {
    if (txMode_ != TxMode::Maintenance || !panelReady() ||
        !userInputAllowed() ||
        commandQueue_.empty()) {
        return;
    }
    if (sendPanelCommand(commandQueue_.front())) {
        commandQueue_.pop_front();
    }
}

void PanelBridge::writePanelDataToClient(const uint8_t* data, size_t length) {
    if (!client_ || !client_.connected() ||
        clientAuthState_ != ClientAuthState::Authenticated) {
        return;
    }

    uint8_t encoded[1024];
    size_t outputLength = 0;
    for (size_t index = 0; index < length; ++index) {
        if (outputLength >= sizeof(encoded) - 2) {
            clientWrite(encoded, outputLength);
            outputLength = 0;
        }
        encoded[outputLength++] = data[index];
        if (data[index] == kTelnetIac) encoded[outputLength++] = kTelnetIac;
    }
    if (outputLength > 0) clientWrite(encoded, outputLength);
}

void PanelBridge::sendClientStatus(const String& message) {
    if (!client_ || !client_.connected() ||
        clientAuthState_ != ClientAuthState::Authenticated) {
        return;
    }
    clientPrint(String(F("\r\n[bridge] ")) + message + F("\r\n"));
}
